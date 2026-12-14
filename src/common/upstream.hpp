// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
// A connection from the proxy server (or a worker node) to one MCP server,
// over stdio (child process) or Streamable HTTP, plus the "pool" settings of
// a service.
#pragma once

#include "common/jsonrpc.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <string>

namespace mcpp {

// How long stop() leaves a stdio server to end by itself once its input is closed (an orderly
// close: it finishes or cancels its work and exits) before it is terminated. Milliseconds; 0
// terminates at once.
std::atomic<int>& stop_grace_ms();

class Upstream {
public:
    virtual ~Upstream() = default;

    // Opens the transport (spawns the process). Throws on failure.
    virtual void start() = 0;
    // Closes the transport; pending requests fail. Idempotent.
    virtual void stop() = 0;
    virtual bool alive() const = 0;
    virtual std::string transport() const = 0;

    // Sends a request and waits for its result. Throws RpcError.
    virtual json request(const std::string& method, const json& params, Millis timeout) = 0;
    virtual void notify(const std::string& method, const json& params) = 0;

    // MCP initialize + notifications/initialized.
    void handshake(Millis timeout);
    // Follows nextCursor until the list is complete.
    json list_all(const std::string& method, const std::string& key, Millis timeout);

    const json& server_info() const { return server_info_; }
    const json& capabilities() const { return capabilities_; }
    const std::string& instructions() const { return instructions_; }
    const std::string& protocol_version() const { return protocol_version_; }

    // Set before start(). Called from transport threads.
    std::function<void(const std::string& method, const json& params)> on_notification;
    std::function<void()> on_closed;

protected:
    json server_info_ = json::object();
    json capabilities_ = json::object();
    std::string instructions_;
    std::string protocol_version_;
};

// spec: {"command": "...", "args": [...], "env": {...}, "cwd": "..."}
//    or {"url": "https://...", "headers": {...}}
// Throws std::invalid_argument on a malformed spec.
std::shared_ptr<Upstream> make_upstream(const std::string& name, const json& spec);

// The tools, resources, resource templates and prompts of a server.
struct CatalogLists {
    json tools = json::array();
    json resources = json::array();
    json templates = json::array();
    json prompts = json::array();
    bool operator==(const CatalogLists& o) const {
        return tools == o.tools && resources == o.resources && templates == o.templates && prompts == o.prompts;
    }
    bool operator!=(const CatalogLists& o) const { return !(*this == o); }
    json to_json() const;
    static CatalogLists from_json(const json& j);
};

// Fetches every list the server declares. Throws RpcError.
CatalogLists fetch_lists(Upstream& up, Millis timeout);

// "pool" of a service spec: how many processes of the same server run and
// how many calls each one takes at a time. Without "pool" a service has one
// process that takes any number of calls (and never runs on worker nodes).
//   "pool": {"instances": 2 | "auto",     processes on the proxy server (0 = workers only)
//            "concurrency": 1,           calls in parallel per process (0 = unlimited)
//            "ram_mb": 512,              memory one process needs (sizes "auto")
//            "workers": true,            worker nodes may run it too
//            "worker_instances": "auto"} processes on each worker node
struct PoolSpec {
    bool present = false;
    int instances = 1;         // -1 = auto
    int concurrency = 0;       // 0 = unlimited
    int ram_mb = 512;
    bool workers = false;
    int worker_instances = -1;  // -1 = auto
};
// Throws std::invalid_argument on bad values.
PoolSpec parse_pool(const json& spec);

}  // namespace mcpp
