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

#include "common/crypto.hpp"
#include "common/jsonrpc.hpp"
#include "common/log.hpp"
#include "server/registry.hpp"

#include <httplib.h>

#include <csignal>
#include <ctime>
#include <fstream>
#include <sstream>
#include <cstdlib>
#include <iostream>
#include <set>

using namespace mcpp;

namespace {

httplib::Server* g_server = nullptr;

void on_signal(int) {
    if (g_server) g_server->stop();
}

#ifndef MCP_PROXY_DEFAULT_CONFIG
#define MCP_PROXY_DEFAULT_CONFIG "mcp-proxy-server.json"
#endif

void usage() {
    std::cout << "mcp-proxy-server " MCP_PROXY_VERSION "\n\n"
                 "Usage: mcp-proxy-server [--config FILE] [options]\n"
                 "       mcp-proxy-server [--config FILE] --gen-client-key CLIENT [--days N]\n"
                 "       mcp-proxy-server [--config FILE] --check-config\n\n"
                 "  --config FILE         main configuration (default: " MCP_PROXY_DEFAULT_CONFIG ")\n"
                 "  --host HOST           listen address (overrides listen.host)\n"
                 "  --port PORT           listen port (overrides listen.port)\n"
                 "  --token TOKEN         shared bearer token accepted besides client keys (or env MCP_PROXY_TOKEN)\n"
                 "  --gen-client-key NAME print a client key signed with secret_key_file and exit\n"
                 "  --days N              validity of the generated key (default: 0 = no expiry)\n"
                 "  --check-config        load the configuration and the enabled services, print them and exit\n"
                 "  --log-level LEVEL     debug | info | warn | error (default: info)\n"
                 "  --version, --help\n";
}

bool read_file(const std::string& path, std::string& out) {
    std::ifstream f(path, std::ios::binary);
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
    bool check_only = false;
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

    if (check_only) {
        std::cout << "configuration " << config_path << ": ok\n"
                  << "listen " << (cfg.public_key_file.empty() ? "http" : "https") << "://" << cfg.host << ":"
                  << cfg.port << ", max_workers " << cfg.max_workers << "\n"
                  << "client keys: " << (key_secret.empty() ? "off" : "on")
                  << ", shared token: " << (cfg.auth_token.empty() ? "off" : "on") << "\n"
                  << "services_dir: " << (cfg.services_dir.empty() ? "-" : cfg.services_dir) << "\n";
        for (const auto& [name, spec] : cfg.servers) {
            std::cout << "  " << name << ": "
                      << (spec.contains("url") ? "http " + spec["url"].get<std::string>()
                                               : "stdio " + spec.value("command", std::string()))
                      << (spec.value("disabled", false) ? " (disabled)" : "") << "\n";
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
    svr->set_payload_max_length(64 * 1024 * 1024);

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

    g_server = svr.get();
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    log::info("mcp-proxy-server ", MCP_PROXY_VERSION, " listening on ", cfg.public_key_file.empty() ? "http" : "https", "://",
              cfg.host, ":", cfg.port, " (config ", config_path, ")");
    bool ok = svr->listen(cfg.host, cfg.port);
    if (!ok) log::error("cannot listen on ", cfg.host, ":", cfg.port);
    g_server = nullptr;
    log::info("shutting down");
    registry.shutdown();
    return ok ? 0 : 1;
}
