// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#include "server/upstream.hpp"

#include "common/log.hpp"
#include "common/process.hpp"
#include "common/url.hpp"

#include <httplib.h>

#include <atomic>
#include <future>
#include <map>
#include <mutex>
#include <thread>

namespace mcpp {

// ---------------------------------------------------------------- common ---

void Upstream::handshake(Millis timeout) {
    json params{{"protocolVersion", latest_protocol_version()},
                {"capabilities", json::object()},
                {"clientInfo", {{"name", "mcp-proxy-server"}, {"version", MCP_PROXY_VERSION}}}};
    json r = request("initialize", params, timeout);
    if (!r.is_object()) throw RpcError(rpc::InternalError, "initialize returned a non-object result");
    protocol_version_ = r.value("protocolVersion", latest_protocol_version());
    server_info_ = r.contains("serverInfo") ? r["serverInfo"] : json::object();
    capabilities_ = r.contains("capabilities") && r["capabilities"].is_object() ? r["capabilities"] : json::object();
    instructions_ = r.contains("instructions") && r["instructions"].is_string() ? r["instructions"].get<std::string>()
                                                                               : std::string();
    notify("notifications/initialized", json::object());
}

json Upstream::list_all(const std::string& method, const std::string& key, Millis timeout) {
    json all = json::array();
    json cursor;
    for (int page = 0; page < 1000; ++page) {
        json params = json::object();
        if (!cursor.is_null()) params["cursor"] = cursor;
        json r = request(method, params, timeout);
        if (r.contains(key) && r[key].is_array()) {
            for (auto& item : r[key]) all.push_back(item);
        }
        if (r.contains("nextCursor") && r["nextCursor"].is_string() && !r["nextCursor"].get<std::string>().empty()) {
            cursor = r["nextCursor"];
        } else {
            break;
        }
    }
    return all;
}

// ----------------------------------------------------------------- stdio ---

namespace {

class StdioUpstream : public Upstream {
public:
    StdioUpstream(std::string name, ProcessSpec spec) : name_(std::move(name)), spec_(std::move(spec)) {}
    ~StdioUpstream() override { stop(); }

    std::string transport() const override { return "stdio"; }
    bool alive() const override { return alive_; }

    void start() override {
        proc_.start(spec_);
        log::info("[", name_, "] started pid ", proc_.pid(), ": ", spec_.command);
        alive_ = true;
        reader_ = std::thread([this] { reader_loop(); });
    }

    void stop() override {
        if (stopping_.exchange(true)) return;
        {
            std::lock_guard<std::mutex> lk(write_mu_);
            proc_.close_stdin();
        }
        proc_.terminate();
        if (reader_.joinable()) {
            if (reader_.get_id() == std::this_thread::get_id()) reader_.detach();
            else reader_.join();
        }
        fail_pending("upstream stopped");
    }

    json request(const std::string& method, const json& params, Millis timeout) override {
        if (!alive_) throw RpcError(rpc::ServerUnavailable, "upstream '" + name_ + "' is not running");
        int64_t id = next_id_++;
        std::future<json> fut;
        {
            std::lock_guard<std::mutex> lk(pending_mu_);
            fut = pending_[id].get_future();
        }
        if (!send(make_request(id, method, params))) {
            erase_pending(id);
            throw RpcError(rpc::ServerUnavailable, "cannot write to upstream '" + name_ + "'");
        }
        if (fut.wait_for(timeout) != std::future_status::ready) {
            erase_pending(id);
            send(make_notification("notifications/cancelled", {{"requestId", id}, {"reason", "timeout"}}));
            throw RpcError(rpc::Timeout, "upstream '" + name_ + "' did not answer " + method + " in time");
        }
        json msg = fut.get();
        if (msg.contains("error")) throw RpcError::from_json(msg["error"]);
        return msg.contains("result") ? msg["result"] : json::object();
    }

    void notify(const std::string& method, const json& params) override { send(make_notification(method, params)); }

private:
    bool send(const json& msg) {
        std::string line = dump_safe(msg);
        line.push_back('\n');
        std::lock_guard<std::mutex> lk(write_mu_);
        return proc_.write_all(line);
    }

    void erase_pending(int64_t id) {
        std::lock_guard<std::mutex> lk(pending_mu_);
        pending_.erase(id);
    }

    void fail_pending(const std::string& why) {
        std::map<int64_t, std::promise<json>> pending;
        {
            std::lock_guard<std::mutex> lk(pending_mu_);
            pending.swap(pending_);
        }
        for (auto& [id, p] : pending) {
            p.set_value(json{{"error", RpcError(rpc::ServerUnavailable, why).to_json()}});
        }
    }

    void reader_loop() {
        std::string buf;
        std::vector<char> chunk(1 << 16);
        for (;;) {
            long n = proc_.read_some(chunk.data(), chunk.size());
            if (n <= 0) break;
            buf.append(chunk.data(), static_cast<size_t>(n));
            size_t pos;
            while ((pos = buf.find('\n')) != std::string::npos) {
                std::string line = buf.substr(0, pos);
                buf.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!line.empty()) handle_line(line);
            }
        }
        alive_ = false;
        fail_pending("upstream '" + name_ + "' closed its output");
        if (!stopping_) {
            log::warn("[", name_, "] process exited");
            if (on_closed) on_closed();
        }
    }

    void handle_line(const std::string& line) {
        json msg;
        try {
            msg = json::parse(line);
        } catch (const std::exception&) {
            log::debug("[", name_, "] non-JSON output: ", line.substr(0, 200));
            return;
        }
        if (!msg.is_object()) return;
        if (msg.contains("method") && msg["method"].is_string()) {
            std::string method = msg["method"];
            json params = msg.contains("params") ? msg["params"] : json::object();
            if (msg.contains("id")) {
                handle_server_request(msg["id"], method);
            } else if (on_notification) {
                on_notification(method, params);
            }
            return;
        }
        if (msg.contains("id") && msg["id"].is_number_integer()) {
            int64_t id = msg["id"].get<int64_t>();
            std::lock_guard<std::mutex> lk(pending_mu_);
            auto it = pending_.find(id);
            if (it != pending_.end()) {
                it->second.set_value(std::move(msg));
                pending_.erase(it);
            }
        }
    }

    // Requests the remote server sends to us (we are its client).
    void handle_server_request(const json& id, const std::string& method) {
        if (method == "ping") {
            send(make_result(id, json::object()));
        } else if (method == "roots/list") {
            send(make_result(id, {{"roots", json::array()}}));
        } else {
            send(make_error(id, RpcError(rpc::MethodNotFound, "mcp-proxy-server does not support " + method)));
        }
    }

    std::string name_;
    ProcessSpec spec_;
    Process proc_;
    std::thread reader_;
    std::mutex write_mu_;
    std::mutex pending_mu_;
    std::map<int64_t, std::promise<json>> pending_;
    std::atomic<int64_t> next_id_{1};
    std::atomic<bool> alive_{false};
    std::atomic<bool> stopping_{false};
};

// ------------------------------------------------------- streamable HTTP ---

std::vector<json> parse_sse(const std::string& body) {
    std::vector<json> out;
    std::string data;
    auto flush = [&] {
        if (data.empty()) return;
        try {
            out.push_back(json::parse(data));
        } catch (const std::exception&) {
        }
        data.clear();
    };
    size_t pos = 0;
    for (;;) {
        size_t end = body.find('\n', pos);
        std::string line = body.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) {
            flush();
        } else if (line.rfind("data:", 0) == 0) {
            std::string v = line.substr(5);
            if (!v.empty() && v[0] == ' ') v.erase(0, 1);
            if (!data.empty()) data.push_back('\n');
            data += v;
        }
        if (end == std::string::npos) break;
        pos = end + 1;
    }
    flush();
    return out;
}

class HttpUpstream : public Upstream {
public:
    HttpUpstream(std::string name, const std::string& url, std::map<std::string, std::string> headers)
        : name_(std::move(name)), url_(split_url(url)), headers_(std::move(headers)) {
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
        if (url_.https) throw std::invalid_argument("this build has no HTTPS support: " + url);
#endif
    }
    ~HttpUpstream() override { stop(); }

    std::string transport() const override { return "http"; }
    bool alive() const override { return alive_; }

    void start() override {
        alive_ = true;
        stopped_ = false;
    }

    void stop() override {
        if (stopped_.exchange(true)) return;
        alive_ = false;
        std::string sid = session_id();
        if (!sid.empty()) {  // best effort: tell the server the session is over
            try {
                auto cli = make_client(Millis(3000));
                httplib::Headers h = base_headers();
                cli->Delete(url_.path, h);
            } catch (...) {
            }
        }
    }

    json request(const std::string& method, const json& params, Millis timeout) override {
        if (!alive_) throw RpcError(rpc::ServerUnavailable, "upstream '" + name_ + "' is not connected");
        int64_t id = next_id_++;
        return post(make_request(id, method, params), id, timeout);
    }

    void notify(const std::string& method, const json& params) override {
        if (!alive_) return;
        try {
            post(make_notification(method, params), -1, Millis(15000));
        } catch (const std::exception& e) {
            log::warn("[", name_, "] notification ", method, " failed: ", e.what());
        }
    }

private:
    std::unique_ptr<httplib::Client> make_client(Millis timeout) const {
        auto cli = std::make_unique<httplib::Client>(url_.origin);
        cli->set_connection_timeout(std::chrono::seconds(10));
        cli->set_read_timeout(timeout);
        cli->set_write_timeout(std::chrono::seconds(30));
        cli->set_follow_location(true);
        return cli;
    }

    std::string session_id() const {
        std::lock_guard<std::mutex> lk(mu_);
        return session_id_;
    }

    httplib::Headers base_headers() const {
        httplib::Headers h;
        for (const auto& [k, v] : headers_) h.emplace(k, v);
        std::string sid = session_id();
        if (!sid.empty()) h.emplace("Mcp-Session-Id", sid);
        if (!protocol_version_.empty()) h.emplace("MCP-Protocol-Version", protocol_version_);
        return h;
    }

    // id < 0: notification, no result expected.
    json post(const json& msg, int64_t id, Millis timeout) {
        auto cli = make_client(timeout);
        httplib::Headers h = base_headers();
        h.emplace("Accept", "application/json, text/event-stream");
        bool had_session = h.count("Mcp-Session-Id") > 0;
        auto res = cli->Post(url_.path, h, dump_safe(msg), "application/json");
        if (!res) {
            throw RpcError(rpc::ServerUnavailable,
                           "upstream '" + name_ + "' HTTP error: " + httplib::to_string(res.error()));
        }
        if (res->has_header("Mcp-Session-Id")) {
            std::lock_guard<std::mutex> lk(mu_);
            session_id_ = res->get_header_value("Mcp-Session-Id");
        }
        if (res->status == 404 && had_session) {
            // Session expired on the remote side: reconnect from scratch.
            alive_ = false;
            if (on_closed) on_closed();
            throw RpcError(rpc::ServerUnavailable, "upstream '" + name_ + "' session expired");
        }
        if (res->status >= 400) {
            throw RpcError(rpc::ServerUnavailable, "upstream '" + name_ + "' HTTP " + std::to_string(res->status) +
                                                       ": " + res->body.substr(0, 300));
        }
        if (id < 0) return nullptr;

        std::vector<json> messages;
        std::string ctype = res->get_header_value("Content-Type");
        if (ctype.find("text/event-stream") != std::string::npos) {
            messages = parse_sse(res->body);
        } else {
            json body = json::parse(res->body, nullptr, false);
            if (body.is_array()) {
                for (auto& m : body) messages.push_back(m);
            } else if (!body.is_discarded()) {
                messages.push_back(body);
            }
        }
        for (auto& m : messages) {
            if (!m.is_object()) continue;
            if (m.contains("method") && m["method"].is_string() && !m.contains("id")) {
                if (on_notification) on_notification(m["method"], m.value("params", json::object()));
                continue;
            }
            if (m.contains("id") && m["id"] == id) {
                if (m.contains("error")) throw RpcError::from_json(m["error"]);
                return m.contains("result") ? m["result"] : json::object();
            }
        }
        throw RpcError(rpc::InternalError, "upstream '" + name_ + "' sent no response for request " +
                                               std::to_string(id));
    }

    std::string name_;
    SplitUrl url_;
    std::map<std::string, std::string> headers_;
    mutable std::mutex mu_;
    std::string session_id_;
    std::atomic<int64_t> next_id_{1};
    std::atomic<bool> alive_{false};
    std::atomic<bool> stopped_{false};
};

std::map<std::string, std::string> string_map(const json& spec, const char* key) {
    std::map<std::string, std::string> out;
    if (!spec.contains(key)) return out;
    if (!spec[key].is_object()) throw std::invalid_argument(std::string("'") + key + "' must be an object");
    for (auto& [k, v] : spec[key].items()) {
        out[k] = v.is_string() ? v.get<std::string>() : v.dump();
    }
    return out;
}

}  // namespace

std::shared_ptr<Upstream> make_upstream(const std::string& name, const json& spec) {
    if (!spec.is_object()) throw std::invalid_argument("server spec must be an object");
    std::string type = spec.value("type", "");
    if (type == "sse") throw std::invalid_argument("the legacy SSE transport is not supported; use Streamable HTTP");
    if (spec.contains("url")) {
        if (!spec["url"].is_string()) throw std::invalid_argument("'url' must be a string");
        return std::make_shared<HttpUpstream>(name, spec["url"].get<std::string>(), string_map(spec, "headers"));
    }
    if (!spec.contains("command") || !spec["command"].is_string())
        throw std::invalid_argument("server spec needs 'command' (stdio) or 'url' (http)");
    ProcessSpec ps;
    ps.command = spec["command"];
    if (spec.contains("args")) {
        if (!spec["args"].is_array()) throw std::invalid_argument("'args' must be an array");
        for (auto& a : spec["args"]) ps.args.push_back(a.is_string() ? a.get<std::string>() : a.dump());
    }
    ps.env = string_map(spec, "env");
    ps.cwd = spec.value("cwd", "");
    return std::make_shared<StdioUpstream>(name, std::move(ps));
}

}  // namespace mcpp
