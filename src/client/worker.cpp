// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#include "client/worker.hpp"

#include "common/log.hpp"

#include <algorithm>
#include <thread>
#include <tuple>

namespace mcpp {

namespace {

constexpr Millis kConnectTimeout{30000};

std::string label(const std::string& name, size_t idx, size_t count) {
    return count > 1 ? name + "#" + std::to_string(idx + 1) : name;
}

}  // namespace

WorkerNode::WorkerNode(RemoteApi api, WorkerOptions options) : api_(std::move(api)), opt_(std::move(options)) {}

int WorkerNode::run(const std::atomic<bool>& stop) {
    log::info("benchmarking this machine (", opt_.bench_ms, " ms)");
    bench_ = run_benchmark(opt_.bench_ms);
    if (opt_.name.empty()) opt_.name = bench_.sys.hostname.empty() ? "worker" : bench_.sys.hostname;
    log::info("benchmark: ", bench_.sys.cpus, " CPUs (", bench_.sys.cpu_model.empty() ? "?" : bench_.sys.cpu_model, "), ",
              bench_.sys.ram_available_mb, "/", bench_.sys.ram_total_mb, " MB RAM free, CPU ",
              static_cast<int>(bench_.cpu_single), " MB/s single, ", static_cast<int>(bench_.cpu_multi),
              " MB/s all cores, memory ", static_cast<int>(bench_.mem_gbps), " GB/s");

    std::thread([this] { maintenance_loop(); }).detach();

    // The poll blocks up to 20 s: it runs on its own thread so that a stop
    // request is served at once.
    std::thread([this] {
        int backoff = 1;
        bool registered = false;
        while (!stopping_) {
            try {
                if (!registered) {
                    registered = register_node();
                    backoff = 1;
                    continue;
                }
                std::map<std::string, uint64_t> sent;
                bool connecting = false;
                json body = status_report(sent, connecting);
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    body["id"] = id_;
                    body["servicesSig"] = sig_;
                }
                body["waitSec"] = connecting ? 1 : 20;
                body["ramAvailableMB"] = system_info().ram_available_mb;
                json r = api_.post("/v1/workers/poll", body, 45);
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    for (auto& [name, ver] : sent) {
                        auto it = services_.find(name);
                        if (it != services_.end()) it->second.sent_ver = ver;
                    }
                }
                if (r.contains("jobs") && r["jobs"].is_array()) {
                    for (const auto& job : r["jobs"]) std::thread([this, job] { run_job(job); }).detach();
                }
                if (r.value("shutdown", false)) {
                    on_server_closing(r.value("reason", std::string("the server is shutting down")));
                    registered = false;
                    std::this_thread::sleep_for(std::chrono::seconds(backoff));
                    backoff = std::min(backoff * 2, 30);
                    continue;
                }
                std::string sig = r.value("servicesSig", std::string());
                bool changed;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    changed = sig != sig_;
                }
                if (changed) {
                    log::info("the server changed the services for workers: registering again");
                    registered = false;
                }
                backoff = 1;
            } catch (const HttpError& e) {
                if (stopping_) break;
                if (e.status == 503) {  // closing, or not up yet
                    log::info("the server is not taking workers (", e.what(), "): retry in ", backoff, "s");
                    registered = false;
                    std::this_thread::sleep_for(std::chrono::seconds(backoff));
                    backoff = std::min(backoff * 2, 30);
                    continue;
                }
                if (e.status == 404) {
                    log::warn("the server no longer knows this worker (restarted?): registering again");
                    registered = false;
                    continue;
                }
                log::error(e.what());
                registered = false;
                std::this_thread::sleep_for(std::chrono::seconds(e.status == 403 ? 30 : backoff));
                backoff = std::min(backoff * 2, 30);
            } catch (const std::exception& e) {
                if (stopping_) break;
                log::warn("server unreachable: ", e.what(), " (retry in ", backoff, "s)");
                std::this_thread::sleep_for(std::chrono::seconds(backoff));
                backoff = std::min(backoff * 2, 30);
            }
        }
    }).detach();

    while (!stop) std::this_thread::sleep_for(std::chrono::milliseconds(200));
    stopping_ = true;
    log::info("stopping");
    std::string id;
    {
        std::lock_guard<std::mutex> lk(mu_);
        id = id_;
    }
    if (!id.empty()) {
        try {
            api_.post("/v1/workers/unregister", json{{"id", id}}, 5);
        } catch (const std::exception& e) {
            log::debug("unregister: ", e.what());
        }
    }
    stop_all();
    return 0;
}

bool WorkerNode::register_node() {
    json bench = bench_.to_json();
    bench["ramAvailableMB"] = system_info().ram_available_mb;
    json body{{"name", opt_.name}, {"version", MCP_PROXY_VERSION}, {"benchmark", bench}};
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!id_.empty()) body["id"] = id_;
    }
    json r = api_.post("/v1/workers/register", body, 30);
    std::string id = r.value("id", std::string());
    if (id.empty()) throw std::runtime_error("the server did not assign a worker id");
    bool first;
    {
        std::lock_guard<std::mutex> lk(mu_);
        first = id_ != id;
        id_ = id;
        sig_ = r.value("servicesSig", std::string());
        for (auto& [_, s] : services_) s.sent_ver = 0;  // the server may have lost them
    }
    if (first) {
        log::info("registered with ", api_.url(), " as worker '", opt_.name, "' (id ", id, ")",
                  r.contains("score") && r["score"].is_number()
                      ? ", score " + std::to_string(r["score"].get<int64_t>()) + " (server = 100)"
                      : std::string());
    }
    if (opt_.sync && r.contains("files") && r["files"].is_object()) {
        std::string root = r["files"].value("root", std::string());
        std::string root_id = r["files"].value("rootId", std::string());
        bool same;
        {
            std::lock_guard<std::mutex> lk(mu_);
            same = replica_ && replica_->server_root() == root;
        }
        if (!same && !root.empty()) {
            try {
                auto replica = std::make_shared<FileReplica>(api_, opt_.name, root, root_id,
                                                             opt_.files_dir.empty() ? root : opt_.files_dir);
                if (replica->shared())
                    log::info("files: ", replica->local_root(), " is the server's own folder, nothing to replicate");
                else
                    log::info("files: replica of ", root, " in ", replica->local_root(),
                              " (files are fetched when a call names them)");
                std::lock_guard<std::mutex> lk(mu_);
                replica_ = std::move(replica);
            } catch (const std::exception& e) {
                log::error("files: ", e.what(), " - calls will see no shared files (use --files-dir)");
            }
        }
    }
    apply_services(r.contains("services") && r["services"].is_object() ? r["services"] : json::object());
    return true;
}

void WorkerNode::apply_services(const json& specs) {
    std::vector<std::shared_ptr<Upstream>> to_stop;
    std::vector<std::tuple<std::string, size_t, uint64_t>> to_connect;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto it = services_.begin(); it != services_.end();) {
            if (!specs.contains(it->first)) {
                log::info("[", it->first, "] no longer offered to workers: stopping it");
                for (auto& in : it->second.insts)
                    if (in.up) to_stop.push_back(std::move(in.up));
                it = services_.erase(it);
            } else {
                ++it;
            }
        }
        for (auto& [name, spec] : specs.items()) {
            if (!opt_.only.empty() && !opt_.only.count(name)) continue;
            auto existing = services_.find(name);
            if (existing != services_.end() && existing->second.spec == spec) continue;
            PoolSpec pool;
            try {
                pool = parse_pool(spec);
            } catch (const std::exception& e) {
                log::error("[", name, "] bad pool settings: ", e.what());
                continue;
            }
            if (existing != services_.end()) {
                log::info("[", name, "] settings changed: restarting it");
                for (auto& in : existing->second.insts)
                    if (in.up) to_stop.push_back(std::move(in.up));
            }
            Service& s = services_[name];
            s = Service{};
            s.spec = spec;
            s.pool = pool;
            int n = opt_.instances > 0             ? opt_.instances
                    : pool.worker_instances > 0 ? pool.worker_instances
                                                : auto_instances(system_info(), pool.ram_mb);
            for (int i = 0; i < n; ++i) {
                Inst in;
                in.gen = next_gen_++;
                s.insts.push_back(in);
                to_connect.emplace_back(name, static_cast<size_t>(i), in.gen);
            }
            log::info("[", name, "] starting ", n, " process", n == 1 ? "" : "es", " x ",
                      pool.concurrency == 0 ? std::string("unlimited") : std::to_string(pool.concurrency), " call(s)");
        }
    }
    for (auto& up : to_stop) std::thread([up] { up->stop(); }).detach();
    for (auto& [name, i, gen] : to_connect)
        std::thread([this, name = name, i = i, gen = gen] { connect(name, i, gen); }).detach();
}

void WorkerNode::connect(const std::string& name, size_t idx, uint64_t gen) {
    json spec;
    std::string tag;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = services_.find(name);
        if (stopping_ || it == services_.end() || idx >= it->second.insts.size() || it->second.insts[idx].gen != gen)
            return;
        spec = it->second.spec;
        tag = label(name, idx, it->second.insts.size());
    }
    std::shared_ptr<Upstream> up;
    try {
        up = make_upstream(tag, spec);
        up->on_notification = [this, name, idx, gen](const std::string& method, const json&) {
            if (method == "notifications/tools/list_changed" || method == "notifications/resources/list_changed" ||
                method == "notifications/prompts/list_changed")
                std::thread([this, name, idx, gen] { refresh(name, idx, gen); }).detach();
        };
        up->on_closed = [this, name, idx, gen] { on_closed(name, idx, gen); };
        up->start();
        up->handshake(kConnectTimeout);
        CatalogLists lists = fetch_lists(*up, kConnectTimeout);
        std::shared_ptr<Upstream> stale;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = services_.find(name);
            if (stopping_ || it == services_.end() || idx >= it->second.insts.size() ||
                it->second.insts[idx].gen != gen) {
                stale = up;
            } else {
                Service& s = it->second;
                Inst& in = s.insts[idx];
                in.up = up;
                in.status = "ready";
                in.error.clear();
                in.failures = 0;
                in.inflight = 0;
                s.transport = up->transport();
                s.server_info = up->server_info();
                s.instructions = up->instructions();
                if (!s.has_lists || lists != s.lists) {
                    s.lists = std::move(lists);
                    s.has_lists = true;
                    ++s.lists_ver;
                }
                log::info("[", tag, "] ready: ", s.lists.tools.size(), " tools");
                cv_.notify_all();
            }
        }
        if (stale) stale->stop();
    } catch (const std::exception& e) {
        if (up) up->stop();
        std::lock_guard<std::mutex> lk(mu_);
        auto it = services_.find(name);
        if (it == services_.end() || idx >= it->second.insts.size() || it->second.insts[idx].gen != gen) return;
        Inst& in = it->second.insts[idx];
        in.status = "error";
        in.error = e.what();
        in.failures++;
        int delay = std::min(60, 1 << std::min(in.failures, 6));
        in.next_retry = Clock::now() + std::chrono::seconds(delay);
        log::warn("[", tag, "] cannot start: ", e.what(), " (retry in ", delay, "s)");
    }
}

void WorkerNode::refresh(const std::string& name, size_t idx, uint64_t gen) {
    std::shared_ptr<Upstream> up;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = services_.find(name);
        if (it == services_.end() || idx >= it->second.insts.size() || it->second.insts[idx].gen != gen) return;
        up = it->second.insts[idx].up;
    }
    if (!up) return;
    try {
        CatalogLists lists = fetch_lists(*up, kConnectTimeout);
        std::lock_guard<std::mutex> lk(mu_);
        auto it = services_.find(name);
        if (it == services_.end()) return;
        if (!it->second.has_lists || lists != it->second.lists) {
            it->second.lists = std::move(lists);
            it->second.has_lists = true;
            ++it->second.lists_ver;
        }
    } catch (const std::exception& e) {
        log::warn("[", name, "] refresh failed: ", e.what());
    }
}

void WorkerNode::on_closed(const std::string& name, size_t idx, uint64_t gen) {
    std::shared_ptr<Upstream> stale;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = services_.find(name);
        if (stopping_ || it == services_.end() || idx >= it->second.insts.size()) return;
        Inst& in = it->second.insts[idx];
        if (in.gen != gen || in.status != "ready") return;
        stale = std::move(in.up);
        in.status = "error";
        in.error = "process exited";
        in.failures++;
        in.next_retry = Clock::now() + std::chrono::seconds(std::min(60, 1 << std::min(in.failures, 6)));
        log::warn("[", label(name, idx, it->second.insts.size()), "] process exited");
    }
    if (stale) std::thread([stale] { stale->stop(); }).detach();
}

json WorkerNode::status_report(std::map<std::string, uint64_t>& sent, bool& connecting) {
    std::lock_guard<std::mutex> lk(mu_);
    json services = json::object();
    connecting = false;
    for (auto& [name, s] : services_) {
        int ready = 0;
        bool conn = false;
        std::string error;
        for (const auto& in : s.insts) {
            if (in.status == "ready") ++ready;
            else if (in.status == "connecting") conn = true;
            else if (error.empty()) error = in.error;
        }
        connecting = connecting || conn;
        int per = s.pool.concurrency > 0 ? s.pool.concurrency : 8;
        json item{{"status", ready > 0 ? "ready" : conn ? "connecting" : "error"},
                  {"error", ready > 0 ? std::string() : error},
                  {"instances", s.insts.size()},
                  {"capacity", ready * per},
                  {"transport", s.transport},
                  {"serverInfo", s.server_info},
                  {"instructions", s.instructions}};
        if (s.has_lists && s.sent_ver != s.lists_ver) {
            item["lists"] = s.lists.to_json();
            sent[name] = s.lists_ver;
        }
        services[name] = std::move(item);
    }
    return json{{"services", services}};
}

void WorkerNode::run_job(const json& job) {
    json result{{"job", job.value("job", uint64_t{0})}};
    const std::string name = job.value("server", std::string());
    const std::string method = job.value("method", std::string());
    json params = job.contains("params") ? job["params"] : json::object();
    Millis timeout(std::max<int64_t>(1000, job.value("timeoutMs", int64_t{120000})));
    auto deadline = Clock::now() + timeout;

    std::shared_ptr<Upstream> up;
    size_t idx = 0;
    uint64_t gen = 0;
    {
        std::unique_lock<std::mutex> lk(mu_);
        for (;;) {
            auto it = services_.find(name);
            if (it == services_.end()) break;
            Service& s = it->second;
            int best = -1;
            for (size_t i = 0; i < s.insts.size(); ++i) {
                const Inst& in = s.insts[i];
                if (in.status != "ready" || !in.up) continue;
                if (s.pool.concurrency > 0 && in.inflight >= s.pool.concurrency) continue;
                if (best < 0 || in.inflight < s.insts[best].inflight) best = static_cast<int>(i);
            }
            if (best >= 0) {
                idx = static_cast<size_t>(best);
                Inst& in = s.insts[idx];
                ++in.inflight;
                up = in.up;
                gen = in.gen;
                break;
            }
            if (cv_.wait_until(lk, deadline) == std::cv_status::timeout || stopping_) break;
        }
    }
    if (!up) {
        result["error"] = RpcError(rpc::ServerUnavailable, "no process of '" + name + "' is free on worker '" +
                                                               opt_.name + "'")
                              .to_json();
        post_result(result);
        return;
    }
    std::shared_ptr<FileReplica> replica;
    {
        std::lock_guard<std::mutex> lk(mu_);
        replica = replica_;
    }
    FileReplica::Session files;
    bool prepared = false;
    try {
        if (replica) {
            files = replica->prepare(params);  // fetches the files the call names
            prepared = true;
        }
        Millis left = std::max(Millis(1), std::chrono::duration_cast<Millis>(deadline - Clock::now()));
        result["result"] = up->request(method, params, left);
    } catch (const RpcError& e) {
        result["error"] = e.to_json();
    } catch (const std::exception& e) {
        result["error"] = RpcError(rpc::InternalError, e.what()).to_json();
    }
    if (prepared) {
        // Sends back what the tool wrote before the answer leaves.
        try {
            if (result.contains("result")) replica->finish(files, result["result"]);
            else replica->finish(files, result["error"]);
        } catch (const std::exception& e) {
            log::warn("[files] ", e.what());
        }
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = services_.find(name);
        if (it != services_.end() && idx < it->second.insts.size() && it->second.insts[idx].gen == gen)
            --it->second.insts[idx].inflight;
        cv_.notify_all();
    }
    post_result(result);
}

void WorkerNode::post_result(const json& body_in) {
    json body = body_in;
    {
        std::lock_guard<std::mutex> lk(mu_);
        body["id"] = id_;
    }
    for (int attempt = 0; attempt < 3; ++attempt) {
        try {
            api_.post("/v1/workers/result", body, 60);
            return;
        } catch (const HttpError& e) {
            log::warn("result of job ", body.value("job", uint64_t{0}), " refused: ", e.what());
            return;
        } catch (const std::exception& e) {
            log::warn("cannot send the result of job ", body.value("job", uint64_t{0}), ": ", e.what());
            std::this_thread::sleep_for(std::chrono::seconds(1 << attempt));
        }
    }
}

void WorkerNode::maintenance_loop() {
    while (!stopping_) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        std::vector<std::tuple<std::string, size_t, uint64_t>> to_connect;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto now = Clock::now();
            for (auto& [name, s] : services_) {
                for (size_t i = 0; i < s.insts.size(); ++i) {
                    Inst& in = s.insts[i];
                    if (in.status == "error" && now >= in.next_retry) {
                        in.status = "connecting";
                        in.gen = next_gen_++;
                        in.inflight = 0;
                        to_connect.emplace_back(name, i, in.gen);
                    }
                }
            }
        }
        for (auto& [name, i, gen] : to_connect)
            std::thread([this, name = name, i = i, gen = gen] { connect(name, i, gen); }).detach();
    }
}

void WorkerNode::stop_all() {
    std::vector<std::shared_ptr<Upstream>> ups;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& [_, s] : services_)
            for (auto& in : s.insts)
                if (in.up) ups.push_back(std::move(in.up));
        cv_.notify_all();
    }
    std::vector<std::thread> stoppers;  // in parallel: each one waits for its process to end
    for (auto& up : ups) stoppers.emplace_back([up] { up->stop(); });
    for (auto& t : stoppers) t.join();
}

void WorkerNode::on_server_closing(const std::string& reason) {
    bool any;
    {
        std::lock_guard<std::mutex> lk(mu_);
        any = !services_.empty();
    }
    if (any) log::info("the server is closing (", reason, "): closing the services in order");
    else log::info("the server is closing (", reason, "): waiting for it to come back");
    apply_services(json::object());
}

}  // namespace mcpp
