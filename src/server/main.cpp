// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
// mcp-proxy-server: connects to the configured remote MCP servers and exposes
// their aggregated catalog over a small HTTP API used by mcp-proxy-client.
//
//   GET  /v1/health                      liveness, no authentication
//   GET  /v1/catalog                     {version, servers:[{name,status,tools,...}]}
//   GET  /v1/events?since=N&timeout=S    long poll: returns {version} once it differs from N
//   POST /v1/call    {server, method, params, timeout_ms?}  -> {result} | {error}
//   POST /v1/reload  {server?, restart?}                    -> {version}
//   POST /v1/upload, GET /v1/download, GET /v1/files, POST /v1/delete   shared folder (upload_dir)
//   POST /v1/files/describe {paths}      state of some paths, for the workers' replicas
//   GET  /v1/nodes                       this machine and the worker nodes, benchmarks, load
//   POST /v1/workers/register|poll|result|unregister       worker nodes (mcp-proxy-client --worker)

#include "common/bench.hpp"
#include "common/crypto.hpp"
#include "common/files.hpp"
#include "common/jsonrpc.hpp"
#include "common/log.hpp"
#include "common/upstream.hpp"
#include "server/file_store.hpp"
#include "server/registry.hpp"

#include <httplib.h>
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <functional>
#include <random>
#include <thread>
#include <ctime>
#include <fstream>
#include <sstream>
#include <cstdlib>
#include <iostream>
#include <set>

using namespace mcpp;

namespace {

// The handler only counts: closing is done by a thread (see main), because stopping the HTTP
// server from a handler is not safe, and the server cannot return while requests are waiting.
std::atomic<int> g_signals{0};

void on_signal(int sig) {
    std::signal(sig, on_signal);  // Windows resets it after each delivery
    ++g_signals;
}

#ifndef MCP_PROXY_DEFAULT_CONFIG
#define MCP_PROXY_DEFAULT_CONFIG "mcp-proxy-server.json"
#endif

void usage() {
    std::cout << "mcp-proxy-server " MCP_PROXY_VERSION "\n\n"
                 "Usage: mcp-proxy-server [--config FILE] [options]\n"
                 "       mcp-proxy-server [--config FILE] --gen-client-key CLIENT [--days N]\n"
                 "       mcp-proxy-server [--config FILE] --check-config\n"
                 "       mcp-proxy-server [--config FILE] --reload-services [--service NAME] [--no-restart]\n"
                 "       mcp-proxy-server --benchmark [--bench-ms N]\n\n"
                 "  --config FILE         main configuration (default: " MCP_PROXY_DEFAULT_CONFIG ")\n"
                 "  --host HOST           listen address (overrides listen.host)\n"
                 "  --port PORT           listen port (overrides listen.port)\n"
                 "  --token TOKEN         shared bearer token accepted besides client keys (or env MCP_PROXY_TOKEN)\n"
                 "  --gen-client-key NAME print a client key signed with secret_key_file and exit\n"
                 "  --days N              validity of the generated key (default: 0 = no expiry)\n"
                 "  --check-config        load the configuration and the enabled services, print them and exit\n"
                 "  --reload-services     ask the running server to restart all its MCP services (or\n"
                 "                        --service NAME) and reload their tools, then exit\n"
                 "  --no-restart          with --reload-services: only reload the tool lists\n"
                 "  --benchmark           measure CPU and memory of this machine, print the result and exit\n"
                 "  --bench-ms N          duration of --benchmark (default: 3000)\n"
                 "  --log-level LEVEL     debug | info | warn | error (default: info)\n"
                 "  --shutdown-grace SEC  on SIGINT/SIGTERM/Ctrl+C: seconds to let the calls end and the workers and\n"
                 "                        MCP servers close in order before leaving anyway (default: 10);\n"
                 "                        a second signal leaves at once\n"
                 "  --version, --help\n";
}

bool read_file(const std::string& path, std::string& out) {
    std::ifstream f(std::filesystem::u8path(path), std::ios::binary);
    if (!f) return false;
    std::ostringstream os;
    os << f.rdbuf();
    out = os.str();
    return true;
}

void send_json(httplib::Response& res, const json& j, int status = 200) {
    res.status = status;
    res.set_content(dump_safe(j), "application/json");
}

void send_error(httplib::Response& res, int status, int code, const std::string& message) {
    send_json(res, {{"error", {{"code", code}, {"message", message}}}}, status);
}

// Asks the server described by `cfg` (running on this machine) to reload its
// services through POST /v1/reload, authenticated with a short-lived key.
int reload_running_server(const ServerConfig& cfg, const std::string& key_secret, const std::string& service,
                          bool restart) {
    std::string host = cfg.host;
    if (host.empty() || host == "0.0.0.0" || host == "::" || host == "*") host = "localhost";
    std::string bearer;
    if (!key_secret.empty()) {
        bearer = make_client_key(key_secret, "local-admin", static_cast<int64_t>(std::time(nullptr)) + 300);
    } else {
        bearer = cfg.auth_token;
    }
    std::unique_ptr<httplib::Client> cli;
    if (!cfg.public_key_file.empty()) {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
        // Trust exactly the certificate of public_key_file (PARTIAL_CHAIN makes
        // it a trust anchor even when a CA signed it); no hostname check, as
        // the listen address rarely matches the certificate's names. Only
        // set_ca_cert_store is used: the verifier callback API differs
        // between cpp-httplib releases.
        X509_STORE* store = X509_STORE_new();
        bool loaded = false;
        if (BIO* bio = BIO_new_file(cfg.public_key_file.c_str(), "r")) {
            while (X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr)) {
                if (X509_STORE_add_cert(store, cert) == 1) loaded = true;
                X509_free(cert);
            }
            ERR_clear_error();  // end of file
            BIO_free(bio);
        }
        if (!store || !loaded) {
            if (store) X509_STORE_free(store);
            std::cerr << "cannot read the certificate " << cfg.public_key_file << "\n";
            return 1;
        }
        X509_STORE_set_flags(store, X509_V_FLAG_PARTIAL_CHAIN);
        cli = std::make_unique<httplib::Client>("https://" + (host.find(':') != std::string::npos ? "[" + host + "]" : host) +
                                                ":" + std::to_string(cfg.port));
        cli->set_ca_cert_store(store);  // takes ownership
        cli->enable_server_certificate_verification(true);
        cli->enable_server_hostname_verification(false);
#else
        std::cerr << "this build has no TLS support\n";
        return 1;
#endif
    } else {
        cli = std::make_unique<httplib::Client>("http://" + (host.find(':') != std::string::npos ? "[" + host + "]" : host) +
                                                ":" + std::to_string(cfg.port));
    }
    cli->set_connection_timeout(std::chrono::seconds(5));
    cli->set_read_timeout(std::chrono::seconds(120));
    httplib::Headers h;
    if (!bearer.empty()) h.emplace("Authorization", "Bearer " + bearer);
    json body{{"restart", restart}};
    if (!service.empty()) body["server"] = service;
    auto res = cli->Post("/v1/reload", h, body.dump(), "application/json");
    if (!res) {
        std::cerr << "cannot reach mcp-proxy-server on " << host << ":" << cfg.port << ": "
                  << httplib::to_string(res.error())
                  << (res.error() == httplib::Error::SSLServerVerification
                          ? " (the server there does not present " + cfg.public_key_file + ")"
                          : std::string(" (is it running?)"))
                  << "\n";
        return 1;
    }
    if (res->status != 200) {
        json r = json::parse(res->body, nullptr, false);
        std::string msg = r.is_object() && r.contains("error") && r["error"].is_object()
                              ? r["error"].value("message", res->body)
                              : res->body;
        std::cerr << "reload failed (HTTP " << res->status << "): " << msg << "\n";
        return 1;
    }
    // The services (re)connect in the background: wait until none is connecting.
    json servers = json::array();
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        auto c = cli->Get("/v1/catalog", h);
        if (!c || c->status != 200) {
            std::cerr << "cannot read the server status after the reload\n";
            return 1;
        }
        json cat = json::parse(c->body, nullptr, false);
        servers = json::array();
        bool pending = false;
        if (cat.is_object() && cat.contains("servers") && cat["servers"].is_array()) {
            for (const auto& e : cat["servers"]) {
                if (!service.empty() && e.value("name", std::string()) != service) continue;
                if (e.value("status", std::string()) == "connecting") pending = true;
                servers.push_back(e);
            }
        }
        if (!pending || std::chrono::steady_clock::now() > deadline) break;
    }
    bool ok = true;
    if (servers.empty()) std::cout << "no services enabled\n";
    for (const auto& e : servers) {
        std::string status = e.value("status", std::string());
        std::cout << e.value("name", std::string("?")) << ": " << status;
        if (status == "ready") {
            auto count = [&](const char* k) { return e.contains(k) && e[k].is_array() ? e[k].size() : size_t{0}; };
            std::cout << " (" << count("tools") << " tools, " << count("resources") << " resources, "
                      << count("prompts") << " prompts)";
        } else if (status != "disabled") {
            ok = false;
            std::string err = e.contains("error") && e["error"].is_string() ? e["error"].get<std::string>() : "";
            if (!err.empty()) std::cout << ": " << err;
        }
        std::cout << "\n";
    }
    return ok ? 0 : 3;
}

// ISO 8601 UTC time of a file.
std::string iso_mtime(const std::filesystem::path& p) {
    std::error_code ec;
    auto ft = std::filesystem::last_write_time(p, ec);
    if (ec) return {};
    auto st = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        ft - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
    std::time_t t = std::chrono::system_clock::to_time_t(st);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

// Methods a client may forward to a remote server.
const std::set<std::string>& forwardable_methods() {
    static const std::set<std::string> m{"tools/call",      "resources/read",      "prompts/get",
                                         "completion/complete", "resources/subscribe", "resources/unsubscribe",
                                         "ping"};
    return m;
}

}  // namespace

int main(int argc, char** argv) {
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif
    std::string config_path = MCP_PROXY_DEFAULT_CONFIG;
    std::string host, token, gen_client;
    int port = -1;
    long days = 0;
    bool check_only = false, reload_services = false, restart = true, benchmark = false;
    int bench_ms = 3000;
    std::string reload_service;
    double shutdown_grace = 10;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "missing value for " << a << "\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--config" || a == "-c") config_path = next();
        else if (a == "--host") host = next();
        else if (a == "--port" || a == "-p") port = std::atoi(next().c_str());
        else if (a == "--token") token = next();
        else if (a == "--gen-client-key") gen_client = next();
        else if (a == "--days") days = std::atol(next().c_str());
        else if (a == "--check-config") check_only = true;
        else if (a == "--reload-services") reload_services = true;
        else if (a == "--service") reload_service = next();
        else if (a == "--no-restart") restart = false;
        else if (a == "--benchmark") benchmark = true;
        else if (a == "--bench-ms") bench_ms = std::atoi(next().c_str());
        else if (a == "--shutdown-grace") shutdown_grace = std::atof(next().c_str());
        else if (a == "--log-level") {
            log::Level l;
            if (!log::parse_level(next(), l)) {
                std::cerr << "invalid log level\n";
                return 2;
            }
            log::set_level(l);
        } else if (a == "--version") {
            std::cout << MCP_PROXY_VERSION << "\n";
            return 0;
        } else if (a == "--help" || a == "-h") {
            usage();
            return 0;
        } else {
            std::cerr << "unknown option " << a << "\n";
            usage();
            return 2;
        }
    }

    if (benchmark) {
        std::cout << run_benchmark(bench_ms).to_json().dump(2) << std::endl;
        return 0;
    }

    ServerConfig cfg;
    try {
        cfg = load_config_file(config_path);
    } catch (const std::exception& e) {
        log::error("configuration error in ", config_path, ": ", e.what());
        return 1;
    }
    if (!host.empty()) cfg.host = host;
    if (port >= 0) cfg.port = port;
    if (!token.empty()) cfg.auth_token = token;
    if (cfg.auth_token.empty()) {
        if (const char* env = std::getenv("MCP_PROXY_TOKEN")) cfg.auth_token = env;
    }

    // Client keys are signed with a secret derived from the secret key file.
    std::string key_secret;
    if (!cfg.secret_key_file.empty() && cfg.client_keys) {
        std::string contents;
        if (!read_file(cfg.secret_key_file, contents) || contents.empty()) {
            log::error("cannot read secret_key_file ", cfg.secret_key_file,
                       " (create it with mcp-proxy-gen-tls, or remove it from the configuration)");
            return 1;
        }
        key_secret = client_key_secret(contents);
    }

    if (!gen_client.empty()) {
        if (key_secret.empty()) {
            log::error("no secret_key_file configured (or client_keys is false): cannot sign client keys");
            return 1;
        }
        if (days < 0) {
            std::cerr << "--days must be >= 0\n";
            return 2;
        }
        int64_t expires = days > 0 ? static_cast<int64_t>(std::time(nullptr)) + int64_t(days) * 86400 : 0;
        try {
            std::cout << make_client_key(key_secret, gen_client, expires) << std::endl;
        } catch (const std::exception& e) {
            std::cerr << e.what() << "\n";
            return 2;
        }
        return 0;
    }

    if (reload_services) return reload_running_server(cfg, key_secret, reload_service, restart);

    if (check_only) {
        std::cout << "configuration " << config_path << ": ok\n"
                  << "listen " << (cfg.public_key_file.empty() ? "http" : "https") << "://" << cfg.host << ":"
                  << cfg.port << ", max_workers " << cfg.max_workers << "\n"
                  << "client keys: " << (key_secret.empty() ? "off" : "on")
                  << ", shared token: " << (cfg.auth_token.empty() ? "off" : "on") << "\n"
                  << "services_dir: " << (cfg.services_dir.empty() ? "-" : cfg.services_dir) << "\n"
                  << "worker nodes: ";
        if (cfg.worker_clients.empty()) {
            std::cout << "off";
        } else {
            for (size_t i = 0; i < cfg.worker_clients.size(); ++i) std::cout << (i ? ", " : "") << cfg.worker_clients[i];
        }
        std::cout << "\n";
        for (const auto& [name, spec] : cfg.servers) {
            std::cout << "  " << name << ": "
                      << (spec.contains("url") ? "http " + spec["url"].get<std::string>()
                                               : "stdio " + spec.value("command", std::string()))
                      << (spec.value("disabled", false) ? " (disabled)" : "");
            PoolSpec p = parse_pool(spec);
            if (p.present) {
                std::cout << " [pool: " << (p.instances < 0 ? std::string("auto") : std::to_string(p.instances))
                          << " process(es) x " << (p.concurrency == 0 ? std::string("unlimited") : std::to_string(p.concurrency))
                          << " call(s)" << (p.workers ? ", worker nodes too" : "") << "]";
            }
            std::cout << "\n";
        }
        return 0;
    }

    std::unique_ptr<httplib::Server> svr;
    if (!cfg.public_key_file.empty()) {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
        if (cfg.secret_key_file.empty()) {
            log::error("public_key_file needs secret_key_file");
            return 1;
        }
        svr = std::make_unique<httplib::SSLServer>(cfg.public_key_file.c_str(), cfg.secret_key_file.c_str());
        if (!svr->is_valid()) {
            log::error("cannot load the TLS key pair ", cfg.public_key_file, " / ", cfg.secret_key_file);
            return 1;
        }
#else
        log::error("this build has no TLS support: remove public_key_file from the configuration");
        return 1;
#endif
    } else {
        svr = std::make_unique<httplib::Server>();
    }
    const bool auth_required = !key_secret.empty() || !cfg.auth_token.empty();
    if (!auth_required && cfg.host != "127.0.0.1" && cfg.host != "localhost" && cfg.host != "::1") {
        log::warn("listening on ", cfg.host, " without authentication: anyone who can reach the port can use the tools");
    }
    if (cfg.public_key_file.empty() && auth_required && cfg.host != "127.0.0.1" && cfg.host != "localhost") {
        log::warn("keys travel in clear text: set public_key_file to serve HTTPS");
    }

    Registry registry(config_path, cfg);
    registry.start();

    // Each request (long polls included: one per connected client) takes a worker.
    const int workers = cfg.max_workers;
    svr->new_task_queue = [workers] { return new httplib::ThreadPool(static_cast<size_t>(workers)); };
    svr->set_read_timeout(std::chrono::seconds(30));
    svr->set_write_timeout(std::chrono::seconds(30));
    const size_t max_upload = static_cast<size_t>(cfg.max_upload_mb) * 1024 * 1024;
    svr->set_payload_max_length(std::max<size_t>(64 * 1024 * 1024, max_upload + 1024));

    const std::string shared_auth = cfg.auth_token.empty() ? "" : "Bearer " + cfg.auth_token;
    svr->set_pre_routing_handler([&](const httplib::Request& req, httplib::Response& res) {
        if (!auth_required || req.path == "/v1/health") return httplib::Server::HandlerResponse::Unhandled;
        std::string header = req.get_header_value("Authorization");
        if (!shared_auth.empty() && constant_time_equal(header, shared_auth))
            return httplib::Server::HandlerResponse::Unhandled;
        std::string why = "missing bearer key";
        if (!key_secret.empty() && header.rfind("Bearer ", 0) == 0) {
            auto info = verify_client_key(key_secret, header.substr(7), static_cast<int64_t>(std::time(nullptr)), why);
            if (info && !registry.is_revoked(info->client)) {
                log::debug("client '", info->client, "' ", req.method, " ", req.path);
                return httplib::Server::HandlerResponse::Unhandled;
            }
            if (info) why = "client '" + info->client + "' is revoked";
        }
        log::warn("rejected ", req.method, " ", req.path, " from ", req.remote_addr, ": ", why);
        send_error(res, 401, rpc::InvalidRequest, "unauthorized");
        return httplib::Server::HandlerResponse::Handled;
    });

    // Name of the authenticated client (the pre-routing handler already checked it).
    auto client_of = [&](const httplib::Request& req) -> std::string {
        std::string header = req.get_header_value("Authorization");
        std::string why;
        if (!key_secret.empty() && header.rfind("Bearer ", 0) == 0) {
            auto info = verify_client_key(key_secret, header.substr(7), static_cast<int64_t>(std::time(nullptr)), why);
            if (info) return info->client;
        }
        return auth_required ? "shared" : "anonymous";
    };

    svr->Get("/v1/health", [&](const httplib::Request&, httplib::Response& res) {
        send_json(res, {{"status", "ok"}, {"version", registry.version()}, {"server", "mcp-proxy-server"},
                        {"serverVersion", MCP_PROXY_VERSION},
                        {"license", "AGPL-3.0-or-later"},
                        {"source", "https://github.com/gcampagnoli/mcp-proxy-server"}});
    });

    svr->Get("/v1/catalog", [&](const httplib::Request&, httplib::Response& res) {
        send_json(res, registry.catalog());
    });

    svr->Get("/v1/events", [&](const httplib::Request& req, httplib::Response& res) {
        uint64_t since = 0;
        int timeout = 25;
        try {
            if (req.has_param("since")) since = std::stoull(req.get_param_value("since"));
            if (req.has_param("timeout")) timeout = std::stoi(req.get_param_value("timeout"));
        } catch (const std::exception&) {
            send_error(res, 400, rpc::InvalidParams, "bad 'since' or 'timeout'");
            return;
        }
        timeout = std::max(0, std::min(timeout, 60));
        if (registry.stopping()) {  // no point in answering "unchanged" in a loop
            send_error(res, 503, rpc::ServerUnavailable, "the proxy server is shutting down");
            return;
        }
        uint64_t v = registry.wait_for_change(since, std::chrono::seconds(timeout));
        send_json(res, {{"version", v}});
    });

    svr->Post("/v1/call", [&](const httplib::Request& req, httplib::Response& res) {
        json body = json::parse(req.body, nullptr, false);
        if (body.is_discarded() || !body.is_object() || !body.contains("server") || !body["server"].is_string() ||
            !body.contains("method") || !body["method"].is_string()) {
            send_error(res, 400, rpc::InvalidRequest, "expected {server, method, params}");
            return;
        }
        std::string server = body["server"], method = body["method"];
        if (!forwardable_methods().count(method)) {
            send_error(res, 400, rpc::MethodNotFound, "method not forwardable: " + method);
            return;
        }
        std::optional<Millis> timeout;
        if (body.contains("timeout_ms") && body["timeout_ms"].is_number_integer())
            timeout = Millis(body["timeout_ms"].get<int64_t>());
        json params = body.contains("params") ? body["params"] : json::object();
        try {
            json result = registry.call(server, method, params, timeout);
            send_json(res, {{"result", result}});
        } catch (const RpcError& e) {
            send_json(res, {{"error", e.to_json()}});
        } catch (const std::exception& e) {
            send_json(res, {{"error", RpcError(rpc::InternalError, e.what()).to_json()}});
        }
    });

    // Shared file folder: upload_dir, one for every client. While the proxy
    // has a file open it holds "<file>.lock". Workers replicate on demand the
    // files a call names (POST /v1/files/describe).
    namespace fs = std::filesystem;
    std::unique_ptr<FileStore> store;
    if (!cfg.upload_dir.empty()) {
        store = std::make_unique<FileStore>(cfg.upload_dir, std::chrono::seconds(cfg.lock_stale_sec));
        try {
            store->start();
        } catch (const std::exception& e) {
            log::error(e.what());
            return 1;
        }
        log::info("shared files: ", store->root());
        registry.files_info = [&store] { return json{{"root", store->root()}, {"rootId", store->root_id()}}; };
    }
    const std::chrono::milliseconds lock_wait(cfg.lock_wait_ms);
    const std::chrono::seconds lock_stale(cfg.lock_stale_sec);
    auto files_off = [&](httplib::Response& res) {
        if (store) return false;
        send_error(res, 403, rpc::InvalidRequest, "file transfer is disabled on this server (upload_dir not set)");
        return true;
    };
    // A path given by a client: relative to the folder, or absolute inside
    // it (also after following links). Sets the HTTP status on failure.
    auto resolve = [&](const std::string& p, bool allow_absolute, fs::path& target, std::string& rel,
                       httplib::Response& res) -> bool {
        fs::path croot = fs::u8path(store->root());
        fs::path candidate;
        fs::path raw = fs::u8path(p);
        if (allow_absolute && !p.empty() && raw.is_absolute()) {
            candidate = raw;
        } else {
            auto r = safe_relative_path(p);
            if (!r) {
                send_error(res, 400, rpc::InvalidParams,
                           "invalid 'path': give a path relative to " + store->root() +
                               (allow_absolute ? " or an absolute path in it" : "") +
                               ", without '..', drive letters or special characters");
                return false;
            }
            candidate = croot / fs::u8path(*r);
        }
        std::error_code ec;
        target = fs::weakly_canonical(candidate, ec);
        if (ec || !path_within(croot, target)) {
            send_error(res, 403, rpc::InvalidParams, "only files in " + store->root() + " can be used");
            return false;
        }
        rel = target.lexically_relative(croot).generic_u8string();
        if (!safe_relative_path(rel)) {
            send_error(res, 400, rpc::InvalidParams, "invalid 'path': " + p);
            return false;
        }
        return true;
    };
    auto locked_error = [&](httplib::Response& res, const std::string& rel) {
        send_error(res, 423, rpc::InvalidRequest,
                   "'" + rel + "' is locked: another client or the replication has it open (" + rel +
                       ".lock); try again later");
    };

    // Raw body = file contents, stored as <upload_dir>/<path>.
    //   overwrite=1   replace an existing file
    //   ifMatch=SHA   replace it only if it still has this hash ("none": only
    //                 if it does not exist); used by the replication
    svr->Post("/v1/upload", [&](const httplib::Request& req, httplib::Response& res) {
        if (files_off(res)) return;
        auto checked = safe_relative_path(req.get_param_value("path"));
        if (!checked) {
            send_error(res, 400, rpc::InvalidParams,
                       "invalid 'path': give a relative path without '..', drive letters or special characters");
            return;
        }
        fs::path target;
        std::string rel;
        if (!resolve(*checked, false, target, rel, res)) return;
        if (req.body.size() > max_upload) {
            send_error(res, 413, rpc::InvalidParams,
                       "file larger than max_upload_mb (" + std::to_string(cfg.max_upload_mb) + " MB)");
            return;
        }
        std::string overwrite_param = req.get_param_value("overwrite");
        bool overwrite = overwrite_param == "1" || overwrite_param == "true";
        bool conditional = req.has_param("ifMatch");
        std::string if_match = req.get_param_value("ifMatch");
        std::string client = client_of(req);
        auto lock = FileLock::acquire(target, client, "write", lock_wait, lock_stale);
        if (!lock) {
            locked_error(res, rel);
            return;
        }
        std::error_code ec;
        bool exists = fs::exists(target, ec);
        if (exists && fs::is_directory(target, ec)) {
            send_error(res, 409, rpc::InvalidParams, "'" + rel + "' is a directory");
            return;
        }
        if (conditional) {
            std::string current = exists ? sha256_file(target) : std::string("none");
            if (current != (if_match.empty() ? std::string("none") : if_match)) {
                send_error(res, 409, rpc::InvalidParams, "'" + rel + "' changed on the server meanwhile");
                return;
            }
        } else if (exists && !overwrite) {
            send_error(res, 409, rpc::InvalidParams, "'" + rel + "' already exists (set overwrite)");
            return;
        }
        std::string err;
        if (!write_file_atomic(target, req.body, &err)) {
            send_error(res, 500, rpc::InternalError, err);
            return;
        }
        lock->release();
        std::string server_path = target.u8string();
        log::info("client '", client, "' uploaded ", rel, " (", req.body.size(), " bytes)");
        send_json(res, {{"path", server_path},
                        {"relativePath", rel},
                        {"root", store->root()},
                        {"client", client},
                        {"size", req.body.size()},
                        {"sha256", sha256_hex(req.body)}});
    });

    // Sends a file of the folder (relative path or absolute path inside it).
    const size_t max_download = static_cast<size_t>(cfg.max_download_mb) * 1024 * 1024;
    svr->Get("/v1/download", [&](const httplib::Request& req, httplib::Response& res) {
        if (files_off(res)) return;
        fs::path target;
        std::string rel;
        if (!resolve(req.get_param_value("path"), true, target, rel, res)) return;
        std::error_code ec;
        if (!fs::is_regular_file(target, ec)) {
            send_error(res, 404, rpc::InvalidParams, "no such file: " + target.u8string());
            return;
        }
        auto size = fs::file_size(target, ec);
        if (ec || size > max_download) {
            send_error(res, 413, rpc::InvalidParams,
                       "file larger than max_download_mb (" + std::to_string(cfg.max_download_mb) + " MB)");
            return;
        }
        std::string client = client_of(req);
        auto lock = FileLock::acquire(target, client, "read", lock_wait, lock_stale);
        if (!lock) {
            locked_error(res, rel);
            return;
        }
        std::string data;
        bool ok = read_whole_file(target, data);
        lock->release();
        if (!ok) {
            send_error(res, 404, rpc::InternalError, "cannot read " + target.u8string());
            return;
        }
        log::debug("client '", client, "' downloaded ", rel, " (", data.size(), " bytes)");
        res.set_header("X-Server-Path", target.u8string());
        res.set_header("X-Relative-Path", rel);
        res.set_header("X-Content-SHA256", sha256_hex(data));
        res.set_content(std::move(data), "application/octet-stream");
    });

    // Removes a file: {path, ifMatch?} (only if it still has that hash).
    svr->Post("/v1/delete", [&](const httplib::Request& req, httplib::Response& res) {
        if (files_off(res)) return;
        json body = json::parse(req.body, nullptr, false);
        if (body.is_discarded() || !body.is_object() || !body.contains("path") || !body["path"].is_string()) {
            send_error(res, 400, rpc::InvalidRequest, "expected {path, ifMatch?}");
            return;
        }
        fs::path target;
        std::string rel;
        if (!resolve(body["path"].get<std::string>(), true, target, rel, res)) return;
        std::error_code ec;
        if (!fs::is_regular_file(target, ec)) {
            send_error(res, 404, rpc::InvalidParams, "no such file: " + rel);
            return;
        }
        std::string client = client_of(req);
        auto lock = FileLock::acquire(target, client, "delete", lock_wait, lock_stale);
        if (!lock) {
            locked_error(res, rel);
            return;
        }
        if (body.contains("ifMatch") && body["ifMatch"].is_string() && sha256_file(target) != body["ifMatch"]) {
            send_error(res, 409, rpc::InvalidParams, "'" + rel + "' changed on the server meanwhile");
            return;
        }
        fs::remove(target, ec);
        lock->release();
        if (ec) {
            send_error(res, 500, rpc::InternalError, "cannot delete " + rel + ": " + ec.message());
            return;
        }
        log::info("client '", client, "' deleted ", rel);
        send_json(res, {{"ok", true}, {"relativePath", rel}});
    });

    // Lists the folder (or a subdirectory). Links that lead outside it and
    // the proxy's own files are left out; at most 5000 entries.
    svr->Get("/v1/files", [&](const httplib::Request& req, httplib::Response& res) {
        if (files_off(res)) return;
        fs::path croot = fs::u8path(store->root());
        std::string sub = req.get_param_value("path");
        fs::path dir = croot;
        std::error_code ec;
        if (!sub.empty() && sub != "." && sub != "/") {
            std::string rel;
            if (!resolve(sub, true, dir, rel, res)) return;
            if (!fs::is_directory(dir, ec)) {
                send_error(res, 404, rpc::InvalidParams, "no such directory: " + dir.u8string());
                return;
            }
        }
        std::string recursive_param = req.get_param_value("recursive");
        bool recursive = recursive_param != "0" && recursive_param != "false";

        const size_t limit = 5000;
        json entries = json::array();
        bool truncated = false;
        auto add = [&](const fs::directory_entry& e) -> bool {
            if (entries.size() >= limit) {
                truncated = true;
                return false;
            }
            std::error_code ec2;
            std::string name = e.path().filename().u8string();
            if (is_internal_name(name)) return true;
            fs::path real = fs::weakly_canonical(e.path(), ec2);
            if (ec2 || !path_within(croot, real)) return true;  // link leading outside
            bool is_dir = fs::is_directory(real, ec2);
            json item{{"path", e.path().lexically_relative(croot).generic_u8string()},
                      {"type", is_dir ? "directory" : "file"},
                      {"modified", iso_mtime(real)}};
            if (!is_dir) {
                item["size"] = fs::file_size(real, ec2);
                if (FileLock::held(e.path(), lock_stale)) item["locked"] = true;
            }
            entries.push_back(std::move(item));
            return true;
        };
        if (recursive) {
            for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
                 !ec && it != end; it.increment(ec)) {
                if (!add(*it)) break;
            }
        } else {
            for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
                 !ec && it != end; it.increment(ec)) {
                if (!add(*it)) break;
            }
        }
        std::sort(entries.begin(), entries.end(),
                  [](const json& a, const json& b) { return a["path"].get<std::string>() < b["path"].get<std::string>(); });
        send_json(res, {{"root", croot.u8string()},
                        {"path", dir == croot ? std::string() : dir.lexically_relative(croot).generic_u8string()},
                        {"entries", entries},
                        {"truncated", truncated}});
    });

    // On-demand replication: the current state of the paths a worker is
    // about to use. {paths: [relative...]} -> FileStore::describe
    svr->Post("/v1/files/describe", [&](const httplib::Request& req, httplib::Response& res) {
        if (files_off(res)) return;
        json body = json::parse(req.body, nullptr, false);
        if (body.is_discarded() || !body.is_object() || !body.contains("paths") || !body["paths"].is_array()) {
            send_error(res, 400, rpc::InvalidRequest, "expected {paths: [...]}");
            return;
        }
        std::vector<std::string> paths;
        for (const auto& p : body["paths"]) {
            if (p.is_string() && paths.size() < 1000) paths.push_back(p.get<std::string>());
        }
        send_json(res, store->describe(paths));
    });

    svr->Get("/v1/nodes", [&](const httplib::Request&, httplib::Response& res) { send_json(res, registry.nodes()); });

    // Worker nodes: mcp-proxy-client --worker registers with its benchmark,
    // receives the specs of the services marked pool.workers, then long-polls
    // for calls and posts their results.
    auto worker_endpoint = [&](const httplib::Request& req, httplib::Response& res,
                               const std::function<json(const std::string&, const json&)>& fn) {
        json body = req.body.empty() ? json::object() : json::parse(req.body, nullptr, false);
        if (body.is_discarded() || !body.is_object()) {
            send_error(res, 400, rpc::InvalidRequest, "expected a JSON object");
            return;
        }
        try {
            send_json(res, fn(client_of(req), body));
        } catch (const WorkerApiError& e) {
            send_error(res, e.status, rpc::InvalidRequest, e.what());
        } catch (const std::exception& e) {
            send_error(res, 500, rpc::InternalError, e.what());
        }
    };
    svr->Post("/v1/workers/register", [&](const httplib::Request& req, httplib::Response& res) {
        worker_endpoint(req, res, [&](const std::string& client, const json& body) {
            return registry.worker_register(client, req.remote_addr, body);
        });
    });
    svr->Post("/v1/workers/poll", [&](const httplib::Request& req, httplib::Response& res) {
        worker_endpoint(req, res, [&](const std::string& client, const json& body) {
            int wait = body.contains("waitSec") && body["waitSec"].is_number_integer() ? body["waitSec"].get<int>() : 20;
            return registry.worker_poll(client, body, std::chrono::seconds(std::max(0, std::min(wait, 20))));
        });
    });
    svr->Post("/v1/workers/result", [&](const httplib::Request& req, httplib::Response& res) {
        worker_endpoint(req, res, [&](const std::string& client, const json& body) {
            registry.worker_result(client, body);
            return json{{"ok", true}};
        });
    });
    svr->Post("/v1/workers/unregister", [&](const httplib::Request& req, httplib::Response& res) {
        worker_endpoint(req, res, [&](const std::string& client, const json& body) {
            registry.worker_unregister(client, body);
            return json{{"ok", true}};
        });
    });

    svr->Post("/v1/reload", [&](const httplib::Request& req, httplib::Response& res) {
        json body = req.body.empty() ? json::object() : json::parse(req.body, nullptr, false);
        if (body.is_discarded() || !body.is_object()) {
            send_error(res, 400, rpc::InvalidRequest, "expected a JSON object");
            return;
        }
        std::optional<std::string> server;
        if (body.contains("server") && body["server"].is_string() && !body["server"].get<std::string>().empty())
            server = body["server"].get<std::string>();
        bool restart = body.value("restart", false);
        try {
            registry.reload(server, restart);
            log::info("reload requested", server ? " for " + *server : std::string(), restart ? " (restart)" : "");
            send_json(res, {{"version", registry.version()}});
        } catch (const std::exception& e) {
            send_error(res, 400, rpc::InvalidParams, e.what());
        }
    });

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
#ifdef SIGBREAK
    std::signal(SIGBREAK, on_signal);  // Ctrl+Break on Windows
#endif
#ifdef SIGHUP
    // The ssh session ended: close in order, unless the server was started with nohup.
    if (std::signal(SIGHUP, SIG_IGN) != SIG_IGN) std::signal(SIGHUP, on_signal);
#endif

    // Closing, in this order: tell the workers and close the local MCP servers (the calls waiting for
    // them fail), let the calls end, drop the workers still holding one, stop accepting, leave. Every
    // MCP server runs in a process group of its own, so the terminal's Ctrl+C never reaches it: only
    // this server can close it. It leaves anyway after the grace period, or at a second signal.
    std::atomic<bool> done{false};
    const auto grace = std::chrono::milliseconds(static_cast<long long>(std::max(0.5, shutdown_grace) * 1000));
    std::thread closer([&] {
        using Clock = std::chrono::steady_clock;
        const auto tick = std::chrono::milliseconds(50);
        while (!done && g_signals == 0) std::this_thread::sleep_for(tick);
        if (done) return;
        const auto t0 = Clock::now();
        log::info("signal received: closing (a second signal, or ", std::chrono::duration_cast<std::chrono::seconds>(grace).count(),
                  " s, makes it leave at once)");
        registry.begin_shutdown();
        while (!done && !registry.drain(tick) && g_signals < 2 && Clock::now() - t0 < grace * 6 / 10) {
        }
        registry.abandon_workers("the proxy server is shutting down");
        while (!done) {
            svr->stop();  // repeated: harmless, and covers a signal that came before listen() started
            if (g_signals >= 2 || Clock::now() - t0 >= grace) {
                log::warn("closing takes too long: ending the MCP servers and leaving");
                stop_grace_ms() = 0;
                registry.join_stoppers();
                std::fflush(stdout);
                std::fflush(stderr);
                std::_Exit(130);
            }
            std::this_thread::sleep_for(tick);
        }
    });

    log::info("mcp-proxy-server ", MCP_PROXY_VERSION, " listening on ", cfg.public_key_file.empty() ? "http" : "https", "://",
              cfg.host, ":", cfg.port, " (config ", config_path, ")");
    bool ok = svr->listen(cfg.host, cfg.port);
    if (!ok) log::error("cannot listen on ", cfg.host, ":", cfg.port);
    log::info("shutting down");
    registry.shutdown();
    done = true;
    closer.join();
    return ok ? 0 : 1;
}
