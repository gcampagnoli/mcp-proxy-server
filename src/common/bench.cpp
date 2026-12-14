// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#include "common/bench.hpp"

#include "common/crypto.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/utsname.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif
#endif

namespace mcpp {

namespace {

using Clock = std::chrono::steady_clock;

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.pop_back();
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    return s.substr(i);
}

#ifndef _WIN32
// Value of "key: value" in a /proc file, or "".
std::string proc_value(const char* file, const std::string& key) {
    std::ifstream f(file);
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind(key, 0) != 0) continue;
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        if (trim(line.substr(0, colon)) != key) continue;
        return trim(line.substr(colon + 1));
    }
    return {};
}

uint64_t proc_kb(const std::string& key) {
    std::string v = proc_value("/proc/meminfo", key);
    return v.empty() ? 0 : std::strtoull(v.c_str(), nullptr, 10);
}
#endif

// MB/s of SHA-256 over 64 KiB blocks on one thread, until `until`.
double hash_rate(Clock::time_point until, std::atomic<bool>* go = nullptr) {
    if (go) {
        while (!go->load()) std::this_thread::yield();
    }
    std::string block(64 * 1024, '\0');
    for (size_t i = 0; i < block.size(); ++i) block[i] = static_cast<char>(i * 131 + 7);
    uint64_t bytes = 0;
    auto start = Clock::now();
    auto now = start;
    unsigned char acc = 0;
    while (now < until || bytes == 0) {
        auto d = sha256(block);
        acc ^= d[0];
        block[acc % block.size()] ^= static_cast<char>(d[1]);
        bytes += block.size();
        now = Clock::now();
    }
    double sec = std::chrono::duration<double>(now - start).count();
    return sec > 0 ? static_cast<double>(bytes) / 1e6 / sec : 0;
}

}  // namespace

SystemInfo system_info() {
    SystemInfo s;
    s.cpus = std::max(1u, std::thread::hardware_concurrency());
#ifdef _WIN32
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    if (GlobalMemoryStatusEx(&ms)) {
        s.ram_total_mb = ms.ullTotalPhys / (1024 * 1024);
        s.ram_available_mb = ms.ullAvailPhys / (1024 * 1024);
    }
    char name[256];
    DWORD size = sizeof name;
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString",
                     RRF_RT_REG_SZ, nullptr, name, &size) == ERROR_SUCCESS)
        s.cpu_model = trim(name);
    size = sizeof name;
    if (GetComputerNameA(name, &size)) s.hostname = name;
    s.os = "Windows";
#else
    s.ram_total_mb = proc_kb("MemTotal") / 1024;
    uint64_t avail = proc_kb("MemAvailable");
    if (avail == 0) avail = proc_kb("MemFree") + proc_kb("Cached");
    s.ram_available_mb = avail / 1024;
#if defined(__APPLE__)
    uint64_t mem = 0;
    size_t len = sizeof mem;
    if (s.ram_total_mb == 0 && sysctlbyname("hw.memsize", &mem, &len, nullptr, 0) == 0) {
        s.ram_total_mb = mem / (1024 * 1024);
        s.ram_available_mb = s.ram_total_mb / 2;  // no cheap "available" figure
    }
    char brand[256];
    len = sizeof brand;
    if (sysctlbyname("machdep.cpu.brand_string", brand, &len, nullptr, 0) == 0) s.cpu_model = trim(brand);
#endif
    if (s.ram_total_mb == 0) {
        long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
        if (pages > 0 && page > 0) s.ram_total_mb = static_cast<uint64_t>(pages) * page / (1024 * 1024);
        if (s.ram_available_mb == 0) s.ram_available_mb = s.ram_total_mb / 2;
    }
    if (s.cpu_model.empty()) s.cpu_model = proc_value("/proc/cpuinfo", "model name");
    if (s.cpu_model.empty()) s.cpu_model = proc_value("/proc/cpuinfo", "Model");
    struct utsname u {};
    if (uname(&u) == 0) {
        s.os = std::string(u.sysname) + " " + u.release + " " + u.machine;
        s.hostname = u.nodename;
    }
#endif
    return s;
}

json Benchmark::to_json() const {
    auto r1 = [](double v) { return static_cast<double>(static_cast<int64_t>(v * 10 + 0.5)) / 10; };
    return {{"cpus", sys.cpus},
            {"cpuModel", sys.cpu_model},
            {"os", sys.os},
            {"hostname", sys.hostname},
            {"ramTotalMB", sys.ram_total_mb},
            {"ramAvailableMB", sys.ram_available_mb},
            {"cpuSingleMBps", r1(cpu_single)},
            {"cpuMultiMBps", r1(cpu_multi)},
            {"memGBps", r1(mem_gbps)},
            {"durationMs", static_cast<int64_t>(duration_ms)}};
}

Benchmark Benchmark::from_json(const json& j) {
    Benchmark b;
    if (!j.is_object()) return b;
    auto num = [&](const char* k) -> double { return j.contains(k) && j[k].is_number() ? j[k].get<double>() : 0.0; };
    auto str = [&](const char* k) -> std::string {
        return j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : std::string();
    };
    b.sys.cpus = static_cast<unsigned>(std::max(1.0, num("cpus")));
    b.sys.cpu_model = str("cpuModel");
    b.sys.os = str("os");
    b.sys.hostname = str("hostname");
    b.sys.ram_total_mb = static_cast<uint64_t>(std::max(0.0, num("ramTotalMB")));
    b.sys.ram_available_mb = static_cast<uint64_t>(std::max(0.0, num("ramAvailableMB")));
    b.cpu_single = std::max(0.0, num("cpuSingleMBps"));
    b.cpu_multi = std::max(0.0, num("cpuMultiMBps"));
    b.mem_gbps = std::max(0.0, num("memGBps"));
    b.duration_ms = num("durationMs");
    return b;
}

Benchmark run_benchmark(int duration_ms) {
    duration_ms = std::max(100, duration_ms);
    Benchmark b;
    b.sys = system_info();
    auto t0 = Clock::now();
    auto part = [&](double share) { return std::chrono::milliseconds(static_cast<int64_t>(duration_ms * share)); };

    // One thread.
    b.cpu_single = hash_rate(Clock::now() + part(0.3));

    // One thread per logical processor, started together.
    {
        unsigned n = b.sys.cpus;
        std::vector<double> rates(n, 0);
        std::vector<std::thread> threads;
        std::atomic<bool> go{false};
        auto until = Clock::now() + part(0.4);
        for (unsigned i = 0; i < n; ++i)
            threads.emplace_back([&, i] { rates[i] = hash_rate(until, &go); });
        go = true;
        for (auto& t : threads) t.join();
        for (double r : rates) b.cpu_multi += r;
    }

    // Memory: copy a buffer larger than the caches back and forth.
    {
        size_t mb = 64;
        if (b.sys.ram_available_mb > 0 && b.sys.ram_available_mb < 1024) mb = 16;
        size_t n = mb * 1024 * 1024;
        try {
            std::vector<char> a(n, 1), c(n, 2);
            uint64_t bytes = 0;
            auto start = Clock::now();
            auto until = start + part(0.3);
            auto now = start;
            while (now < until || bytes == 0) {
                std::memcpy(c.data(), a.data(), n);
                std::memcpy(a.data(), c.data(), n);
                bytes += 4 * static_cast<uint64_t>(n);  // read + write, twice
                now = Clock::now();
            }
            double sec = std::chrono::duration<double>(now - start).count();
            if (sec > 0) b.mem_gbps = static_cast<double>(bytes) / 1e9 / sec + (a[n / 2] == 3 ? 1e-9 : 0);
        } catch (const std::bad_alloc&) {
            b.mem_gbps = 0;
        }
    }
    b.duration_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    return b;
}

double relative_score(const Benchmark& b, const Benchmark& ref) {
    double score = 0, weight = 0;
    auto add = [&](double w, double v, double r) {
        if (v > 0 && r > 0) {
            score += w * v / r;
            weight += w;
        }
    };
    add(0.60, b.cpu_multi, ref.cpu_multi);
    add(0.25, b.cpu_single, ref.cpu_single);
    add(0.15, b.mem_gbps, ref.mem_gbps);
    return weight > 0 ? 100.0 * score / weight : 0.0;
}

int auto_instances(const SystemInfo& sys, int ram_mb) {
    int64_t n = sys.cpus;
    if (sys.ram_available_mb > 0 && ram_mb > 0) {
        int64_t fit = static_cast<int64_t>(sys.ram_available_mb * 8 / 10) / ram_mb;
        n = std::min(n, fit);
    }
    return static_cast<int>(std::max<int64_t>(1, std::min<int64_t>(n, 64)));
}

}  // namespace mcpp
