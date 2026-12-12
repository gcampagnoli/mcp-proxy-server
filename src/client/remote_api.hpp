// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
// HTTP client for the mcp-proxy-server API.
#pragma once

#include "common/jsonrpc.hpp"

#include <optional>
#include <string>

namespace mcpp {

class RemoteApi {
public:
    // url: "http(s)://host:port[/prefix]". Throws std::invalid_argument.
    RemoteApi(const std::string& url, std::string token);

    // All of these throw std::runtime_error on transport/HTTP failures.
    json catalog(int timeout_sec = 15) const;
    uint64_t wait_events(uint64_t since, int timeout_sec) const;
    // Throws RpcError for errors reported by the remote MCP server.
    json call(const std::string& server, const std::string& method, const json& params, int timeout_ms) const;
    json reload(const std::optional<std::string>& server, bool restart) const;

    const std::string& url() const { return url_; }

private:
    json get(const std::string& path, int timeout_sec) const;
    json post(const std::string& path, const json& body, int timeout_sec) const;

    std::string url_;
    std::string origin_;
    std::string base_path_;
    std::string token_;
};

}  // namespace mcpp
