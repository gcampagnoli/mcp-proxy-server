// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#include "server/registry.hpp"

#include "common/crypto.hpp"
#include "common/log.hpp"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdio>
#include <fstream>
#include <random>
#include <sstream>
#include <stdexcept>
#include <tuple>

namespace mcpp {

// ---------------------------------------------------------------- config ---

namespace {

namespace fs = std::filesystem;

bool valid_server_name(const std::string& name) {
    if (name.empty() || name.size() > 48) return false;
    return std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

json read_json_file(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open " + path.string());
    return json::parse(f, nullptr, true, /*ignore_comments=*/true);
}

// {"mcpServers": {...}} (or "servers") -> name/spec pairs, validated.
std::map<std::string, json> parse_servers(const json& j, const std::string& where) {
    std::map<std::string, json> out;
    const char* key = j.contains("mcpServers") ? "mcpServers" : "servers";
    if (!j.contains(key)) return out;
    if (!j[key].is_object()) throw std::invalid_argument(where + ": '" + key + "' must be an object");
    for (auto& [name, spec] : j[key].items()) {
        if (!valid_server_name(name)) {
            throw std::invalid_argument(where + ": invalid server name '" + name +
                                        "': use 1-48 characters among A-Z a-z 0-9 _ -");
        }
        if (!spec.is_object()) throw std::invalid_argument(where + ": server '" + name + "' must be an object");
        if (!spec.contains("command") && !spec.contains("url"))
            throw std::invalid_argument(where + ": server '" + name + "' needs 'command' or 'url'");
        try {
            parse_pool(spec);
        } catch (const std::invalid_argument& e) {
            throw std::invalid_argument(where + ": server '" + name + "': " + e.what());
        }
        if (spec.contains("request_timeout_ms")) {
            const json& t = spec["request_timeout_ms"];
            if (!t.is_number_integer() || t.get<int64_t>() < 1000 || t.get<int64_t>() > 86400000)
                throw std::invalid_argument(where + ": server '" + name +
                                            "': request_timeout_ms must be an integer within 1000..86400000");
        }
        out[name] = spec;
    }
    return out;
}

// Service files of a directory, sorted, hidden and backup files skipped.
std::vector<fs::path> service_files(const std::string& dir) {
    std::vector<fs::path> files;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::string name = it->path().filename().string();
        if (name.empty() || name[0] == '.' || it->path().extension() != ".json") continue;
        files.push_back(it->path());
    }
    std::sort(files.begin(), files.end());
    return files;
}

}  // namespace

ServerConfig parse_config(const json& j) {
    if (!j.is_object()) throw std::invalid_argument("the configuration must be a JSON object");
    ServerConfig c;
    if (j.contains("listen")) {
        const json& l = j["listen"];
        c.host = l.value("host", c.host);
        c.port = l.value("port", c.port);
    }
    c.auth_token = j.value("auth_token", std::string());
    if (j.contains("tls")) {  // older spelling
        c.public_key_file = j["tls"].value("cert", std::string());
        c.secret_key_file = j["tls"].value("key", std::string());
    }
    c.public_key_file = j.value("public_key_file", c.public_key_file);
    c.secret_key_file = j.value("secret_key_file", c.secret_key_file);
    c.client_keys = j.value("client_keys", c.client_keys);
    c.max_workers = j.value("max_workers", c.max_workers);
    if (c.max_workers < 4 || c.max_workers > 4096) throw std::invalid_argument("max_workers must be within 4..4096");
    c.services_dir = j.value("services_dir", std::string());
    c.upload_dir = j.value("upload_dir", std::string());
    c.max_upload_mb = j.value("max_upload_mb", c.max_upload_mb);
    if (c.max_upload_mb < 1 || c.max_upload_mb > 16384) throw std::invalid_argument("max_upload_mb must be within 1..16384");
    c.max_download_mb = j.value("max_download_mb", c.max_download_mb);
    if (c.max_download_mb < 1 || c.max_download_mb > 16384)
        throw std::invalid_argument("max_download_mb must be within 1..16384");
    c.lock_wait_ms = j.value("lock_wait_ms", c.lock_wait_ms);
    if (c.lock_wait_ms < 0 || c.lock_wait_ms > 600000) throw std::invalid_argument("lock_wait_ms must be within 0..600000");
    c.lock_stale_sec = j.value("lock_stale_sec", c.lock_stale_sec);
    if (c.lock_stale_sec < 1 || c.lock_stale_sec > 86400 * 7)
        throw std::invalid_argument("lock_stale_sec must be within 1..604800");
    if (j.contains("revoked_clients")) c.revoked_clients = j["revoked_clients"].get<std::vector<std::string>>();
    if (j.contains("workers")) {
        const json& w = j["workers"];
        if (!w.is_object()) throw std::invalid_argument("'workers' must be an object");
        if (w.contains("allowed_clients"))
            c.worker_clients = w["allowed_clients"].get<std::vector<std::string>>();
    }
    c.benchmark_ms = j.value("benchmark_ms", c.benchmark_ms);
    if (c.benchmark_ms < 0 || c.benchmark_ms > 60000) throw std::invalid_argument("benchmark_ms must be within 0..60000");
    c.refresh_interval_sec = j.value("refresh_interval_sec", c.refresh_interval_sec);
    c.request_timeout_ms = j.value("request_timeout_ms", c.request_timeout_ms);
    c.connect_timeout_ms = j.value("connect_timeout_ms", c.connect_timeout_ms);
    c.servers = parse_servers(j, "main configuration");
    return c;
}

ServerConfig load_config_file(const std::string& path) {
    ServerConfig c = parse_config(read_json_file(path));
    fs::path dir = fs::absolute(fs::path(path)).parent_path();
    auto resolve = [&](std::string& p) {
        if (!p.empty() && fs::path(p).is_relative()) p = (dir / p).lexically_normal().string();
    };
    resolve(c.public_key_file);
    resolve(c.secret_key_file);
    resolve(c.services_dir);
    resolve(c.upload_dir);
    if (c.services_dir.empty()) return c;

    std::error_code ec;
    if (!fs::is_directory(c.services_dir, ec)) {
        log::warn("services directory ", c.services_dir, " does not exist");
        return c;
    }
    for (const auto& file : service_files(c.services_dir)) {
        std::string service = file.stem().string();
        try {
            if (!fs::exists(file, ec)) throw std::runtime_error("broken link");
            auto servers = parse_servers(read_json_file(file), "service '" + service + "'");
            if (servers.empty()) throw std::invalid_argument("no 'mcpServers' entries");
            for (auto& [name, spec] : servers) {
                if (c.servers.count(name)) {
                    log::error("service '", service, "': server '", name, "' is already defined, ignored");
                    continue;
                }
                c.servers[name] = spec;
            }
        } catch (const std::exception& e) {
            log::error("service file ", file.string(), " ignored: ", e.what());
        }
    }
    return c;
}

std::string config_signature(const std::string& path, const std::string& services_dir) {
    std::ostringstream os;
    std::error_code ec;
    os << fs::last_write_time(path, ec).time_since_epoch().count();
    if (!services_dir.empty()) {
        for (const auto& file : service_files(services_dir)) {
            os << '|' << file.filename().string();
            auto t = fs::last_write_time(file, ec);  // follows the link
            if (!ec) os << ':' << t.time_since_epoch().count() << ':' << fs::file_size(file, ec);
            if (fs::is_symlink(fs::symlink_status(file, ec))) os << ">" << fs::read_symlink(file, ec).string();
        }
    }
    return os.str();
}

// ----------------------------------------------------------- worker pool ---

WorkerPool::WorkerPool(size_t threads) {
    for (size_t i = 0; i < threads; ++i) {
        threads_.emplace_back([this] {
            for (;;) {
                std::function<void()> task;
                {
                    std::unique_lock<std::mutex> lk(mu_);
                    cv_.wait(lk, [&] { return stop_ || !queue_.empty(); });
                    if (stop_) return;
                    task = std::move(queue_.front());
                    queue_.pop_front();
                }
                try {
                    task();
                } catch (const std::exception& e) {
                    log::error("worker task failed: ", e.what());
                }
            }
        });
    }
}

WorkerPool::~WorkerPool() { stop(); }

void WorkerPool::post(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stop_) return;
        queue_.push_back(std::move(task));
    }
    cv_.notify_one();
}

void WorkerPool::stop() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stop_ && threads_.empty()) return;
        stop_ = true;
    }
    cv_.notify_all();
    for (auto& t : threads_) {
        if (t.joinable()) t.join();
    }
    threads_.clear();
    std::deque<std::function<void()>> dropped;
    {
        std::lock_guard<std::mutex> lk(mu_);
        dropped.swap(queue_);
    }
}

// -------------------------------------------------------------- registry ---

namespace {

constexpr int kPollSeconds = 20;          // longest worker poll
// A worker always has a poll open, or is about to open the next one: this
// long without one, it is gone.
constexpr int kWorkerTimeoutSeconds = 15;
constexpr int kWorkerStaleSeconds = 5;  // no new calls for it meanwhile

std::string random_id() {
    std::random_device rd;
    std::ostringstream os;
    for (int i = 0; i < 4; ++i) {
        char buf[9];
        std::snprintf(buf, sizeof buf, "%08x", rd());
        os << buf;
    }
    return os.str().substr(0, 24);
}

bool valid_worker_id(const std::string& id) {
    return id.size() >= 8 && id.size() <= 64 &&
           std::all_of(id.begin(), id.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

std::string label(const std::string& name, size_t idx, size_t count) {
    return count > 1 ? name + "#" + std::to_string(idx + 1) : name;
}

// Speed of one more call on a machine: its single-thread benchmark, slowed
// down when it already runs more calls than it has processors.
double slot_speed(double single, unsigned cpus, int busy, double unknown) {
    double s = single > 0 ? single : unknown;
    return s * std::min(1.0, static_cast<double>(std::max(1u, cpus)) / (busy + 1.0));
}

}  // namespace

Registry::Registry(std::string config_path, ServerConfig config)
    : config_path_(std::move(config_path)), config_(std::move(config)) {}

Registry::~Registry() { shutdown(); }

void Registry::start() {
    ServerConfig initial;
    {
        std::lock_guard<std::mutex> lk(mu_);
        initial = config_;
    }
    // Measured before any service starts, so that they do not disturb it.
    Benchmark b;
    if (initial.benchmark_ms > 0) {
        b = run_benchmark(initial.benchmark_ms);
        log::info("benchmark of this machine: ", b.sys.cpus, " CPUs (", b.sys.cpu_model.empty() ? "?" : b.sys.cpu_model,
                  "), ", b.sys.ram_available_mb, "/", b.sys.ram_total_mb, " MB RAM free, CPU ",
                  static_cast<int>(b.cpu_single), " MB/s single, ", static_cast<int>(b.cpu_multi), " MB/s all cores, memory ",
                  static_cast<int>(b.mem_gbps), " GB/s");
    } else {
        b.sys = system_info();
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        local_bench_ = b;
        local_bench_done_ = initial.benchmark_ms > 0;
    }
    config_sig_ = config_signature(config_path_, initial.services_dir);
    apply_config(initial, std::nullopt);
    supervisor_ = std::thread([this] { supervisor_loop(); });
}

void Registry::begin_shutdown() {
    std::vector<std::shared_ptr<Upstream>> ups;
    size_t workers = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stopping_) return;
        stopping_ = true;
        workers = workers_.size();
        for (auto& [_, e] : servers_)
            for (auto& i : e.locals)
                if (i.up) ups.push_back(i.up);
        // Nothing new goes to a worker: what is still queued fails (and is not retried: stopping_).
        for (auto& [_, w] : workers_) {
            for (auto& job : w.queue) {
                JobOutcome o;
                o.not_started = true;
                o.value = RpcError(rpc::ServerUnavailable, "the proxy server is shutting down").to_json();
                job->promise.set_value(std::move(o));
            }
            w.queue.clear();
        }
        changed_cv_.notify_all();
        slot_cv_.notify_all();
        jobs_cv_.notify_all();  // the long polls answer at once, telling the workers to close
    }
    sup_cv_.notify_all();
    log::info("closing: telling ", workers, " worker(s) to close their services, closing ", ups.size(),
              " local server process(es)");
    std::lock_guard<std::mutex> lk(stop_mu_);
    for (auto& up : ups) stoppers_.emplace_back([up] { up->stop(); });
}

bool Registry::drain(Millis max) {
    std::unique_lock<std::mutex> lk(mu_);
    return idle_cv_.wait_for(lk, max, [&] { return calls_in_progress_ == 0; });
}

void Registry::abandon_workers(const std::string& why) {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<std::string> ids;
    for (auto& [id, _] : workers_) ids.push_back(id);
    for (auto& id : ids) drop_worker_locked(id, why);
}

void Registry::join_stoppers() {
    std::vector<std::thread> stoppers;
    {
        std::lock_guard<std::mutex> lk(stop_mu_);
        stoppers.swap(stoppers_);
    }
    for (auto& t : stoppers)
        if (t.joinable()) t.join();
}

bool Registry::stopping() const {
    std::lock_guard<std::mutex> lk(mu_);
    return stopping_;
}

void Registry::shutdown() {
    begin_shutdown();
    std::vector<std::shared_ptr<Upstream>> ups;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (shut_down_) return;
        shut_down_ = true;
        for (auto& [_, e] : servers_) {
            for (auto& i : e.locals)
                if (i.up) ups.push_back(std::move(i.up));
        }
    }
    abandon_workers("the proxy server is shutting down");
    if (supervisor_.joinable()) supervisor_.join();
    join_stoppers();
    for (auto& up : ups) up->stop();
    pool_.stop();
}

void Registry::bump_locked() {
    ++version_;
    changed_cv_.notify_all();
}

bool Registry::is_revoked(const std::string& client) const {
    std::lock_guard<std::mutex> lk(mu_);
    return std::find(config_.revoked_clients.begin(), config_.revoked_clients.end(), client) !=
           config_.revoked_clients.end();
}

uint64_t Registry::version() const {
    std::lock_guard<std::mutex> lk(mu_);
    return version_;
}

uint64_t Registry::wait_for_change(uint64_t since, Millis timeout) {
    std::unique_lock<std::mutex> lk(mu_);
    ++event_waiters_;
    changed_cv_.wait_for(lk, timeout, [&] { return version_ != since || stopping_; });
    --event_waiters_;
    return version_;
}

std::string Registry::status_locked(const std::string& name, const Entry& e, std::string* error) const {
    if (e.disabled) return "disabled";
    bool connecting = false;
    std::string first_error;
    for (const auto& i : e.locals) {
        if (i.status == "ready" && i.up) return "ready";
        if (i.status == "connecting") connecting = true;
        if (i.status == "error" && first_error.empty()) first_error = i.error;
    }
    if (e.pool.workers) {
        for (const auto& [_, w] : workers_) {
            auto it = w.services.find(name);
            if (it != w.services.end() && it->second.status == "ready" && it->second.capacity > 0) return "ready";
        }
    }
    if (connecting) return "connecting";
    if (error) {
        *error = !first_error.empty() ? first_error
                 : e.locals.empty()   ? "no worker node runs it (pool.instances is 0)"
                                      : "not running";
    }
    return "error";
}

const Registry::Lists* Registry::lists_locked(const std::string& name, const Entry& e, json* info,
                                              std::string* instructions, std::string* transport) const {
    bool local_ready = std::any_of(e.locals.begin(), e.locals.end(),
                                   [](const Instance& i) { return i.status == "ready" && i.up; });
    if (local_ready && e.has_lists) {
        if (info) *info = e.server_info;
        if (instructions) *instructions = e.instructions;
        if (transport) *transport = e.transport;
        return &e.lists;
    }
    if (!e.pool.workers) return nullptr;
    for (const auto& [_, w] : workers_) {
        auto it = w.services.find(name);
        if (it == w.services.end() || it->second.status != "ready" || !it->second.has_lists) continue;
        if (info) *info = it->second.server_info;
        if (instructions) *instructions = it->second.instructions;
        if (transport) *transport = "worker:" + it->second.transport;
        return &it->second.lists;
    }
    return nullptr;
}

json Registry::catalog() const {
    std::lock_guard<std::mutex> lk(mu_);
    json servers = json::array();
    for (const auto& [name, e] : servers_) {
        std::string error;
        std::string status = status_locked(name, e, &error);
        json info = json::object();
        std::string instructions, transport = e.transport;
        const Lists* l = lists_locked(name, e, &info, &instructions, &transport);
        static const Lists empty;
        if (!l) l = &empty;

        int ready = 0, busy = 0, slots = 0;
        bool unlimited = false;
        for (const auto& i : e.locals) {
            busy += i.inflight;
            if (i.status != "ready") continue;
            ++ready;
            if (e.pool.concurrency == 0) unlimited = true;
            else slots += e.pool.concurrency;
        }
        json wlist = json::array();
        if (e.pool.workers) {
            for (const auto& [id, w] : workers_) {
                auto it = w.services.find(name);
                if (it == w.services.end()) continue;
                wlist.push_back({{"worker", w.name}, {"id", id}, {"status", it->second.status},
                                 {"capacity", it->second.capacity}, {"busy", it->second.inflight}});
                if (it->second.status == "ready") slots += it->second.capacity;
                busy += it->second.inflight;
            }
        }
        json pool{{"instances", e.locals.size()}, {"ready", ready}, {"busy", busy}, {"queued", e.waiting},
                  {"workersAllowed", e.pool.workers}, {"workers", wlist}};
        pool["slots"] = unlimited ? json("unlimited") : json(slots);
        servers.push_back({{"name", name},
                           {"status", status},
                           {"error", status == "error" ? error : std::string()},
                           {"transport", transport},
                           {"serverInfo", info},
                           {"instructions", instructions},
                           {"tools", l->tools},
                           {"resources", l->resources},
                           {"resourceTemplates", l->templates},
                           {"prompts", l->prompts},
                           {"requestTimeoutMs",
                            e.request_timeout_ms > 0 ? e.request_timeout_ms : int64_t{config_.request_timeout_ms}},
                           {"pool", pool}});
    }
    return json{{"version", version_}, {"servers", servers}};
}

json Registry::nodes() const {
    std::lock_guard<std::mutex> lk(mu_);
    auto now = Clock::now();
    json local_services = json::object();
    for (const auto& [name, e] : servers_) {
        int ready = 0, inflight = 0;
        uint64_t calls = 0;
        for (const auto& i : e.locals) {
            if (i.status == "ready") ++ready;
            inflight += i.inflight;
            calls += i.calls;
        }
        local_services[name] = {{"instances", e.locals.size()}, {"ready", ready}, {"concurrency", e.pool.concurrency},
                                {"busy", inflight}, {"calls", calls}, {"queued", e.waiting}};
    }
    SystemInfo now_sys = system_info();
    json local_bench = local_bench_.to_json();
    local_bench["ramAvailableMB"] = now_sys.ram_available_mb;
    json local{{"name", local_bench_.sys.hostname.empty() ? "server" : local_bench_.sys.hostname},
               {"role", "server"},
               {"benchmark", local_bench},
               {"benchmarked", local_bench_done_},
               {"score", local_bench_done_ ? json(100) : json(nullptr)},
               {"busy", local_busy_},
               {"services", local_services}};
    json workers = json::array();
    for (const auto& [id, w] : workers_) {
        json services = json::object();
        for (const auto& [name, s] : w.services) {
            services[name] = {{"status", s.status}, {"error", s.error}, {"instances", s.instances},
                              {"capacity", s.capacity}, {"busy", s.inflight}};
        }
        json bench = w.bench.to_json();
        bench["ramAvailableMB"] = w.ram_available_mb;
        double score = local_bench_done_ ? relative_score(w.bench, local_bench_) : 0;
        workers.push_back(
            {{"id", id},
             {"name", w.name},
             {"client", w.client},
             {"address", w.address},
             {"version", w.version},
             {"benchmark", bench},
             {"score", score > 0 ? json(static_cast<int64_t>(score + 0.5)) : json(nullptr)},
             {"busy", w.busy},
             {"queued", w.queue.size()},
             {"completed", w.completed},
             {"failed", w.failed},
             {"connectedSec", std::chrono::duration_cast<std::chrono::seconds>(now - w.registered).count()},
             {"lastSeenSec", std::chrono::duration_cast<std::chrono::seconds>(now - w.last_seen).count()},
             {"services", services}});
    }
    json for_workers = json::array();
    for (auto& [name, _] : worker_specs_.items()) for_workers.push_back(name);
    return {{"server", local}, {"workers", workers}, {"servicesForWorkers", for_workers},
            {"workersAllowed", !config_.worker_clients.empty()}};
}

// -------------------------------------------------------------- dispatch ---

Registry::Slot Registry::acquire(const std::string& server, Clock::time_point deadline) {
    std::unique_lock<std::mutex> lk(mu_);
    bool queued = false;
    auto unqueue = [&] {
        if (!queued) return;
        auto it = servers_.find(server);
        if (it != servers_.end()) --it->second.waiting;
        queued = false;
    };
    for (;;) {
        if (stopping_) {
            unqueue();
            throw RpcError(rpc::ServerUnavailable, "the proxy server is shutting down");
        }
        auto it = servers_.find(server);
        if (it == servers_.end()) throw RpcError(rpc::InvalidParams, "unknown server '" + server + "'");
        Entry& e = it->second;
        std::string error;
        std::string status = status_locked(server, e, &error);
        if (status != "ready") {
            unqueue();
            throw RpcError(rpc::ServerUnavailable,
                           "server '" + server + "' is " + status + (error.empty() ? "" : ": " + error));
        }

        // Machines whose benchmark is unknown count as the fastest known one.
        double unknown = std::max(1.0, local_bench_.cpu_single);
        for (const auto& [_, w] : workers_) unknown = std::max(unknown, w.bench.cpu_single);

        double best = -1;
        Slot pick;
        const double local_speed = slot_speed(local_bench_.cpu_single, local_bench_.sys.cpus, local_busy_, unknown);
        for (size_t i = 0; i < e.locals.size(); ++i) {
            const Instance& in = e.locals[i];
            if (in.status != "ready" || !in.up) continue;
            if (e.pool.concurrency > 0 && in.inflight >= e.pool.concurrency) continue;
            double score = local_speed / (1.0 + 0.001 * in.inflight);
            if (score > best) {
                best = score;
                pick = Slot{true, i, in.gen, in.up, {}};
            }
        }
        if (e.pool.workers) {
            auto now = Clock::now();
            for (const auto& [id, w] : workers_) {
                auto ws = w.services.find(server);
                if (ws == w.services.end() || ws->second.status != "ready" || ws->second.inflight >= ws->second.capacity)
                    continue;
                if (w.polling == 0 && now - w.last_seen > std::chrono::seconds(kWorkerStaleSeconds)) continue;
                double score = slot_speed(w.bench.cpu_single, w.bench.sys.cpus, w.busy, unknown) /
                               (1.0 + 0.001 * ws->second.inflight);
                if (score > best) {
                    best = score;
                    pick = Slot{false, 0, 0, nullptr, id};
                }
            }
        }
        if (best >= 0) {
            if (pick.local) {
                ++e.locals[pick.index].inflight;
                ++local_busy_;
            } else {
                Worker& w = workers_[pick.worker];
                ++w.busy;
                ++w.services[server].inflight;
            }
            unqueue();
            return pick;
        }
        if (!queued) {
            ++e.waiting;
            queued = true;
        }
        if (slot_cv_.wait_until(lk, deadline) == std::cv_status::timeout) {
            unqueue();
            throw RpcError(rpc::Timeout, "every process of '" + server + "' stayed busy until the timeout");
        }
    }
}

void Registry::release(const std::string& server, const Slot& slot) {
    std::lock_guard<std::mutex> lk(mu_);
    if (slot.local) {
        --local_busy_;
        auto it = servers_.find(server);
        if (it != servers_.end() && slot.index < it->second.locals.size()) {
            Instance& in = it->second.locals[slot.index];
            if (in.gen == slot.gen) {
                --in.inflight;
                ++in.calls;
            }
        }
    } else {
        auto it = workers_.find(slot.worker);
        if (it != workers_.end()) {
            if (it->second.busy > 0) --it->second.busy;
            auto ws = it->second.services.find(server);
            if (ws != it->second.services.end() && ws->second.inflight > 0) --ws->second.inflight;
        }
    }
    slot_cv_.notify_all();
}

Registry::JobOutcome Registry::run_on_worker(const std::string& server, const Slot& slot, const std::string& method,
                                             const json& params, Millis timeout) {
    auto job = std::make_shared<Job>();
    std::future<JobOutcome> done = job->promise.get_future();
    std::string worker_name;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = workers_.find(slot.worker);
        if (it == workers_.end()) {
            JobOutcome o;
            o.not_started = true;
            o.value = RpcError(rpc::ServerUnavailable, "worker left").to_json();
            return o;
        }
        job->id = next_job_++;
        job->server = server;
        job->method = method;
        job->params = params;
        job->timeout_ms = timeout.count();
        it->second.queue.push_back(job);
        worker_name = it->second.name;
        jobs_cv_.notify_all();
    }
    // The worker enforces the timeout itself; the margin covers the network.
    if (done.wait_for(timeout + std::chrono::seconds(10)) == std::future_status::ready) return done.get();

    std::lock_guard<std::mutex> lk(mu_);
    auto it = workers_.find(slot.worker);
    if (it != workers_.end()) {
        auto& q = it->second.queue;
        q.erase(std::remove(q.begin(), q.end(), job), q.end());
        it->second.running.erase(job->id);
        ++it->second.failed;
    }
    if (done.wait_for(Millis(0)) == std::future_status::ready) return done.get();
    JobOutcome o;
    o.value = RpcError(rpc::Timeout, "worker '" + worker_name + "' did not answer in time").to_json();
    return o;
}

json Registry::call(const std::string& server, const std::string& method, const json& params,
                    std::optional<Millis> timeout) {
    Millis t{0};
    {
        // A call waiting for a slot holds an HTTP thread: keep enough of them
        // for the long polls of clients and workers and for the results the
        // workers post, or the calls would wait for results that cannot
        // arrive.
        std::lock_guard<std::mutex> lk(mu_);
        int limit = config_.max_workers - event_waiters_ - 2 * static_cast<int>(workers_.size()) - 2;
        if (calls_in_progress_ >= std::max(1, limit))
            throw RpcError(rpc::ServerUnavailable, "the proxy server has no request thread left for this call (" +
                                                       std::to_string(calls_in_progress_) +
                                                       " running): raise max_workers in its configuration");
        ++calls_in_progress_;
        // The caller's timeout, else the service's request_timeout_ms, else the global one.
        if (timeout) {
            t = *timeout;
        } else {
            auto it = servers_.find(server);
            t = Millis(it != servers_.end() && it->second.request_timeout_ms > 0 ? it->second.request_timeout_ms
                                                                                 : config_.request_timeout_ms);
        }
    }
    struct Count {
        Registry* r;
        ~Count() {
            std::lock_guard<std::mutex> lk(r->mu_);
            --r->calls_in_progress_;
            r->idle_cv_.notify_all();
        }
    } count{this};
    auto deadline = Clock::now() + t;
    for (int attempt = 0;; ++attempt) {
        Slot slot = acquire(server, deadline);
        struct Release {
            Registry* r;
            const std::string& server;
            const Slot& slot;
            ~Release() { r->release(server, slot); }
        } guard{this, server, slot};
        Millis left = std::max(Millis(1), std::chrono::duration_cast<Millis>(deadline - Clock::now()));
        if (slot.local) return slot.up->request(method, params, left);
        JobOutcome o = run_on_worker(server, slot, method, params, left);
        if (o.ok) return o.value;
        if (o.not_started && attempt < 3) continue;
        throw RpcError::from_json(o.value);
    }
}

// --------------------------------------------------------- worker nodes ---

void Registry::rebuild_worker_specs_locked() {
    json specs = json::object();
    for (const auto& [name, e] : servers_) {
        if (e.disabled || !e.pool.workers) continue;
        specs[name] = e.spec;
    }
    std::string text = specs.dump();
    auto d = sha256(text);
    std::string sig = to_hex(std::string(reinterpret_cast<const char*>(d.data()), 8));
    if (sig != worker_specs_sig_) {
        worker_specs_ = std::move(specs);
        worker_specs_sig_ = sig;
        jobs_cv_.notify_all();  // polls return at once with the new signature
    }
}

Registry::Worker& Registry::worker_of_locked(const std::string& client, const json& body) {
    std::string id = body.is_object() && body.contains("id") && body["id"].is_string() ? body["id"].get<std::string>()
                                                                                      : std::string();
    auto it = workers_.find(id);
    if (it == workers_.end()) throw WorkerApiError(404, "unknown worker: register again");
    if (it->second.client != client) throw WorkerApiError(403, "this worker belongs to another client");
    return it->second;
}

void Registry::drop_worker_locked(const std::string& id, const std::string& why) {
    auto it = workers_.find(id);
    if (it == workers_.end()) return;
    Worker& w = it->second;
    for (auto& job : w.queue) {
        JobOutcome o;
        o.not_started = true;
        o.value = RpcError(rpc::ServerUnavailable, "worker '" + w.name + "' left").to_json();
        job->promise.set_value(std::move(o));
    }
    for (auto& [_, job] : w.running) {
        JobOutcome o;
        o.value = RpcError(rpc::ServerUnavailable, "worker '" + w.name + "' left during the call: " + why).to_json();
        job->promise.set_value(std::move(o));
    }
    log::info("worker '", w.name, "' (", w.client, ", ", w.address, ") left: ", why);
    workers_.erase(it);
    bump_locked();
    slot_cv_.notify_all();
    jobs_cv_.notify_all();
}

json Registry::worker_register(const std::string& client, const std::string& address, const json& body) {
    std::lock_guard<std::mutex> lk(mu_);
    if (stopping_) throw WorkerApiError(503, "the proxy server is shutting down");
    const auto& allowed = config_.worker_clients;
    if (std::find(allowed.begin(), allowed.end(), "*") == allowed.end() &&
        std::find(allowed.begin(), allowed.end(), client) == allowed.end())
        throw WorkerApiError(403, "client '" + client +
                                      "' may not join as a worker node: add it to workers.allowed_clients in the "
                                      "server configuration");
    if (!body.is_object()) throw WorkerApiError(400, "expected a JSON object");
    std::string name = body.contains("name") && body["name"].is_string() ? body["name"].get<std::string>() : client;
    if (name.empty() || name.size() > 64 || !std::all_of(name.begin(), name.end(), [](char c) {
            return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' || c == '@';
        }))
        throw WorkerApiError(400, "invalid worker name: use 1-64 characters among A-Z a-z 0-9 - _ . @");

    std::string id = body.contains("id") && body["id"].is_string() ? body["id"].get<std::string>() : std::string();
    auto existing = workers_.find(id);
    bool renewed = !id.empty() && existing != workers_.end() && existing->second.client == client;
    if (!renewed && (!valid_worker_id(id) || existing != workers_.end())) id = random_id();

    Worker& w = workers_[id];
    auto now = Clock::now();
    if (!renewed) {
        w.id = id;
        w.registered = now;
    }
    w.name = name;
    w.client = client;
    w.address = address;
    w.version = body.value("version", std::string());
    w.bench = Benchmark::from_json(body.contains("benchmark") ? body["benchmark"] : json());
    w.ram_available_mb = w.bench.sys.ram_available_mb;
    w.last_seen = now;
    bump_locked();
    double score = local_bench_done_ ? relative_score(w.bench, local_bench_) : 0;
    if (!renewed) {
        log::info("worker '", name, "' (client ", client, ", ", address, ") joined: ", w.bench.sys.cpus, " CPUs, ",
                  w.bench.sys.ram_available_mb, "/", w.bench.sys.ram_total_mb, " MB RAM free, CPU ",
                  static_cast<int>(w.bench.cpu_single), " MB/s single, ", static_cast<int>(w.bench.cpu_multi),
                  " MB/s all cores", score > 0 ? ", score " + std::to_string(static_cast<int>(score + 0.5)) +
                                                     " (this server = 100)"
                                               : std::string());
    }
    return {{"id", id},
            {"files", files_info ? files_info() : json(nullptr)},
            {"services", worker_specs_},
            {"servicesSig", worker_specs_sig_},
            {"pollTimeoutSec", kPollSeconds},
            {"score", score > 0 ? json(static_cast<int64_t>(score + 0.5)) : json(nullptr)},
            {"reference", local_bench_.to_json()}};
}

json Registry::worker_poll(const std::string& client, const json& body, Millis wait) {
    std::unique_lock<std::mutex> lk(mu_);
    if (stopping_) throw WorkerApiError(503, "the proxy server is shutting down");
    Worker& w = worker_of_locked(client, body);
    const std::string id = w.id;
    w.last_seen = Clock::now();
    if (body.contains("ramAvailableMB") && body["ramAvailableMB"].is_number_unsigned())
        w.ram_available_mb = body["ramAvailableMB"].get<uint64_t>();

    if (body.contains("services") && body["services"].is_object()) {
        bool changed = false;
        const json& reported = body["services"];
        for (auto it = w.services.begin(); it != w.services.end();) {
            if (!reported.contains(it->first) && it->second.inflight == 0) {
                it = w.services.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
        for (auto& [name, s] : reported.items()) {
            if (!s.is_object()) continue;
            WorkerService& ws = w.services[name];
            WorkerService before = ws;
            ws.status = s.value("status", std::string("error"));
            ws.error = s.value("error", std::string());
            ws.capacity = std::max(0, std::min(4096, s.value("capacity", 0)));
            ws.instances = s.value("instances", 0);
            ws.transport = s.value("transport", std::string());
            if (s.contains("serverInfo")) ws.server_info = s["serverInfo"];
            if (s.contains("instructions") && s["instructions"].is_string()) ws.instructions = s["instructions"];
            if (s.contains("lists")) {
                Lists l = Lists::from_json(s["lists"]);
                if (!ws.has_lists || l != ws.lists) changed = true;
                ws.lists = std::move(l);
                ws.has_lists = true;
            }
            if (before.status != ws.status || before.capacity != ws.capacity || before.error != ws.error)
                changed = true;
        }
        if (changed) {
            bump_locked();
            slot_cv_.notify_all();
        }
    }

    const std::string their_sig = body.value("servicesSig", std::string());
    ++w.polling;
    jobs_cv_.wait_for(lk, std::min(wait, Millis(kPollSeconds * 1000)), [&] {
        auto it = workers_.find(id);
        return stopping_ || it == workers_.end() || !it->second.queue.empty() || their_sig != worker_specs_sig_;
    });
    auto it = workers_.find(id);
    if (it == workers_.end()) throw WorkerApiError(404, "unknown worker: register again");
    Worker& w2 = it->second;
    --w2.polling;
    w2.last_seen = Clock::now();
    json jobs = json::array();
    const bool closing = stopping_;
    while (!closing && !w2.queue.empty()) {
        auto job = std::move(w2.queue.front());
        w2.queue.pop_front();
        jobs.push_back({{"job", job->id},
                        {"server", job->server},
                        {"method", job->method},
                        {"params", job->params},
                        {"timeoutMs", job->timeout_ms}});
        w2.running[job->id] = std::move(job);
    }
    json answer = {{"jobs", jobs}, {"servicesSig", worker_specs_sig_}};
    if (closing) {  // the worker closes its services in order, then waits for the server to come back
        answer["shutdown"] = true;
        answer["reason"] = "the proxy server is shutting down";
    }
    return answer;
}

void Registry::worker_result(const std::string& client, const json& body) {
    std::lock_guard<std::mutex> lk(mu_);
    Worker& w = worker_of_locked(client, body);
    w.last_seen = Clock::now();
    if (!body.contains("job") || !body["job"].is_number_unsigned()) throw WorkerApiError(400, "missing 'job'");
    auto it = w.running.find(body["job"].get<uint64_t>());
    if (it == w.running.end()) return;  // timed out meanwhile
    auto job = std::move(it->second);
    w.running.erase(it);
    JobOutcome o;
    if (body.contains("error")) {
        o.value = body["error"].is_object() ? body["error"] : RpcError(rpc::InternalError, "worker error").to_json();
        ++w.failed;
    } else {
        o.ok = true;
        o.value = body.contains("result") ? body["result"] : json::object();
        ++w.completed;
    }
    job->promise.set_value(std::move(o));
}

void Registry::worker_unregister(const std::string& client, const json& body) {
    std::lock_guard<std::mutex> lk(mu_);
    Worker& w = worker_of_locked(client, body);
    drop_worker_locked(w.id, "it stopped");
}

// --------------------------------------------------------- configuration ---

void Registry::reload(const std::optional<std::string>& server, bool restart) {
    std::lock_guard<std::mutex> rl(reload_mu_);
    ServerConfig cfg = load_config_file(config_path_);
    config_sig_ = config_signature(config_path_, cfg.services_dir);
    if (server && !cfg.servers.count(*server)) throw std::invalid_argument("unknown server '" + *server + "'");

    std::optional<std::string> force;
    if (restart) force = server.value_or(std::string());
    apply_config(cfg, force);
    if (restart) return;

    // Soft reload: re-fetch the lists of the running instances and retry the
    // failed ones right away.
    std::vector<std::tuple<std::string, size_t, uint64_t>> to_refresh, to_connect;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& [name, e] : servers_) {
            if (server && name != *server) continue;
            bool refreshed = false;
            for (size_t i = 0; i < e.locals.size(); ++i) {
                Instance& in = e.locals[i];
                if (in.status == "ready" && !refreshed) {
                    to_refresh.emplace_back(name, i, in.gen);
                    refreshed = true;
                } else if (in.status == "error") {
                    in.status = "connecting";
                    in.error.clear();
                    in.gen = next_gen_++;
                    in.inflight = 0;
                    to_connect.emplace_back(name, i, in.gen);
                }
            }
        }
        if (!to_connect.empty()) bump_locked();
    }
    for (auto& [name, i, gen] : to_refresh) pool_.post([this, name = name, i = i, gen = gen] { refresh(name, i, gen); });
    for (auto& [name, i, gen] : to_connect) pool_.post([this, name = name, i = i, gen = gen] { connect(name, i, gen); });
}

void Registry::apply_config(const ServerConfig& cfg, const std::optional<std::string>& force) {
    std::vector<std::shared_ptr<Upstream>> to_stop;
    std::vector<std::tuple<std::string, size_t, uint64_t>> to_connect;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stopping_) return;
        bool changed = false;
        for (auto it = servers_.begin(); it != servers_.end();) {
            if (!cfg.servers.count(it->first)) {
                log::info("[", it->first, "] removed from the configuration");
                for (auto& in : it->second.locals)
                    if (in.up) to_stop.push_back(std::move(in.up));
                it = servers_.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
        for (const auto& [name, spec] : cfg.servers) {
            bool is_new = !servers_.count(name);
            Entry& e = servers_[name];
            bool forced = force && (force->empty() || *force == name);
            if (!is_new && e.spec == spec && !forced) continue;

            if (!is_new) log::info("[", name, "] ", forced ? "restarting" : "configuration changed, restarting");
            e.spec = spec;
            try {
                e.pool = parse_pool(spec);
            } catch (const std::exception&) {
                e.pool = PoolSpec{};  // validated when loaded; never here
            }
            e.disabled = spec.value("disabled", false);
            e.request_timeout_ms = spec.value("request_timeout_ms", int64_t{0});
            for (auto& in : e.locals)
                if (in.up) to_stop.push_back(std::move(in.up));
            e.locals.clear();
            e.lists = Lists{};
            e.has_lists = false;
            if (!e.disabled) {
                int n = e.pool.instances >= 0 ? e.pool.instances : auto_instances(local_bench_.sys, e.pool.ram_mb);
                for (int i = 0; i < n; ++i) {
                    Instance in;
                    in.gen = next_gen_++;
                    e.locals.push_back(in);
                    to_connect.emplace_back(name, static_cast<size_t>(i), in.gen);
                }
                if (e.pool.present)
                    log::info("[", name, "] pool: ", n, " local process", n == 1 ? "" : "es", ", ",
                              e.pool.concurrency == 0 ? std::string("unlimited") : std::to_string(e.pool.concurrency),
                              " call(s) each", e.pool.workers ? ", worker nodes too" : "");
            }
            changed = true;
        }
        config_.servers = cfg.servers;
        config_.services_dir = cfg.services_dir;
        config_.revoked_clients = cfg.revoked_clients;
        config_.worker_clients = cfg.worker_clients;
        config_.refresh_interval_sec = cfg.refresh_interval_sec;
        config_.request_timeout_ms = cfg.request_timeout_ms;
        config_.connect_timeout_ms = cfg.connect_timeout_ms;
        rebuild_worker_specs_locked();
        if (changed) {
            bump_locked();
            slot_cv_.notify_all();
        }
    }
    for (auto& up : to_stop) stop_later(std::move(up));
    for (auto& [name, i, gen] : to_connect) pool_.post([this, name = name, i = i, gen = gen] { connect(name, i, gen); });
}

void Registry::stop_later(std::shared_ptr<Upstream> up) {
    pool_.post([up = std::move(up)] { up->stop(); });
}

// ------------------------------------------------------ local instances ---

void Registry::connect(const std::string& name, size_t idx, uint64_t gen) {
    json spec;
    Millis connect_timeout{0};
    std::string tag;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = servers_.find(name);
        if (stopping_ || it == servers_.end() || idx >= it->second.locals.size() || it->second.locals[idx].gen != gen)
            return;
        spec = it->second.spec;
        connect_timeout = Millis(config_.connect_timeout_ms);
        tag = label(name, idx, it->second.locals.size());
    }
    log::info("[", tag, "] connecting");
    std::shared_ptr<Upstream> up;
    try {
        up = make_upstream(tag, spec);
        up->on_notification = [this, name, idx, gen, tag](const std::string& method, const json& params) {
            if (method == "notifications/tools/list_changed" || method == "notifications/resources/list_changed" ||
                method == "notifications/prompts/list_changed") {
                log::info("[", tag, "] ", method);
                pool_.post([this, name, idx, gen] { refresh(name, idx, gen); });
            } else if (method == "notifications/message") {
                log::info("[", tag, "] log: ", dump_safe(params.value("data", json())));
            } else {
                log::debug("[", tag, "] notification ", method);
            }
        };
        up->on_closed = [this, name, idx, gen] { on_upstream_closed(name, idx, gen); };
        up->start();
        up->handshake(connect_timeout);
        Lists lists = fetch_lists(*up, connect_timeout);

        std::shared_ptr<Upstream> stale;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = servers_.find(name);
            if (stopping_ || it == servers_.end() || idx >= it->second.locals.size() ||
                it->second.locals[idx].gen != gen) {
                stale = up;
            } else if (!up->alive()) {
                throw std::runtime_error("connection closed during initialisation");
            } else {
                Entry& e = it->second;
                Instance& in = e.locals[idx];
                in.up = up;
                in.status = "ready";
                in.error.clear();
                in.failures = 0;
                in.inflight = 0;
                e.transport = up->transport();
                e.server_info = up->server_info();
                e.instructions = up->instructions();
                e.lists = std::move(lists);
                e.has_lists = true;
                bump_locked();
                slot_cv_.notify_all();
                log::info("[", tag, "] ready: ", e.lists.tools.size(), " tools, ", e.lists.resources.size(),
                          " resources, ", e.lists.prompts.size(), " prompts");
            }
        }
        if (stale) stale->stop();
    } catch (const std::exception& ex) {
        if (up) up->stop();
        std::lock_guard<std::mutex> lk(mu_);
        auto it = servers_.find(name);
        if (stopping_ || it == servers_.end() || idx >= it->second.locals.size() || it->second.locals[idx].gen != gen)
            return;
        Instance& in = it->second.locals[idx];
        in.status = "error";
        in.error = ex.what();
        in.failures++;
        int delay = std::min(60, 1 << std::min(in.failures, 6));
        in.next_retry = Clock::now() + std::chrono::seconds(delay);
        bump_locked();
        slot_cv_.notify_all();  // queued calls may have nothing left to wait for
        log::warn("[", tag, "] connection failed: ", ex.what(), " (retry in ", delay, "s)");
    }
}

void Registry::refresh(const std::string& name, size_t idx, uint64_t gen) {
    std::shared_ptr<Upstream> up;
    Millis t{0};
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = servers_.find(name);
        if (stopping_ || it == servers_.end() || idx >= it->second.locals.size()) return;
        const Instance& in = it->second.locals[idx];
        if (in.gen != gen || in.status != "ready") return;
        up = in.up;
        t = Millis(config_.connect_timeout_ms);
    }
    if (!up) return;
    try {
        Lists l = fetch_lists(*up, t);
        std::lock_guard<std::mutex> lk(mu_);
        auto it = servers_.find(name);
        if (it == servers_.end() || idx >= it->second.locals.size() || it->second.locals[idx].gen != gen) return;
        Entry& e = it->second;
        if (!e.has_lists || l != e.lists) {
            e.lists = std::move(l);
            e.has_lists = true;
            bump_locked();
            log::info("[", name, "] catalog updated: ", e.lists.tools.size(), " tools, ", e.lists.resources.size(),
                      " resources, ", e.lists.prompts.size(), " prompts");
        }
    } catch (const std::exception& ex) {
        log::warn("[", name, "] refresh failed: ", ex.what());
    }
}

void Registry::on_upstream_closed(const std::string& name, size_t idx, uint64_t gen) {
    std::shared_ptr<Upstream> stale;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = servers_.find(name);
        if (stopping_ || it == servers_.end() || idx >= it->second.locals.size()) return;
        Entry& e = it->second;
        Instance& in = e.locals[idx];
        if (in.gen != gen || in.status != "ready") return;
        stale = std::move(in.up);
        in.status = "error";
        in.error = "connection closed";
        in.failures++;
        in.next_retry = Clock::now() + std::chrono::seconds(std::min(60, 1 << std::min(in.failures, 6)));
        if (std::none_of(e.locals.begin(), e.locals.end(), [](const Instance& i) { return i.status == "ready"; })) {
            e.lists = Lists{};
            e.has_lists = false;
        }
        bump_locked();
        slot_cv_.notify_all();
    }
    if (stale) stop_later(std::move(stale));
}

void Registry::supervisor_loop() {
    auto last_watch = Clock::now();
    auto last_refresh = Clock::now();
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(sup_mu_);
            sup_cv_.wait_for(lk, std::chrono::seconds(1));
        }
        int refresh_sec = 0;
        std::vector<std::tuple<std::string, size_t, uint64_t>> to_connect;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stopping_) return;
            auto now = Clock::now();
            for (auto& [name, e] : servers_) {
                if (e.disabled) continue;
                for (size_t i = 0; i < e.locals.size(); ++i) {
                    Instance& in = e.locals[i];
                    if (in.status == "error" && now >= in.next_retry) {
                        in.status = "connecting";
                        in.gen = next_gen_++;
                        in.inflight = 0;
                        to_connect.emplace_back(name, i, in.gen);
                    }
                }
            }
            std::vector<std::string> gone;
            for (auto& [id, w] : workers_) {
                if (w.polling == 0 && now - w.last_seen > std::chrono::seconds(kWorkerTimeoutSeconds)) gone.push_back(id);
            }
            for (auto& id : gone) drop_worker_locked(id, "no contact for " + std::to_string(kWorkerTimeoutSeconds) + "s");
            if (!to_connect.empty()) bump_locked();
            refresh_sec = config_.refresh_interval_sec;
        }
        for (auto& [name, i, gen] : to_connect)
            pool_.post([this, name = name, i = i, gen = gen] { connect(name, i, gen); });

        auto now = Clock::now();
        if (now - last_watch >= std::chrono::seconds(2)) {
            last_watch = now;
            std::lock_guard<std::mutex> rl(reload_mu_);
            std::string services_dir;
            {
                std::lock_guard<std::mutex> lk(mu_);
                services_dir = config_.services_dir;
            }
            std::string sig = config_signature(config_path_, services_dir);
            if (sig != config_sig_) {
                log::info("configuration or enabled services changed, reloading");
                try {
                    ServerConfig cfg = load_config_file(config_path_);
                    config_sig_ = config_signature(config_path_, cfg.services_dir);
                    apply_config(cfg, std::nullopt);
                } catch (const std::exception& ex) {
                    config_sig_ = sig;  // do not retry until the next change
                    log::error("configuration not applied: ", ex.what());
                }
            }
        }
        if (refresh_sec > 0 && now - last_refresh >= std::chrono::seconds(refresh_sec)) {
            last_refresh = now;
            std::vector<std::tuple<std::string, size_t, uint64_t>> ready;
            {
                std::lock_guard<std::mutex> lk(mu_);
                for (auto& [name, e] : servers_) {
                    for (size_t i = 0; i < e.locals.size(); ++i) {
                        if (e.locals[i].status == "ready") {
                            ready.emplace_back(name, i, e.locals[i].gen);
                            break;
                        }
                    }
                }
            }
            for (auto& [name, i, gen] : ready)
                pool_.post([this, name = name, i = i, gen = gen] { refresh(name, i, gen); });
        }
    }
}

}  // namespace mcpp
