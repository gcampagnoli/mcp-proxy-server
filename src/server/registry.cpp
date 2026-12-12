// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#include "server/registry.hpp"

#include "common/log.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <stdexcept>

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
    if (j.contains("revoked_clients")) c.revoked_clients = j["revoked_clients"].get<std::vector<std::string>>();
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

Registry::Registry(std::string config_path, ServerConfig config)
    : config_path_(std::move(config_path)), config_(std::move(config)) {}

Registry::~Registry() { shutdown(); }

void Registry::start() {
    ServerConfig initial;
    {
        std::lock_guard<std::mutex> lk(mu_);
        initial = config_;
    }
    config_sig_ = config_signature(config_path_, initial.services_dir);
    apply_config(initial, std::nullopt);
    supervisor_ = std::thread([this] { supervisor_loop(); });
}

void Registry::shutdown() {
    std::vector<std::shared_ptr<Upstream>> ups;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stopping_) return;
        stopping_ = true;
        for (auto& [_, e] : servers_) {
            if (e.up) ups.push_back(std::move(e.up));
        }
        changed_cv_.notify_all();
    }
    sup_cv_.notify_all();
    if (supervisor_.joinable()) supervisor_.join();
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
    changed_cv_.wait_for(lk, timeout, [&] { return version_ != since || stopping_; });
    return version_;
}

json Registry::catalog() const {
    std::lock_guard<std::mutex> lk(mu_);
    json servers = json::array();
    for (const auto& [name, e] : servers_) {
        servers.push_back({{"name", name},
                           {"status", e.status},
                           {"error", e.error},
                           {"transport", e.transport},
                           {"serverInfo", e.server_info},
                           {"instructions", e.instructions},
                           {"tools", e.lists.tools},
                           {"resources", e.lists.resources},
                           {"resourceTemplates", e.lists.templates},
                           {"prompts", e.lists.prompts}});
    }
    return json{{"version", version_}, {"servers", servers}};
}

json Registry::call(const std::string& server, const std::string& method, const json& params,
                    std::optional<Millis> timeout) {
    std::shared_ptr<Upstream> up;
    Millis t{0};
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = servers_.find(server);
        if (it == servers_.end()) throw RpcError(rpc::InvalidParams, "unknown server '" + server + "'");
        const Entry& e = it->second;
        if (e.status != "ready" || !e.up) {
            throw RpcError(rpc::ServerUnavailable,
                           "server '" + server + "' is " + e.status + (e.error.empty() ? "" : ": " + e.error));
        }
        up = e.up;
        t = timeout.value_or(Millis(config_.request_timeout_ms));
    }
    return up->request(method, params, t);
}

void Registry::reload(const std::optional<std::string>& server, bool restart) {
    std::lock_guard<std::mutex> rl(reload_mu_);
    ServerConfig cfg = load_config_file(config_path_);
    config_sig_ = config_signature(config_path_, cfg.services_dir);
    if (server && !cfg.servers.count(*server)) throw std::invalid_argument("unknown server '" + *server + "'");

    std::optional<std::string> force;
    if (restart) force = server.value_or(std::string());
    apply_config(cfg, force);
    if (restart) return;

    // Soft reload: re-fetch the lists of the running servers and retry the
    // failed ones right away.
    std::vector<std::pair<std::string, uint64_t>> to_refresh, to_connect;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& [name, e] : servers_) {
            if (server && name != *server) continue;
            if (e.status == "ready") {
                to_refresh.emplace_back(name, e.gen);
            } else if (e.status == "error") {
                e.status = "connecting";
                e.error.clear();
                to_connect.emplace_back(name, ++e.gen);
            }
        }
        if (!to_connect.empty()) bump_locked();
    }
    for (auto& [name, gen] : to_refresh) pool_.post([this, name = name, gen = gen] { refresh(name, gen); });
    for (auto& [name, gen] : to_connect) pool_.post([this, name = name, gen = gen] { connect(name, gen); });
}

void Registry::apply_config(const ServerConfig& cfg, const std::optional<std::string>& force) {
    std::vector<std::shared_ptr<Upstream>> to_stop;
    std::vector<std::pair<std::string, uint64_t>> to_connect;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stopping_) return;
        bool changed = false;
        for (auto it = servers_.begin(); it != servers_.end();) {
            if (!cfg.servers.count(it->first)) {
                log::info("[", it->first, "] removed from the configuration");
                if (it->second.up) to_stop.push_back(std::move(it->second.up));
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
            e.disabled = spec.value("disabled", false);
            if (e.up) to_stop.push_back(std::move(e.up));
            e.up.reset();
            e.lists = Lists{};
            e.error.clear();
            e.failures = 0;
            ++e.gen;
            if (e.disabled) {
                e.status = "disabled";
            } else {
                e.status = "connecting";
                to_connect.emplace_back(name, e.gen);
            }
            changed = true;
        }
        config_.servers = cfg.servers;
        config_.services_dir = cfg.services_dir;
        config_.revoked_clients = cfg.revoked_clients;
        config_.refresh_interval_sec = cfg.refresh_interval_sec;
        config_.request_timeout_ms = cfg.request_timeout_ms;
        config_.connect_timeout_ms = cfg.connect_timeout_ms;
        if (changed) bump_locked();
    }
    for (auto& up : to_stop) stop_later(std::move(up));
    for (auto& [name, gen] : to_connect) pool_.post([this, name = name, gen = gen] { connect(name, gen); });
}

void Registry::stop_later(std::shared_ptr<Upstream> up) {
    pool_.post([up = std::move(up)] { up->stop(); });
}

Registry::Lists Registry::fetch_lists(Upstream& up) {
    Millis t;
    {
        std::lock_guard<std::mutex> lk(mu_);
        t = Millis(config_.connect_timeout_ms);
    }
    Lists l;
    const json& caps = up.capabilities();
    bool none_declared = !caps.contains("tools") && !caps.contains("resources") && !caps.contains("prompts");
    auto fetch = [&](const char* cap, const char* method, const char* key, json& out, bool optional) {
        bool declared = caps.contains(cap);
        if (!declared && !none_declared) return;
        try {
            out = up.list_all(method, key, t);
        } catch (const RpcError& e) {
            if (declared && !optional && e.code() != rpc::MethodNotFound) throw;
        }
    };
    fetch("tools", "tools/list", "tools", l.tools, false);
    fetch("resources", "resources/list", "resources", l.resources, false);
    fetch("resources", "resources/templates/list", "resourceTemplates", l.templates, true);
    fetch("prompts", "prompts/list", "prompts", l.prompts, false);
    return l;
}

void Registry::connect(const std::string& name, uint64_t gen) {
    json spec;
    Millis connect_timeout{0};
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = servers_.find(name);
        if (stopping_ || it == servers_.end() || it->second.gen != gen) return;
        spec = it->second.spec;
        connect_timeout = Millis(config_.connect_timeout_ms);
    }
    log::info("[", name, "] connecting");
    std::shared_ptr<Upstream> up;
    try {
        up = make_upstream(name, spec);
        up->on_notification = [this, name, gen](const std::string& method, const json& params) {
            if (method == "notifications/tools/list_changed" || method == "notifications/resources/list_changed" ||
                method == "notifications/prompts/list_changed") {
                log::info("[", name, "] ", method);
                pool_.post([this, name, gen] { refresh(name, gen); });
            } else if (method == "notifications/message") {
                log::info("[", name, "] log: ", dump_safe(params.value("data", json())));
            } else {
                log::debug("[", name, "] notification ", method);
            }
        };
        up->on_closed = [this, name, gen] { on_upstream_closed(name, gen); };
        up->start();
        up->handshake(connect_timeout);
        Lists lists = fetch_lists(*up);

        std::shared_ptr<Upstream> stale;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = servers_.find(name);
            if (stopping_ || it == servers_.end() || it->second.gen != gen) {
                stale = up;
            } else if (!up->alive()) {
                throw std::runtime_error("connection closed during initialisation");
            } else {
                Entry& e = it->second;
                e.up = up;
                e.status = "ready";
                e.error.clear();
                e.failures = 0;
                e.transport = up->transport();
                e.server_info = up->server_info();
                e.instructions = up->instructions();
                e.lists = std::move(lists);
                bump_locked();
                log::info("[", name, "] ready: ", e.lists.tools.size(), " tools, ", e.lists.resources.size(),
                          " resources, ", e.lists.prompts.size(), " prompts");
            }
        }
        if (stale) stale->stop();
    } catch (const std::exception& ex) {
        if (up) up->stop();
        std::lock_guard<std::mutex> lk(mu_);
        auto it = servers_.find(name);
        if (stopping_ || it == servers_.end() || it->second.gen != gen) return;
        Entry& e = it->second;
        e.status = "error";
        e.error = ex.what();
        e.failures++;
        int delay = std::min(60, 1 << std::min(e.failures, 6));
        e.next_retry = Clock::now() + std::chrono::seconds(delay);
        bump_locked();
        log::warn("[", name, "] connection failed: ", ex.what(), " (retry in ", delay, "s)");
    }
}

void Registry::refresh(const std::string& name, uint64_t gen) {
    std::shared_ptr<Upstream> up;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = servers_.find(name);
        if (stopping_ || it == servers_.end() || it->second.gen != gen || it->second.status != "ready") return;
        up = it->second.up;
    }
    if (!up) return;
    try {
        Lists l = fetch_lists(*up);
        std::lock_guard<std::mutex> lk(mu_);
        auto it = servers_.find(name);
        if (it == servers_.end() || it->second.gen != gen || it->second.status != "ready") return;
        Entry& e = it->second;
        if (l.tools != e.lists.tools || l.resources != e.lists.resources || l.templates != e.lists.templates ||
            l.prompts != e.lists.prompts) {
            e.lists = std::move(l);
            bump_locked();
            log::info("[", name, "] catalog updated: ", e.lists.tools.size(), " tools, ", e.lists.resources.size(),
                      " resources, ", e.lists.prompts.size(), " prompts");
        }
    } catch (const std::exception& ex) {
        log::warn("[", name, "] refresh failed: ", ex.what());
    }
}

void Registry::on_upstream_closed(const std::string& name, uint64_t gen) {
    std::shared_ptr<Upstream> stale;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = servers_.find(name);
        if (stopping_ || it == servers_.end() || it->second.gen != gen || it->second.status != "ready") return;
        Entry& e = it->second;
        stale = std::move(e.up);
        e.status = "error";
        e.error = "connection closed";
        e.lists = Lists{};
        e.failures++;
        e.next_retry = Clock::now() + std::chrono::seconds(std::min(60, 1 << std::min(e.failures, 6)));
        bump_locked();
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
        std::vector<std::pair<std::string, uint64_t>> to_connect;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stopping_) return;
            auto now = Clock::now();
            for (auto& [name, e] : servers_) {
                if (e.status == "error" && !e.disabled && now >= e.next_retry) {
                    e.status = "connecting";
                    to_connect.emplace_back(name, ++e.gen);
                }
            }
            if (!to_connect.empty()) bump_locked();
            refresh_sec = config_.refresh_interval_sec;
        }
        for (auto& [name, gen] : to_connect) pool_.post([this, name = name, gen = gen] { connect(name, gen); });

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
            std::vector<std::pair<std::string, uint64_t>> ready;
            {
                std::lock_guard<std::mutex> lk(mu_);
                for (auto& [name, e] : servers_)
                    if (e.status == "ready") ready.emplace_back(name, e.gen);
            }
            for (auto& [name, gen] : ready) pool_.post([this, name = name, gen = gen] { refresh(name, gen); });
        }
    }
}

}  // namespace mcpp
