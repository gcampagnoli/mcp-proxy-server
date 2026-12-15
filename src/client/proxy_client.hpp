// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
// Local stdio MCP server that re-exposes everything the remote
// mcp-proxy-server aggregates. Every tool and prompt is renamed
// "<remote server><separator><name>", resources become
// "mcp-proxy://<remote server>/<original uri>". When the remote catalog
// changes the client emits notifications/{tools,resources,prompts}/list_changed
// and it offers a "<prefix><separator>reload" tool.
#pragma once

#include "client/remote_api.hpp"
#include "common/jsonrpc.hpp"

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>

namespace mcpp {

struct ClientOptions {
    std::string separator = "__";
    std::string local_prefix = "proxy";  // reload/status tools: proxy__reload, proxy__status
    bool local_tools = true;
    int call_timeout_ms = 0;  // 0 = the timeout of each service (requestTimeoutMs of the catalog)
    int poll_timeout_sec = 25;
};

class ProxyClient {
public:
    ProxyClient(RemoteApi api, ClientOptions options);

    // Serves MCP over stdin/stdout until stdin closes.
    int run();

    // Exposed for tests: the URI wrapping used for remote resources.
    static std::string wrap_uri(const std::string& server, const std::string& uri);
    static std::optional<std::pair<std::string, std::string>> unwrap_uri(const std::string& uri);

private:
    struct Route {
        std::string server;
        std::string name;
    };
    struct Built {
        json tools = json::array();
        json resources = json::array();
        json templates = json::array();
        json prompts = json::array();
        std::map<std::string, Route> tool_routes;
        std::map<std::string, Route> prompt_routes;
        std::map<std::string, int> timeouts_ms;  // requestTimeoutMs of each server
        std::string instructions;
    };

    void handle_message(const json& msg);
    void respond(const json& id, const std::string& method, const json& params);
    json dispatch(const std::string& method, const json& params);
    void send(const json& msg);

    json do_initialize(const json& params);
    json do_tools_call(const json& params);
    json do_resources_read(const json& params);
    json do_prompts_get(const json& params);
    json do_complete(const json& params);
    json tool_reload(const json& args);
    json tool_status();
    json tool_upload(const json& args);
    json tool_download(const json& args);
    json tool_files(const json& args);
    json tool_nodes();

    bool refresh_catalog();
    Built build(const json& catalog) const;
    json local_tool_defs() const;
    std::string local_name(const std::string& what) const;
    std::string unique_name(const std::string& server, const std::string& name, std::set<std::string>& used) const;
    std::optional<Route> find_route(bool tool, const std::string& name);
    // Forwards a call with --timeout-ms, or else with the server's timeout of the service.
    json forward(const std::string& server, const std::string& method, const json& params);
    void watcher_loop();

    RemoteApi api_;
    ClientOptions opt_;

    std::mutex out_mu_;
    std::mutex refresh_mu_;
    mutable std::mutex cat_mu_;
    Built built_;
    json raw_catalog_ = json::object();
    uint64_t version_ = 0;
    bool have_catalog_ = false;

    std::atomic<bool> initialized_{false};
    std::atomic<bool> stop_{false};
    std::mutex inflight_mu_;
    std::condition_variable inflight_cv_;
    int inflight_ = 0;
};

}  // namespace mcpp
