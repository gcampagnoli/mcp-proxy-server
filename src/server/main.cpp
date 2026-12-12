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

#include "common/jsonrpc.hpp"
#include "common/log.hpp"
#include "server/registry.hpp"

#include <httplib.h>

#include <csignal>
#include <cstdlib>
#include <iostream>
#include <set>

using namespace mcpp;

namespace {

httplib::Server* g_server = nullptr;

void on_signal(int) {
    if (g_server) g_server->stop();
}

void usage() {
    std::cout << "mcp-proxy-server " MCP_PROXY_VERSION "\n\n"
                 "Usage: mcp-proxy-server [--config FILE] [options]\n\n"
                 "  --config FILE      configuration file (default: mcp-proxy-server.json)\n"
                 "  --host HOST        listen address (overrides listen.host)\n"
                 "  --port PORT        listen port (overrides listen.port)\n"
                 "  --token TOKEN      bearer token required from clients (or env MCP_PROXY_TOKEN)\n"
                 "  --tls-cert FILE    PEM certificate: serve HTTPS\n"
                 "  --tls-key FILE     PEM private key\n"
                 "  --log-level LEVEL  debug | info | warn | error (default: info)\n"
                 "  --version, --help\n";
}

void send_json(httplib::Response& res, const json& j, int status = 200) {
    res.status = status;
    res.set_content(dump_safe(j), "application/json");
}

void send_error(httplib::Response& res, int status, int code, const std::string& message) {
    send_json(res, {{"error", {{"code", code}, {"message", message}}}}, status);
}

bool constant_time_equal(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    return diff == 0;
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
    std::string config_path = "mcp-proxy-server.json";
    std::string host, token, tls_cert, tls_key;
    int port = -1;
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
        else if (a == "--tls-cert") tls_cert = next();
        else if (a == "--tls-key") tls_key = next();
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
        log::error("configuration error: ", e.what());
        return 1;
    }
    if (!host.empty()) cfg.host = host;
    if (port >= 0) cfg.port = port;
    if (!token.empty()) cfg.auth_token = token;
    if (cfg.auth_token.empty()) {
        if (const char* env = std::getenv("MCP_PROXY_TOKEN")) cfg.auth_token = env;
    }
    if (!tls_cert.empty()) cfg.tls_cert = tls_cert;
    if (!tls_key.empty()) cfg.tls_key = tls_key;

    std::unique_ptr<httplib::Server> svr;
    if (!cfg.tls_cert.empty() || !cfg.tls_key.empty()) {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
        svr = std::make_unique<httplib::SSLServer>(cfg.tls_cert.c_str(), cfg.tls_key.c_str());
        if (!svr->is_valid()) {
            log::error("cannot load the TLS certificate/key");
            return 1;
        }
#else
        log::error("this build has no TLS support");
        return 1;
#endif
    } else {
        svr = std::make_unique<httplib::Server>();
    }
    if (cfg.auth_token.empty() && cfg.host != "127.0.0.1" && cfg.host != "localhost" && cfg.host != "::1") {
        log::warn("listening on ", cfg.host, " without auth_token: anyone who can reach the port can use the tools");
    }

    Registry registry(config_path, cfg);
    registry.start();

    // Long polls hold a thread each: keep a generous pool.
    svr->new_task_queue = [] { return new httplib::ThreadPool(64); };
    svr->set_read_timeout(std::chrono::seconds(30));
    svr->set_write_timeout(std::chrono::seconds(30));
    svr->set_payload_max_length(64 * 1024 * 1024);

    const std::string expected_auth = cfg.auth_token.empty() ? "" : "Bearer " + cfg.auth_token;
    svr->set_pre_routing_handler([&](const httplib::Request& req, httplib::Response& res) {
        if (expected_auth.empty() || req.path == "/v1/health") return httplib::Server::HandlerResponse::Unhandled;
        if (!constant_time_equal(req.get_header_value("Authorization"), expected_auth)) {
            send_error(res, 401, rpc::InvalidRequest, "unauthorized");
            return httplib::Server::HandlerResponse::Handled;
        }
        return httplib::Server::HandlerResponse::Unhandled;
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

    log::info("mcp-proxy-server ", MCP_PROXY_VERSION, " listening on ", cfg.tls_cert.empty() ? "http" : "https", "://",
              cfg.host, ":", cfg.port, " (config ", config_path, ")");
    bool ok = svr->listen(cfg.host, cfg.port);
    if (!ok) log::error("cannot listen on ", cfg.host, ":", cfg.port);
    g_server = nullptr;
    log::info("shutting down");
    registry.shutdown();
    return ok ? 0 : 1;
}
