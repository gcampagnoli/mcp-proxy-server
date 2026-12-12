// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
// A connection from the proxy server to one remote MCP server, over stdio
// (child process) or Streamable HTTP.
#pragma once

#include "common/jsonrpc.hpp"

#include <functional>
#include <memory>
#include <string>

namespace mcpp {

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

}  // namespace mcpp
