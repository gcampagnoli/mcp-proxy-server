// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
// Machine description and a short benchmark of CPU and memory, used to size
// the process pools and to send each call to the fastest free process.
#pragma once

#include "common/jsonrpc.hpp"

#include <cstdint>
#include <string>

namespace mcpp {

struct SystemInfo {
    unsigned cpus = 1;              // logical processors
    uint64_t ram_total_mb = 0;
    uint64_t ram_available_mb = 0;  // free for new processes right now
    std::string cpu_model;
    std::string os;
    std::string hostname;
};

// Fast: no measurement.
SystemInfo system_info();

struct Benchmark {
    SystemInfo sys;
    double cpu_single = 0;  // SHA-256 throughput of one thread, MB/s
    double cpu_multi = 0;   // the same with one thread per logical processor, MB/s in total
    double mem_gbps = 0;    // memory copy bandwidth, GB/s
    double duration_ms = 0;

    json to_json() const;
    // Accepts what to_json produced (missing fields stay 0).
    static Benchmark from_json(const json& j);
};

// Runs for about `duration_ms` (at least 100 ms in total).
Benchmark run_benchmark(int duration_ms = 1500);

// Score of `b` with `ref` worth 100: 60% all-core CPU, 25% single-thread
// CPU, 15% memory bandwidth. Components missing on either side are skipped.
double relative_score(const Benchmark& b, const Benchmark& ref);

// Processes of a service that fit on the machine: one per logical processor,
// fewer if 80% of the available memory does not hold them at ram_mb each.
int auto_instances(const SystemInfo& sys, int ram_mb);

}  // namespace mcpp
