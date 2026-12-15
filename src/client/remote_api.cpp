// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#include "client/remote_api.hpp"

#include "common/url.hpp"

#include <httplib.h>

#include <memory>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace mcpp {

// Connections are kept open and reused: a new one costs a TLS handshake
// (and, on Windows, up to 2 s when "localhost" is tried over IPv6 first).
struct RemoteApi::Pool {
    std::mutex mu;
    std::vector<std::unique_ptr<httplib::Client>> idle;
};

namespace {

json parse_response(const httplib::Result& res, const std::string& what) {
    if (!res) {
        std::string err = httplib::to_string(res.error());
        if (err.find("hostname verification") != std::string::npos) {
            err += " (the host name in --server is not in the server certificate: on the server run "
                   "'mcp-proxy-gen-tls -k -n HOST', restart it and use the new server.crt)";
        } else if (err.find("certificate verification") != std::string::npos) {
            err += " (pass the server's server.crt with --ca-cert)";
        }
        throw std::runtime_error(what + ": " + err);
    }
    if (res->status == 401) throw HttpError(401, what + ": unauthorized (check the token)");
    json body = json::parse(res->body, nullptr, false);
    if (res->status != 200) {
        std::string msg = res->body.substr(0, 300);
        if (!body.is_discarded() && body.contains("error") && body["error"].is_object())
            msg = body["error"].value("message", msg);
        throw HttpError(res->status, what + ": HTTP " + std::to_string(res->status) + ": " + msg);
    }
    if (body.is_discarded()) throw std::runtime_error(what + ": invalid JSON in the response");
    return body;
}

}  // namespace

RemoteApi::RemoteApi(const std::string& url, std::string token, std::string ca_cert, bool insecure)
    : url_(url), token_(std::move(token)), ca_cert_(std::move(ca_cert)), insecure_(insecure) {
    SplitUrl u = split_url(url);
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
    if (u.https) throw std::invalid_argument("this build has no HTTPS support");
#endif
    origin_ = u.origin;
    base_path_ = u.path == "/" ? "" : u.path;
    pool_ = std::make_shared<Pool>();
}

namespace {

// Borrows an idle connection of the pool, or opens a new one; gives it back
// at the end unless the request failed.
class Borrowed {
public:
    Borrowed(const std::shared_ptr<void>& pool_keepalive, std::mutex& mu,
             std::vector<std::unique_ptr<httplib::Client>>& idle, const std::string& origin)
        : keep_(pool_keepalive), mu_(mu), idle_(idle) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!idle_.empty()) {
                cli_ = std::move(idle_.back());
                idle_.pop_back();
            }
        }
        if (!cli_) {
            cli_ = std::make_unique<httplib::Client>(origin);
            cli_->set_keep_alive(true);
        }
    }
    ~Borrowed() {
        if (!ok_ || !cli_) return;
        std::lock_guard<std::mutex> lk(mu_);
        if (idle_.size() < 8) idle_.push_back(std::move(cli_));
    }
    httplib::Client* get() { return cli_.get(); }
    void succeeded() { ok_ = true; }

private:
    std::shared_ptr<void> keep_;
    std::mutex& mu_;
    std::vector<std::unique_ptr<httplib::Client>>& idle_;
    std::unique_ptr<httplib::Client> cli_;
    bool ok_ = false;
};

}  // namespace

void RemoteApi::configure(void* client, int read_timeout_sec) const {
    auto* cli = static_cast<httplib::Client*>(client);
    cli->set_connection_timeout(std::chrono::seconds(5));
    cli->set_read_timeout(std::chrono::seconds(read_timeout_sec));
    cli->set_write_timeout(std::chrono::seconds(30));
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    if (!ca_cert_.empty()) cli->set_ca_cert_path(ca_cert_);
    cli->enable_server_certificate_verification(!insecure_);
#endif
}

json RemoteApi::get(const std::string& path, int timeout_sec) const {
    Borrowed cli(pool_, pool_->mu, pool_->idle, origin_);
    configure(cli.get(), timeout_sec);
    httplib::Headers h;
    if (!token_.empty()) h.emplace("Authorization", "Bearer " + token_);
    auto res = cli.get()->Get(join_path(base_path_, path), h);
    if (res) cli.succeeded();
    return parse_response(res, "GET " + path);
}

json RemoteApi::post(const std::string& path, const json& body, int timeout_sec) const {
    Borrowed cli(pool_, pool_->mu, pool_->idle, origin_);
    configure(cli.get(), timeout_sec);
    httplib::Headers h;
    if (!token_.empty()) h.emplace("Authorization", "Bearer " + token_);
    auto res = cli.get()->Post(join_path(base_path_, path), h, dump_safe(body), "application/json");
    if (res) cli.succeeded();
    return parse_response(res, "POST " + path);
}

json RemoteApi::catalog(int timeout_sec) const { return get("/v1/catalog", timeout_sec); }

uint64_t RemoteApi::wait_events(uint64_t since, int timeout_sec) const {
    json r = get("/v1/events?since=" + std::to_string(since) + "&timeout=" + std::to_string(timeout_sec),
                 timeout_sec + 15);
    return r.value("version", uint64_t{0});
}

json RemoteApi::call(const std::string& server, const std::string& method, const json& params,
                     int timeout_ms, bool send_timeout) const {
    json body{{"server", server}, {"method", method}, {"params", params}};
    if (send_timeout) body["timeout_ms"] = timeout_ms;
    json r = post("/v1/call", body, timeout_ms / 1000 + 15);
    if (r.contains("error")) throw RpcError::from_json(r["error"]);
    return r.contains("result") ? r["result"] : json::object();
}

json RemoteApi::upload(const std::string& remote_path, const std::string& data, bool overwrite,
                       const std::optional<std::string>& if_match) const {
    auto cli = std::make_unique<httplib::Client>(origin_);
    configure(cli.get(), 300);
    cli->set_write_timeout(std::chrono::seconds(300));
    httplib::Headers h;
    if (!token_.empty()) h.emplace("Authorization", "Bearer " + token_);
    std::string path = "/v1/upload?path=" + url_encode(remote_path) + "&overwrite=" + (overwrite ? "1" : "0");
    if (if_match) path += "&ifMatch=" + url_encode(if_match->empty() ? std::string("none") : *if_match);
    return parse_response(cli->Post(join_path(base_path_, path), h, data, "application/octet-stream"),
                          "upload");
}

RemoteApi::Download RemoteApi::download(const std::string& remote_path) const {
    auto cli = std::make_unique<httplib::Client>(origin_);
    configure(cli.get(), 300);
    httplib::Headers h;
    if (!token_.empty()) h.emplace("Authorization", "Bearer " + token_);
    auto res = cli->Get(join_path(base_path_, "/v1/download?path=" + url_encode(remote_path)), h);
    if (!res || res->status != 200) parse_response(res, "download");  // throws with the server's message
    if (!res || res->status != 200) throw std::runtime_error("download failed");
    Download d;
    d.data = std::move(res->body);
    d.server_path = res->get_header_value("X-Server-Path");
    d.relative_path = res->get_header_value("X-Relative-Path");
    d.sha256 = res->get_header_value("X-Content-SHA256");
    return d;
}

json RemoteApi::files(const std::string& remote_path, bool recursive) const {
    return get("/v1/files?path=" + url_encode(remote_path) + "&recursive=" + (recursive ? "1" : "0"), 60);
}

void RemoteApi::delete_file(const std::string& remote_path, const std::optional<std::string>& if_match) const {
    json body{{"path", remote_path}};
    if (if_match) body["ifMatch"] = *if_match;
    post("/v1/delete", body, 60);
}

json RemoteApi::describe(const std::vector<std::string>& paths) const {
    return post("/v1/files/describe", json{{"paths", paths}}, 120);
}

json RemoteApi::reload(const std::optional<std::string>& server, bool restart) const {
    json body{{"restart", restart}};
    if (server) body["server"] = *server;
    return post("/v1/reload", body, 60);
}

}  // namespace mcpp
