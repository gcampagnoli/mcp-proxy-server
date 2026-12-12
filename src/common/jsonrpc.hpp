// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
// JSON-RPC 2.0 / MCP helpers shared by the server and the client.
#pragma once

#include <nlohmann/json.hpp>

#include <chrono>
#include <stdexcept>
#include <string>
#include <vector>

namespace mcpp {

using json = nlohmann::json;
using Millis = std::chrono::milliseconds;

// Latest MCP protocol revision this proxy speaks, newest first.
inline const std::vector<std::string>& supported_protocol_versions() {
    static const std::vector<std::string> v{"2025-06-18", "2025-03-26", "2024-11-05"};
    return v;
}
inline const std::string& latest_protocol_version() { return supported_protocol_versions().front(); }

namespace rpc {
enum Code : int {
    ParseError = -32700,
    InvalidRequest = -32600,
    MethodNotFound = -32601,
    InvalidParams = -32602,
    InternalError = -32603,
    ServerUnavailable = -32000,  // upstream down / proxy server unreachable
    Timeout = -32001,
};
}  // namespace rpc

// A JSON-RPC error that travels unchanged from the remote MCP server to the
// local MCP host.
class RpcError : public std::runtime_error {
public:
    RpcError(int code, const std::string& message, json data = nullptr)
        : std::runtime_error(message), code_(code), data_(std::move(data)) {}

    int code() const { return code_; }
    const json& data() const { return data_; }

    json to_json() const {
        json e{{"code", code_}, {"message", what()}};
        if (!data_.is_null()) e["data"] = data_;
        return e;
    }

    static RpcError from_json(const json& e) {
        if (!e.is_object()) return RpcError(rpc::InternalError, "malformed error object");
        int code = e.contains("code") && e["code"].is_number_integer() ? e["code"].get<int>()
                                                                        : rpc::InternalError;
        std::string msg = e.contains("message") && e["message"].is_string()
                              ? e["message"].get<std::string>()
                              : std::string("unknown error");
        return RpcError(code, msg, e.contains("data") ? e["data"] : json());
    }

private:
    int code_;
    json data_;
};

inline json make_request(const json& id, const std::string& method, const json& params) {
    json m{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}};
    if (!params.is_null()) m["params"] = params;
    return m;
}

inline json make_notification(const std::string& method, const json& params = nullptr) {
    json m{{"jsonrpc", "2.0"}, {"method", method}};
    if (!params.is_null()) m["params"] = params;
    return m;
}

inline json make_result(const json& id, const json& result) {
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}};
}

inline json make_error(const json& id, const RpcError& e) {
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"error", e.to_json()}};
}

// Serialises JSON coming from third parties without throwing on bad UTF-8.
inline std::string dump_safe(const json& j) {
    return j.dump(-1, ' ', false, json::error_handler_t::replace);
}

}  // namespace mcpp
