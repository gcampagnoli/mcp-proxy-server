// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
// HTTP client for the mcp-proxy-server API.
#pragma once

#include "common/jsonrpc.hpp"

#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace mcpp {

// An HTTP answer other than 200 (the message is the server's, when it sent one).
struct HttpError : std::runtime_error {
    HttpError(int status, const std::string& message) : std::runtime_error(message), status(status) {}
    int status;
};

class RemoteApi {
public:
    // url: "http(s)://host:port[/prefix]". Throws std::invalid_argument.
    // ca_cert: PEM file trusted for the server certificate (e.g. its
    // self-signed server.crt); insecure: skip certificate verification.
    RemoteApi(const std::string& url, std::string token, std::string ca_cert = {}, bool insecure = false);

    // All of these throw std::runtime_error on transport/HTTP failures.
    json catalog(int timeout_sec = 15) const;
    uint64_t wait_events(uint64_t since, int timeout_sec) const;
    // Throws RpcError for errors reported by the remote MCP server.
    // timeout_ms is how long to wait for the answer; with send_timeout=false the
    // server applies its own timeout of the service (which timeout_ms should match).
    json call(const std::string& server, const std::string& method, const json& params, int timeout_ms,
              bool send_timeout = true) const;
    json reload(const std::optional<std::string>& server, bool restart) const;
    // Stores `data` in the server's shared folder as <upload_dir>/<remote_path>;
    // returns {path, relativePath, root, client, size, sha256}. With if_match
    // the file is replaced only if it still has that hash ("none": only if
    // it does not exist).
    json upload(const std::string& remote_path, const std::string& data, bool overwrite,
                const std::optional<std::string>& if_match = std::nullopt) const;
    // Removes a file of the shared folder (only if it still has hash if_match).
    void delete_file(const std::string& remote_path, const std::optional<std::string>& if_match) const;
    // Current state of some paths of the shared folder (folders expanded):
    // {root, rootId, files: [{path, size, sha256, locked?}], directories, missing}.
    json describe(const std::vector<std::string>& paths) const;

    struct Download {
        std::string data;
        std::string server_path;
        std::string relative_path;
        std::string sha256;  // as announced by the server
    };
    // Fetches a file of the shared folder (relative path or absolute path
    // inside it).
    Download download(const std::string& remote_path) const;
    // Lists the shared folder on the server (or a subdirectory of it):
    // {root, path, entries: [{path, type, size?, modified}], truncated}.
    json files(const std::string& remote_path, bool recursive) const;

    // This machine and the worker nodes: {server, workers, ...}.
    json nodes() const { return get("/v1/nodes", 15); }

    const std::string& url() const { return url_; }

    // Raw API access (paths relative to the server URL). Throw HttpError for
    // HTTP errors, std::runtime_error for transport failures.
    json get(const std::string& path, int timeout_sec) const;
    json post(const std::string& path, const json& body, int timeout_sec) const;

private:
    struct Pool;  // idle keep-alive connections, shared by the copies of this object
    void configure(void* client, int read_timeout_sec) const;

    std::string url_;
    std::string origin_;
    std::string base_path_;
    std::string token_;
    std::string ca_cert_;
    bool insecure_ = false;
    std::shared_ptr<Pool> pool_;
};

}  // namespace mcpp
