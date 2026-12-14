// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
// Worker node (mcp-proxy-client --worker): joins an mcp-proxy-server as a
// slave. It benchmarks this machine, registers with the server, starts the
// services the server marks pool.workers (as many processes as the machine
// holds), and runs the calls the server sends it over a long poll. The
// connection goes from the worker to the server only, so workers may sit
// behind NAT.
#pragma once

#include "client/file_sync.hpp"
#include "client/remote_api.hpp"
#include "common/bench.hpp"
#include "common/upstream.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace mcpp {

struct WorkerOptions {
    std::string name;             // shown on the server (default: host name)
    std::set<std::string> only;   // run only these services (default: all those offered)
    int instances = 0;            // processes per service; 0 = pool.worker_instances, else from the benchmark
    int bench_ms = 1500;
    std::string files_dir;  // replica of the shared folder (default: the server's path)
    bool sync = true;       // replicate the files the calls name
};

class WorkerNode {
public:
    WorkerNode(RemoteApi api, WorkerOptions options);

    // Serves until `stop` becomes true, then unregisters and stops the services.
    int run(const std::atomic<bool>& stop);

private:
    using Clock = std::chrono::steady_clock;

    struct Inst {
        std::shared_ptr<Upstream> up;
        std::string status = "connecting";  // connecting | ready | error
        std::string error;
        uint64_t gen = 0;
        int inflight = 0;
        int failures = 0;
        Clock::time_point next_retry{};
    };
    struct Service {
        json spec;
        PoolSpec pool;
        std::vector<Inst> insts;
        std::string transport;
        json server_info = json::object();
        std::string instructions;
        CatalogLists lists;
        bool has_lists = false;
        uint64_t lists_ver = 0;  // bumped when the lists change
        uint64_t sent_ver = 0;   // last version the server received
    };

    bool register_node();
    void apply_services(const json& specs);
    void connect(const std::string& name, size_t idx, uint64_t gen);
    void refresh(const std::string& name, size_t idx, uint64_t gen);
    void on_closed(const std::string& name, size_t idx, uint64_t gen);
    // Status of every service; `sent` receives the list versions included.
    json status_report(std::map<std::string, uint64_t>& sent, bool& connecting);
    void run_job(const json& job);
    void post_result(const json& body);
    void maintenance_loop();
    void stop_all();
    // The server said it is closing: the services end in order (their calls fail), then the
    // worker waits for the server to come back and registers again.
    void on_server_closing(const std::string& reason);

    RemoteApi api_;
    WorkerOptions opt_;
    Benchmark bench_;

    std::mutex mu_;
    std::condition_variable cv_;  // an instance became free or ready
    std::map<std::string, Service> services_;
    std::string id_;
    std::string sig_;
    std::shared_ptr<FileReplica> replica_;
    uint64_t next_gen_ = 1;
    std::atomic<bool> stopping_{false};
};

}  // namespace mcpp
