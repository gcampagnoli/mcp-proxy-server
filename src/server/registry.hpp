// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
// Registry of the remote MCP servers: owns their connections, keeps their
// tools/resources/prompts, and bumps a version number whenever the catalog
// changes so that clients can long-poll for updates.
#pragma once

#include "common/jsonrpc.hpp"
#include "server/upstream.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace mcpp {

struct ServerConfig {
    std::string host = "127.0.0.1";
    int port = 8765;
    std::string auth_token;       // optional shared bearer token
    std::string public_key_file;  // TLS certificate (PEM); empty = plain HTTP
    std::string secret_key_file;  // TLS private key (PEM); also signs the client keys
    bool client_keys = true;      // accept keys made by --gen-client-key
    int max_workers = 32;         // requests served in parallel
    std::string services_dir;     // directory of enabled service files (Claude JSON)
    std::vector<std::string> revoked_clients;
    std::string upload_dir;        // files uploaded by clients, in <upload_dir>/<client>/; empty = off
    int max_upload_mb = 100;       // largest accepted upload
    int refresh_interval_sec = 0;  // 0 = only refresh on list_changed / reload
    int request_timeout_ms = 120000;
    int connect_timeout_ms = 30000;
    std::map<std::string, json> servers;  // name -> spec
};

// Parses the main configuration. Throws std::invalid_argument / json errors.
ServerConfig parse_config(const json& j);
// Loads the main file, resolves relative paths against its directory and
// adds the servers of every *.json file in services_dir ({"mcpServers": {...}},
// the Claude Desktop format). A broken service file is logged and skipped.
ServerConfig load_config_file(const std::string& path);
// Changes whenever the main file or the set/contents of the service files change.
std::string config_signature(const std::string& path, const std::string& services_dir);

class WorkerPool {
public:
    explicit WorkerPool(size_t threads);
    ~WorkerPool();
    void post(std::function<void()> task);
    void stop();

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queue_;
    std::vector<std::thread> threads_;
    bool stop_ = false;
};

class Registry {
public:
    Registry(std::string config_path, ServerConfig config);
    ~Registry();

    void start();
    void shutdown();

    // Re-reads the configuration file. Servers whose spec changed are
    // restarted; the others re-fetch their lists. With restart=true the
    // selected server (or all of them, if none is given) is restarted anyway.
    // Throws on a bad configuration or an unknown server.
    void reload(const std::optional<std::string>& server, bool restart);

    json catalog() const;
    uint64_t version() const;
    bool is_revoked(const std::string& client) const;
    // Returns as soon as the version differs from `since`, or at the timeout.
    uint64_t wait_for_change(uint64_t since, Millis timeout);

    // Forwards a request to one remote server. Throws RpcError.
    json call(const std::string& server, const std::string& method, const json& params,
              std::optional<Millis> timeout);

private:
    using Clock = std::chrono::steady_clock;

    struct Lists {
        json tools = json::array();
        json resources = json::array();
        json templates = json::array();
        json prompts = json::array();
    };

    struct Entry {
        json spec;
        bool disabled = false;
        std::string status = "stopped";  // connecting | ready | error | disabled
        std::string error;
        std::string transport;
        std::shared_ptr<Upstream> up;
        uint64_t gen = 0;
        json server_info = json::object();
        std::string instructions;
        Lists lists;
        int failures = 0;
        Clock::time_point next_retry{};
    };

    void apply_config(const ServerConfig& cfg, const std::optional<std::string>& force);
    void connect(const std::string& name, uint64_t gen);
    void refresh(const std::string& name, uint64_t gen);
    void on_upstream_closed(const std::string& name, uint64_t gen);
    Lists fetch_lists(Upstream& up);
    void bump_locked();
    void supervisor_loop();
    void stop_later(std::shared_ptr<Upstream> up);

    std::string config_path_;
    std::string config_sig_;

    mutable std::mutex mu_;
    std::condition_variable changed_cv_;
    ServerConfig config_;
    std::map<std::string, Entry> servers_;
    uint64_t version_ = 1;
    bool stopping_ = false;

    std::mutex reload_mu_;  // serialises reloads (file watcher vs HTTP)
    std::mutex sup_mu_;
    std::condition_variable sup_cv_;
    std::thread supervisor_;
    WorkerPool pool_{8};
};

}  // namespace mcpp
