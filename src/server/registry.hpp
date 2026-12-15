// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
// Registry of the remote MCP servers: owns their connections, keeps their
// tools/resources/prompts, and bumps a version number whenever the catalog
// changes so that clients can long-poll for updates.
//
// Every service is a pool of "slots": its processes on this machine
// (pool.instances, each taking pool.concurrency calls at a time) and the
// processes worker nodes run for it (mcp-proxy-client --worker). A call takes
// the free slot of the fastest machine, judged by its benchmark and by how
// busy its processors already are; when every slot is busy it waits in line
// like a task of a thread pool.
#pragma once

#include "common/bench.hpp"
#include "common/jsonrpc.hpp"
#include "common/upstream.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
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
    std::vector<std::string> worker_clients;  // clients that may join as worker nodes ("*" = any)
    int benchmark_ms = 1500;       // benchmark of this machine at startup; 0 = skip
    std::string upload_dir;        // files uploaded by clients, in <upload_dir>/<client>/; empty = off
    int max_upload_mb = 100;       // largest accepted upload
    int max_download_mb = 100;     // largest file served by /v1/download
    int lock_wait_ms = 30000;      // how long an open waits for another holder's .lock
    int lock_stale_sec = 600;      // older .lock files are left over by crashes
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

// Errors of the worker-node API, with the HTTP status to answer.
struct WorkerApiError : std::runtime_error {
    WorkerApiError(int status, const std::string& message) : std::runtime_error(message), status(status) {}
    int status;
};

class Registry {
public:
    Registry(std::string config_path, ServerConfig config);
    ~Registry();

    void start();
    void shutdown();
    // The first half of shutdown(), safe to call from another thread while the HTTP server still
    // answers: refuses new calls, wakes every long poll (the workers are told to close their
    // services), fails the calls not yet handed to a worker, and closes the local server
    // processes in the background.
    void begin_shutdown();
    // Waits until no call is in progress, at most `max`. True if none is left.
    bool drain(Millis max);
    // Drops the workers: the calls still running on them fail.
    void abandon_workers(const std::string& why);
    // Waits for the background closing of the local server processes.
    void join_stoppers();
    bool stopping() const;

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

    // Forwards a request to one remote server, through a free slot of its
    // pool (waiting for one if all are busy). Throws RpcError.
    json call(const std::string& server, const std::string& method, const json& params,
              std::optional<Millis> timeout);

    // This machine and the worker nodes, with benchmarks and load.
    json nodes() const;

    // Worker-node API (POST /v1/workers/...). `client` is the authenticated
    // client name. Throw WorkerApiError.
    json worker_register(const std::string& client, const std::string& address, const json& body);
    json worker_poll(const std::string& client, const json& body, Millis wait);
    void worker_result(const std::string& client, const json& body);
    void worker_unregister(const std::string& client, const json& body);

    // The shared file folder, if any ({root, rootId}), sent to the workers
    // when they register.
    std::function<json()> files_info;

private:
    using Clock = std::chrono::steady_clock;
    using Lists = CatalogLists;

    struct Instance {  // one process (or HTTP connection) of a service on this machine
        std::shared_ptr<Upstream> up;
        std::string status = "connecting";  // connecting | ready | error
        std::string error;
        uint64_t gen = 0;
        int inflight = 0;
        uint64_t calls = 0;
        int failures = 0;
        Clock::time_point next_retry{};
    };

    struct Entry {
        json spec;
        PoolSpec pool;
        bool disabled = false;
        int64_t request_timeout_ms = 0;  // "request_timeout_ms" of the service; 0 = the global one
        std::vector<Instance> locals;
        std::string transport;
        json server_info = json::object();
        std::string instructions;
        Lists lists;  // from the local instances
        bool has_lists = false;
        int waiting = 0;  // calls queued for a free slot
    };

    struct JobOutcome {
        bool ok = false;
        bool not_started = false;  // the worker left before taking it: retry elsewhere
        json value;                // result, or error object
    };
    struct Job {
        uint64_t id = 0;
        std::string server, method;
        json params;
        int64_t timeout_ms = 0;
        std::promise<JobOutcome> promise;
    };

    struct WorkerService {
        std::string status = "connecting";
        std::string error;
        int capacity = 0;  // calls it takes at a time
        int instances = 0;
        int inflight = 0;
        std::string transport;
        json server_info = json::object();
        std::string instructions;
        Lists lists;
        bool has_lists = false;
    };

    struct Worker {
        std::string id, name, client, address, version;
        Benchmark bench;
        uint64_t ram_available_mb = 0;
        Clock::time_point registered, last_seen;
        int polling = 0;
        std::map<std::string, WorkerService> services;
        std::deque<std::shared_ptr<Job>> queue;            // waiting for the next poll
        std::map<uint64_t, std::shared_ptr<Job>> running;  // sent to the worker
        int busy = 0;
        uint64_t completed = 0, failed = 0;
    };

    // A reserved place to run one call.
    struct Slot {
        bool local = true;
        size_t index = 0;
        uint64_t gen = 0;
        std::shared_ptr<Upstream> up;
        std::string worker;
    };

    void apply_config(const ServerConfig& cfg, const std::optional<std::string>& force);
    void connect(const std::string& name, size_t idx, uint64_t gen);
    void refresh(const std::string& name, size_t idx, uint64_t gen);
    void on_upstream_closed(const std::string& name, size_t idx, uint64_t gen);
    void bump_locked();
    void supervisor_loop();
    void stop_later(std::shared_ptr<Upstream> up);

    // Effective state of a service: its local instances and the workers.
    std::string status_locked(const std::string& name, const Entry& e, std::string* error) const;
    const Lists* lists_locked(const std::string& name, const Entry& e, json* info, std::string* instructions,
                              std::string* transport) const;
    Slot acquire(const std::string& server, Clock::time_point deadline);
    void release(const std::string& server, const Slot& slot);
    JobOutcome run_on_worker(const std::string& server, const Slot& slot, const std::string& method, const json& params,
                             Millis timeout);
    void drop_worker_locked(const std::string& id, const std::string& why);
    Worker& worker_of_locked(const std::string& client, const json& body);
    void rebuild_worker_specs_locked();

    std::string config_path_;
    std::string config_sig_;

    mutable std::mutex mu_;
    std::condition_variable changed_cv_;
    std::condition_variable slot_cv_;  // a slot was freed or appeared
    std::condition_variable jobs_cv_;  // a job was queued for a worker
    std::condition_variable idle_cv_;  // a call ended
    ServerConfig config_;
    std::map<std::string, Entry> servers_;
    uint64_t version_ = 1;
    uint64_t next_gen_ = 1;
    bool stopping_ = false;
    bool shut_down_ = false;

    Benchmark local_bench_;
    bool local_bench_done_ = false;
    int local_busy_ = 0;
    int calls_in_progress_ = 0;  // each holds an HTTP thread
    int event_waiters_ = 0;      // clients long-polling /v1/events
    std::map<std::string, Worker> workers_;
    json worker_specs_ = json::object();
    std::string worker_specs_sig_;
    uint64_t next_job_ = 1;

    std::mutex reload_mu_;  // serialises reloads (file watcher vs HTTP)
    std::mutex sup_mu_;
    std::condition_variable sup_cv_;
    std::thread supervisor_;
    std::mutex stop_mu_;
    std::vector<std::thread> stoppers_;  // closing the local server processes
    WorkerPool pool_{8};
};

}  // namespace mcpp
