// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#include "client/proxy_client.hpp"

#include "common/crypto.hpp"
#include "common/log.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <thread>

namespace mcpp {

namespace {

constexpr const char* kUriScheme = "mcp-proxy://";
constexpr size_t kMaxNameLength = 64;  // what Claude and most hosts accept for tool names

std::string sanitize(const std::string& s) {
    std::string out = s;
    for (auto& c : out) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) c = '_';
    }
    return out;
}

std::string hash8(const std::string& s) {
    uint32_t h = 2166136261u;
    for (unsigned char c : s) {
        h ^= c;
        h *= 16777619u;
    }
    char buf[9];
    std::snprintf(buf, sizeof buf, "%08x", h);
    return buf;
}

json text_result(const std::string& text, bool is_error = false) {
    json r{{"content", json::array({{{"type", "text"}, {"text", text}}})}};
    if (is_error) r["isError"] = true;
    return r;
}

std::string prefixed(const std::string& server, const json& text) {
    std::string t = text.is_string() ? text.get<std::string>() : std::string();
    return "[" + server + "] " + t;
}

}  // namespace

ProxyClient::ProxyClient(RemoteApi api, ClientOptions options) : api_(std::move(api)), opt_(std::move(options)) {}

std::string ProxyClient::wrap_uri(const std::string& server, const std::string& uri) {
    return std::string(kUriScheme) + server + "/" + uri;
}

std::optional<std::pair<std::string, std::string>> ProxyClient::unwrap_uri(const std::string& uri) {
    const std::string scheme = kUriScheme;
    if (uri.rfind(scheme, 0) != 0) return std::nullopt;
    size_t slash = uri.find('/', scheme.size());
    if (slash == std::string::npos || slash == scheme.size()) return std::nullopt;
    return std::make_pair(uri.substr(scheme.size(), slash - scheme.size()), uri.substr(slash + 1));
}

std::string ProxyClient::local_name(const std::string& what) const {
    return sanitize(opt_.local_prefix + opt_.separator + what);
}

json ProxyClient::local_tool_defs() const {
    json tools = json::array();
    if (!opt_.local_tools) return tools;
    tools.push_back(
        {{"name", local_name("reload")},
         {"title", "Reload remote MCP servers"},
         {"description",
          "Reload the remote MCP servers behind the MCP proxy: the proxy server re-reads its configuration, "
          "re-fetches the tool/resource/prompt lists and reconnects failed servers, then this client refreshes "
          "its tools. Use it when remote MCP servers were added or updated. restart=true also restarts them."},
         {"inputSchema",
          {{"type", "object"},
           {"properties",
            {{"server", {{"type", "string"}, {"description", "Only this remote server (default: all of them)"}}},
             {"restart",
              {{"type", "boolean"}, {"description", "Restart the remote server process/connection (default: false)"}}}}}}},
         {"annotations", {{"readOnlyHint", false}, {"destructiveHint", false}, {"idempotentHint", true}}}});
    tools.push_back({{"name", local_name("status")},
                     {"title", "Remote MCP servers status"},
                     {"description", "List the remote MCP servers behind the MCP proxy with their state, transport "
                                     "and number of tools, resources and prompts."},
                     {"inputSchema", {{"type", "object"}, {"properties", json::object()}}},
                     {"annotations", {{"readOnlyHint", true}}}});
    tools.push_back(
        {{"name", local_name("upload")},
         {"title", "Upload a file to the MCP proxy server"},
         {"description",
          "Upload a file from this computer to the machine running the remote MCP servers, so that their tools "
          "can read it. Returns the absolute path of the file on the server: pass that path to the remote tools "
          "(local paths of this computer do not exist there). Files go to the shared folder of the server, the "
          "same for every client and replicated to the worker nodes that run the tools; remote_path may contain "
          "subdirectories. While a file is being written it is locked (a '.lock' file next to it)."},
         {"inputSchema",
          {{"type", "object"},
           {"properties",
            {{"local_path", {{"type", "string"}, {"description", "Path of the file on this computer"}}},
             {"remote_path",
              {{"type", "string"},
               {"description", "Relative destination path on the server, e.g. 'boards/main.dsn' (default: the "
                               "file name)"}}},
             {"overwrite",
              {{"type", "boolean"}, {"description", "Replace an existing file with the same name (default: false)"}}}}},
           {"required", json::array({"local_path"})}}},
         {"annotations", {{"readOnlyHint", false}, {"destructiveHint", false}, {"openWorldHint", true}}}});
    tools.push_back(
        {{"name", local_name("download")},
         {"title", "Download a file from the MCP proxy server"},
         {"description",
          "Download a file from the shared folder of the machine running the remote MCP servers (where "
          "proxy__upload stores files, reported as root) to this computer. To fetch the output of a remote tool, "
          "have the tool write it inside that folder first. remote_path is relative to the folder or an absolute "
          "server path inside it."},
         {"inputSchema",
          {{"type", "object"},
           {"properties",
            {{"remote_path",
              {{"type", "string"},
               {"description", "File on the server: relative to the shared folder, or an absolute path in it"}}},
             {"local_path",
              {{"type", "string"},
               {"description", "Destination on this computer: a file path, or an existing directory to keep the "
                               "file name"}}},
             {"overwrite",
              {{"type", "boolean"}, {"description", "Replace an existing local file (default: false)"}}}}},
           {"required", json::array({"remote_path", "local_path"})}}},
         {"annotations", {{"readOnlyHint", false}, {"destructiveHint", false}, {"openWorldHint", true}}}});
    tools.push_back(
        {{"name", local_name("files")},
         {"title", "List files on the MCP proxy server"},
         {"description",
          "List the files in the shared folder of the machine running the remote MCP servers (the same for every "
          "client): what was uploaded with proxy__upload and what remote tools wrote there. Gives the absolute "
          "folder path, and for each entry its relative path, type, size, modification time (UTC) and whether it "
          "is locked (open by another client or by the replication); the paths can be passed to proxy__download "
          "or, joined to the folder, to the remote tools."},
         {"inputSchema",
          {{"type", "object"},
           {"properties",
            {{"remote_path",
              {{"type", "string"},
               {"description", "Subdirectory to list, relative or absolute inside the shared folder "
                               "(default: all of it)"}}},
             {"recursive",
              {{"type", "boolean"}, {"description", "Include subdirectories' contents (default: true)"}}}}}}},
         {"annotations", {{"readOnlyHint", true}, {"openWorldHint", true}}}});
    tools.push_back(
        {{"name", local_name("nodes")},
         {"title", "Machines of the MCP proxy"},
         {"description",
          "List the machines that run the remote MCP servers: the proxy server and the worker nodes connected to "
          "it, with the benchmark of each (CPUs, free/total RAM, CPU and memory speed, score relative to the "
          "server = 100), how many calls each is running, and the processes each runs for every service."},
         {"inputSchema", {{"type", "object"}, {"properties", json::object()}}},
         {"annotations", {{"readOnlyHint", true}, {"openWorldHint", true}}}});
    return tools;
}

std::string ProxyClient::unique_name(const std::string& server, const std::string& name,
                                     std::set<std::string>& used) const {
    std::string full = server + opt_.separator + name;
    std::string s = sanitize(full);
    if (s.size() > kMaxNameLength) s = s.substr(0, kMaxNameLength - 9) + "_" + hash8(full);
    for (int n = 1; used.count(s); ++n) {
        std::string base = s.substr(0, std::min(s.size(), kMaxNameLength - 9));
        s = base + "_" + hash8(full + "#" + std::to_string(n));
    }
    used.insert(s);
    return s;
}

ProxyClient::Built ProxyClient::build(const json& catalog) const {
    Built b;
    std::set<std::string> used_tools, used_prompts;
    for (auto& t : local_tool_defs()) used_tools.insert(t["name"].get<std::string>());

    std::ostringstream instr;
    const json servers = catalog.contains("servers") && catalog["servers"].is_array() ? catalog["servers"] : json::array();
    for (const auto& s : servers) {
        if (!s.is_object() || !s.contains("name") || !s["name"].is_string()) continue;
        const std::string server = s["name"];
        auto list = [&](const char* key) { return s.contains(key) && s[key].is_array() ? s[key] : json::array(); };
        if (s.contains("requestTimeoutMs") && s["requestTimeoutMs"].is_number_integer())
            b.timeouts_ms[server] = s["requestTimeoutMs"].get<int>();

        for (const auto& t : list("tools")) {
            if (!t.is_object() || !t.contains("name") || !t["name"].is_string()) continue;
            json x = t;
            std::string exposed = unique_name(server, t["name"], used_tools);
            x["name"] = exposed;
            x["description"] = prefixed(server, t.value("description", json("")));
            if (t.contains("title") && t["title"].is_string()) x["title"] = prefixed(server, t["title"]);
            if (!x.contains("inputSchema")) x["inputSchema"] = {{"type", "object"}};
            b.tool_routes[exposed] = {server, t["name"]};
            b.tools.push_back(std::move(x));
        }
        for (const auto& r : list("resources")) {
            if (!r.is_object() || !r.contains("uri") || !r["uri"].is_string()) continue;
            json x = r;
            x["uri"] = wrap_uri(server, r["uri"]);
            x["name"] = server + opt_.separator + r.value("name", r["uri"].get<std::string>());
            if (r.contains("description")) x["description"] = prefixed(server, r["description"]);
            b.resources.push_back(std::move(x));
        }
        for (const auto& r : list("resourceTemplates")) {
            if (!r.is_object() || !r.contains("uriTemplate") || !r["uriTemplate"].is_string()) continue;
            json x = r;
            x["uriTemplate"] = wrap_uri(server, r["uriTemplate"]);
            x["name"] = server + opt_.separator + r.value("name", std::string("template"));
            if (r.contains("description")) x["description"] = prefixed(server, r["description"]);
            b.templates.push_back(std::move(x));
        }
        for (const auto& p : list("prompts")) {
            if (!p.is_object() || !p.contains("name") || !p["name"].is_string()) continue;
            json x = p;
            std::string exposed = unique_name(server, p["name"], used_prompts);
            x["name"] = exposed;
            if (p.contains("description")) x["description"] = prefixed(server, p["description"]);
            if (p.contains("title") && p["title"].is_string()) x["title"] = prefixed(server, p["title"]);
            b.prompt_routes[exposed] = {server, p["name"]};
            b.prompts.push_back(std::move(x));
        }
        std::string si = s.value("instructions", std::string());
        if (!si.empty()) instr << "\n\n## " << server << " (tools prefixed " << server << opt_.separator << ")\n" << si;
    }
    b.instructions = instr.str();
    return b;
}

bool ProxyClient::refresh_catalog() {
    std::lock_guard<std::mutex> rl(refresh_mu_);
    json cat;
    try {
        cat = api_.catalog();
    } catch (const std::exception& e) {
        log::warn("cannot fetch the catalog: ", e.what());
        return false;
    }
    Built b = build(cat);
    bool tools_changed, resources_changed, prompts_changed;
    {
        std::lock_guard<std::mutex> lk(cat_mu_);
        tools_changed = !have_catalog_ || b.tools != built_.tools;
        resources_changed = !have_catalog_ || b.resources != built_.resources || b.templates != built_.templates;
        prompts_changed = !have_catalog_ || b.prompts != built_.prompts;
        built_ = std::move(b);
        raw_catalog_ = cat;
        version_ = cat.value("version", uint64_t{0});
        have_catalog_ = true;
        log::debug("catalog version ", version_, ": ", built_.tools.size(), " tools");
    }
    if (initialized_) {
        if (tools_changed) send(make_notification("notifications/tools/list_changed"));
        if (resources_changed) send(make_notification("notifications/resources/list_changed"));
        if (prompts_changed) send(make_notification("notifications/prompts/list_changed"));
    }
    if (tools_changed || resources_changed || prompts_changed) log::info("remote catalog updated");
    return true;
}

std::optional<ProxyClient::Route> ProxyClient::find_route(bool tool, const std::string& name) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        {
            std::lock_guard<std::mutex> lk(cat_mu_);
            const auto& routes = tool ? built_.tool_routes : built_.prompt_routes;
            auto it = routes.find(name);
            if (it != routes.end()) return it->second;
        }
        if (attempt == 0 && !refresh_catalog()) break;  // maybe the list changed in the meantime
    }
    return std::nullopt;
}

void ProxyClient::watcher_loop() {
    uint64_t seen = 0;
    bool connected = true;
    int backoff = 1;
    while (!stop_) {
        try {
            uint64_t v = api_.wait_events(seen, opt_.poll_timeout_sec);
            if (!connected) log::info("proxy server reachable again");
            connected = true;
            backoff = 1;
            if (v != seen) {
                if (refresh_catalog()) {
                    std::lock_guard<std::mutex> lk(cat_mu_);
                    seen = version_;
                } else {
                    std::this_thread::sleep_for(std::chrono::seconds(2));
                }
            }
        } catch (const std::exception& e) {
            if (connected) log::warn("proxy server unreachable: ", e.what());
            connected = false;
            std::this_thread::sleep_for(std::chrono::seconds(backoff));
            backoff = std::min(backoff * 2, 30);
        }
    }
}

void ProxyClient::send(const json& msg) {
    std::string line = dump_safe(msg);
    line.push_back('\n');
    std::lock_guard<std::mutex> lk(out_mu_);
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fflush(stdout);
}

int ProxyClient::run() {
    log::info("mcp-proxy-client ", MCP_PROXY_VERSION, " -> ", api_.url());
    refresh_catalog();
    std::thread([this] { watcher_loop(); }).detach();

    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        json msg = json::parse(line, nullptr, false);
        if (msg.is_discarded()) {
            send(make_error(nullptr, RpcError(rpc::ParseError, "parse error")));
            continue;
        }
        if (msg.is_array()) {
            for (const auto& m : msg) handle_message(m);
        } else {
            handle_message(msg);
        }
    }
    stop_ = true;
    std::unique_lock<std::mutex> lk(inflight_mu_);
    inflight_cv_.wait_for(lk, std::chrono::seconds(5), [&] { return inflight_ == 0; });
    return 0;
}

void ProxyClient::handle_message(const json& msg) {
    if (!msg.is_object() || !msg.contains("method") || !msg["method"].is_string()) return;  // responses: ignored
    std::string method = msg["method"];
    json params = msg.contains("params") && msg["params"].is_object() ? msg["params"] : json::object();
    if (!msg.contains("id")) {
        if (method == "notifications/initialized") initialized_ = true;
        return;
    }
    json id = msg["id"];
    bool slow = method == "tools/call" || method == "resources/read" || method == "prompts/get" ||
                method == "completion/complete";
    if (!slow) {
        respond(id, method, params);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(inflight_mu_);
        ++inflight_;
    }
    std::thread([this, id, method, params] {
        respond(id, method, params);
        std::lock_guard<std::mutex> lk(inflight_mu_);
        --inflight_;
        inflight_cv_.notify_all();
    }).detach();
}

void ProxyClient::respond(const json& id, const std::string& method, const json& params) {
    try {
        send(make_result(id, dispatch(method, params)));
    } catch (const RpcError& e) {
        send(make_error(id, e));
    } catch (const std::exception& e) {
        send(make_error(id, RpcError(rpc::InternalError, e.what())));
    }
}

json ProxyClient::dispatch(const std::string& method, const json& params) {
    if (method == "initialize") return do_initialize(params);
    if (method == "ping") return json::object();
    if (method == "tools/list") {
        json tools = local_tool_defs();
        std::lock_guard<std::mutex> lk(cat_mu_);
        for (const auto& t : built_.tools) tools.push_back(t);
        return {{"tools", tools}};
    }
    if (method == "tools/call") return do_tools_call(params);
    if (method == "resources/list") {
        std::lock_guard<std::mutex> lk(cat_mu_);
        return {{"resources", built_.resources}};
    }
    if (method == "resources/templates/list") {
        std::lock_guard<std::mutex> lk(cat_mu_);
        return {{"resourceTemplates", built_.templates}};
    }
    if (method == "resources/read") return do_resources_read(params);
    if (method == "prompts/list") {
        std::lock_guard<std::mutex> lk(cat_mu_);
        return {{"prompts", built_.prompts}};
    }
    if (method == "prompts/get") return do_prompts_get(params);
    if (method == "completion/complete") return do_complete(params);
    if (method == "logging/setLevel") return json::object();
    throw RpcError(rpc::MethodNotFound, "method not found: " + method);
}

json ProxyClient::do_initialize(const json& params) {
    std::string requested = params.value("protocolVersion", latest_protocol_version());
    std::string version = latest_protocol_version();
    for (const auto& v : supported_protocol_versions())
        if (v == requested) version = v;

    bool have;
    {
        std::lock_guard<std::mutex> lk(cat_mu_);
        have = have_catalog_;
    }
    if (!have) refresh_catalog();

    std::string instructions =
        "Tools, resources and prompts of remote MCP servers reached through mcp-proxy-server (" + api_.url() +
        "). Names are prefixed with the remote server name and '" + opt_.separator + "'.";
    if (opt_.local_tools)
        instructions += " Call " + local_name("reload") + " after remote servers have been added or updated.";
    {
        std::lock_guard<std::mutex> lk(cat_mu_);
        instructions += built_.instructions;
    }
    return {{"protocolVersion", version},
            {"capabilities",
             {{"tools", {{"listChanged", true}}},
              {"resources", {{"listChanged", true}, {"subscribe", false}}},
              {"prompts", {{"listChanged", true}}}}},
            {"serverInfo", {{"name", "mcp-proxy-client"}, {"version", MCP_PROXY_VERSION}}},
            {"instructions", instructions}};
}

json ProxyClient::forward(const std::string& server, const std::string& method, const json& params) {
    if (opt_.call_timeout_ms > 0) return api_.call(server, method, params, opt_.call_timeout_ms);
    int wait_ms = 120000;  // servers older than requestTimeoutMs use their global timeout, 120000 by default
    {
        std::lock_guard<std::mutex> lk(cat_mu_);
        auto it = built_.timeouts_ms.find(server);
        if (it != built_.timeouts_ms.end() && it->second > 0) wait_ms = it->second;
    }
    return api_.call(server, method, params, wait_ms, /*send_timeout=*/false);
}

json ProxyClient::do_tools_call(const json& params) {
    std::string name = params.value("name", std::string());
    json args = params.contains("arguments") && params["arguments"].is_object() ? params["arguments"] : json::object();
    if (opt_.local_tools && name == local_name("reload")) return tool_reload(args);
    if (opt_.local_tools && name == local_name("status")) return tool_status();
    if (opt_.local_tools && name == local_name("upload")) return tool_upload(args);
    if (opt_.local_tools && name == local_name("download")) return tool_download(args);
    if (opt_.local_tools && name == local_name("files")) return tool_files(args);
    if (opt_.local_tools && name == local_name("nodes")) return tool_nodes();

    auto route = find_route(true, name);
    if (!route) throw RpcError(rpc::InvalidParams, "unknown tool: " + name);
    json p = params;
    p["name"] = route->name;
    try {
        return forward(route->server, "tools/call", p);
    } catch (const RpcError& e) {
        if (e.code() == rpc::ServerUnavailable || e.code() == rpc::Timeout) return text_result(e.what(), true);
        throw;
    } catch (const std::exception& e) {
        return text_result(std::string("mcp-proxy: ") + e.what(), true);
    }
}

json ProxyClient::do_resources_read(const json& params) {
    std::string uri = params.value("uri", std::string());
    auto target = unwrap_uri(uri);
    if (!target) throw RpcError(rpc::InvalidParams, "not a proxied resource URI: " + uri);
    json p = params;
    p["uri"] = target->second;
    json r;
    try {
        r = forward(target->first, "resources/read", p);
    } catch (const RpcError&) {
        throw;
    } catch (const std::exception& e) {
        throw RpcError(rpc::ServerUnavailable, e.what());
    }
    if (r.contains("contents") && r["contents"].is_array()) {
        for (auto& c : r["contents"]) {
            if (c.is_object() && c.contains("uri") && c["uri"].is_string()) c["uri"] = wrap_uri(target->first, c["uri"]);
        }
    }
    return r;
}

json ProxyClient::do_prompts_get(const json& params) {
    std::string name = params.value("name", std::string());
    auto route = find_route(false, name);
    if (!route) throw RpcError(rpc::InvalidParams, "unknown prompt: " + name);
    json p = params;
    p["name"] = route->name;
    try {
        return forward(route->server, "prompts/get", p);
    } catch (const RpcError&) {
        throw;
    } catch (const std::exception& e) {
        throw RpcError(rpc::ServerUnavailable, e.what());
    }
}

json ProxyClient::do_complete(const json& params) {
    json p = params;
    const json ref = params.value("ref", json::object());
    std::string type = ref.value("type", std::string());
    std::string server;
    if (type == "ref/prompt") {
        auto route = find_route(false, ref.value("name", std::string()));
        if (!route) throw RpcError(rpc::InvalidParams, "unknown prompt");
        server = route->server;
        p["ref"]["name"] = route->name;
    } else if (type == "ref/resource") {
        auto target = unwrap_uri(ref.value("uri", std::string()));
        if (!target) throw RpcError(rpc::InvalidParams, "not a proxied resource URI");
        server = target->first;
        p["ref"]["uri"] = target->second;
    } else {
        throw RpcError(rpc::InvalidParams, "unsupported completion reference");
    }
    try {
        return forward(server, "completion/complete", p);
    } catch (const RpcError&) {
        throw;
    } catch (const std::exception& e) {
        throw RpcError(rpc::ServerUnavailable, e.what());
    }
}

json ProxyClient::tool_status() {
    json cat;
    try {
        cat = api_.catalog();
    } catch (const std::exception& e) {
        return text_result(std::string("proxy server unreachable: ") + e.what(), true);
    }
    std::ostringstream os;
    os << "mcp-proxy-server " << api_.url() << " (catalog version " << cat.value("version", 0) << ")\n";
    for (const auto& s : cat.value("servers", json::array())) {
        os << "- " << s.value("name", "?") << ": " << s.value("status", "?") << " [" << s.value("transport", "")
           << "] " << s.value("tools", json::array()).size() << " tools, "
           << s.value("resources", json::array()).size() << " resources, " << s.value("prompts", json::array()).size()
           << " prompts";
        std::string err = s.value("error", std::string());
        if (!err.empty()) os << " - " << err;
        if (s.contains("pool") && s["pool"].is_object()) {
            const json& p = s["pool"];
            os << " - pool: " << p.value("ready", 0) << "/" << p.value("instances", 0) << " local process(es)";
            if (p.contains("workers") && p["workers"].is_array() && !p["workers"].empty())
                os << " + " << p["workers"].size() << " worker node(s)";
            os << ", slots " << (p.contains("slots") ? p["slots"].dump() : std::string("?")) << ", busy "
               << p.value("busy", 0) << ", queued " << p.value("queued", 0);
        }
        os << "\n";
    }
    return text_result(os.str());
}

namespace {

void describe_bench(std::ostream& os, const json& b) {
    os << b.value("cpus", 0) << " CPUs";
    std::string model = b.value("cpuModel", std::string());
    if (!model.empty()) os << " (" << model << ")";
    os << ", RAM " << b.value("ramAvailableMB", 0) << "/" << b.value("ramTotalMB", 0) << " MB free, CPU "
       << b.value("cpuSingleMBps", 0.0) << " MB/s single / " << b.value("cpuMultiMBps", 0.0)
       << " MB/s all cores, memory " << b.value("memGBps", 0.0) << " GB/s";
}

}  // namespace

json ProxyClient::tool_nodes() {
    json n;
    try {
        n = api_.nodes();
    } catch (const std::exception& e) {
        return text_result(std::string("cannot read the nodes: ") + e.what(), true);
    }
    std::ostringstream os;
    const json server = n.value("server", json::object());
    os << "server " << server.value("name", std::string("?")) << ": ";
    describe_bench(os, server.value("benchmark", json::object()));
    os << (server.value("benchmarked", false) ? ", score 100" : ", not benchmarked") << ", busy "
       << server.value("busy", 0) << "\n";
    const json server_services = server.value("services", json::object());
    for (auto& [name, sv] : server_services.items()) {
        os << "  " << name << ": " << sv.value("ready", 0) << "/" << sv.value("instances", 0) << " process(es), busy "
           << sv.value("busy", 0) << ", calls " << sv.value("calls", 0) << ", queued " << sv.value("queued", 0) << "\n";
    }
    const json workers = n.value("workers", json::array());
    if (workers.empty()) {
        os << (n.value("workersAllowed", false) ? "no worker nodes connected\n"
                                                : "worker nodes are off on this server (workers.allowed_clients)\n");
    }
    for (const auto& w : workers) {
        os << "worker " << w.value("name", std::string("?")) << " (client " << w.value("client", std::string("?"))
           << ", " << w.value("address", std::string("?")) << "): ";
        describe_bench(os, w.value("benchmark", json::object()));
        os << ", score " << (w.contains("score") && w["score"].is_number() ? w["score"].dump() : std::string("?"))
           << ", busy " << w.value("busy", 0) << ", done " << w.value("completed", 0) << ", failed "
           << w.value("failed", 0) << "\n";
        const json services = w.value("services", json::object());
        for (auto& [name, sv] : services.items()) {
            os << "  " << name << ": " << sv.value("status", std::string("?")) << ", " << sv.value("instances", 0)
               << " process(es), " << sv.value("capacity", 0) << " slots, busy " << sv.value("busy", 0);
            std::string err = sv.value("error", std::string());
            if (!err.empty()) os << " - " << err;
            os << "\n";
        }
    }
    json result = text_result(os.str());
    result["structuredContent"] = n;
    return result;
}

json ProxyClient::tool_upload(const json& args) {
    namespace fs = std::filesystem;
    if (!args.contains("local_path") || !args["local_path"].is_string() ||
        args["local_path"].get<std::string>().empty())
        return text_result("local_path is required", true);
    const std::string local = args["local_path"];
    fs::path lp = fs::u8path(local);
    std::error_code ec;
    if (!fs::is_regular_file(lp, ec)) return text_result("not a file on this computer: " + local, true);
    std::string remote = args.contains("remote_path") && args["remote_path"].is_string()
                             ? args["remote_path"].get<std::string>()
                             : std::string();
    if (remote.empty()) remote = lp.filename().u8string();
    bool overwrite = args.contains("overwrite") && args["overwrite"].is_boolean() && args["overwrite"].get<bool>();

    std::ifstream in(lp, std::ios::binary);
    if (!in) return text_result("cannot read " + local, true);
    std::ostringstream buf;
    buf << in.rdbuf();
    std::string data = buf.str();

    json r;
    try {
        r = api_.upload(remote, data, overwrite);
    } catch (const std::exception& e) {
        return text_result(std::string("upload failed: ") + e.what(), true);
    }
    std::ostringstream os;
    os << "Uploaded " << local << " (" << r.value("size", uint64_t{0}) << " bytes, sha256 "
       << r.value("sha256", std::string()) << ").\nPath on the server: " << r.value("path", std::string())
       << "\nUse this path in the tools of the remote MCP servers. Files they write in the shared folder "
       << r.value("root", std::string()) << " can be fetched with " << local_name("download") << ".";
    json result = text_result(os.str());
    result["structuredContent"] = r;
    return result;
}

json ProxyClient::tool_download(const json& args) {
    namespace fs = std::filesystem;
    auto str = [&](const char* k) {
        return args.contains(k) && args[k].is_string() ? args[k].get<std::string>() : std::string();
    };
    const std::string remote = str("remote_path");
    const std::string local = str("local_path");
    if (remote.empty() || local.empty()) return text_result("remote_path and local_path are required", true);
    bool overwrite = args.contains("overwrite") && args["overwrite"].is_boolean() && args["overwrite"].get<bool>();

    std::error_code ec;
    fs::path target = fs::u8path(local);
    if (fs::is_directory(target, ec)) {
        std::string name = remote;
        size_t slash = name.find_last_of("/\\");
        if (slash != std::string::npos) name = name.substr(slash + 1);
        if (name.empty()) return text_result("remote_path has no file name", true);
        target /= fs::u8path(name);
    }
    if (fs::exists(target, ec) && !overwrite)
        return text_result(target.u8string() + " already exists on this computer (set overwrite)", true);

    RemoteApi::Download d;
    try {
        d = api_.download(remote);
    } catch (const std::exception& e) {
        return text_result(std::string("download failed: ") + e.what(), true);
    }
    auto digest = sha256(d.data);
    std::string got = to_hex(std::string(reinterpret_cast<const char*>(digest.data()), digest.size()));
    if (!d.sha256.empty() && d.sha256 != got) return text_result("download corrupted: sha256 mismatch", true);

    if (target.has_parent_path()) fs::create_directories(target.parent_path(), ec);
    fs::path tmp = target;
    tmp += ".download-tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out.write(d.data.data(), static_cast<std::streamsize>(d.data.size()));
        out.close();
        if (!out) {
            fs::remove(tmp, ec);
            return text_result("cannot write " + tmp.u8string(), true);
        }
    }
    if (overwrite) fs::remove(target, ec);
    fs::rename(tmp, target, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return text_result("cannot write " + target.u8string() + ": " + ec.message(), true);
    }
    std::string saved = fs::absolute(target, ec).lexically_normal().u8string();
    json info{{"localPath", saved}, {"serverPath", d.server_path}, {"size", d.data.size()}, {"sha256", got}};
    json result = text_result("Downloaded " + d.server_path + " (" + std::to_string(d.data.size()) +
                              " bytes, sha256 " + got + ") to " + saved + ".");
    result["structuredContent"] = info;
    return result;
}

json ProxyClient::tool_files(const json& args) {
    std::string remote = args.contains("remote_path") && args["remote_path"].is_string()
                             ? args["remote_path"].get<std::string>()
                             : std::string();
    bool recursive = !(args.contains("recursive") && args["recursive"].is_boolean() && !args["recursive"].get<bool>());
    json r;
    try {
        r = api_.files(remote, recursive);
    } catch (const std::exception& e) {
        return text_result(std::string("cannot list the files: ") + e.what(), true);
    }
    const json& entries = r.contains("entries") ? r["entries"] : json::array();
    std::ostringstream os;
    std::string dir = r.value("root", std::string());
    std::string sub = r.value("path", std::string());
    if (!sub.empty() && sub != ".") dir += "/" + sub;
    os << "Directory on the server: " << dir << "\n";
    if (entries.empty()) {
        os << "(empty)";
    } else {
        for (const auto& e : entries) {
            bool is_dir = e.value("type", std::string()) == "directory";
            os << (is_dir ? "[dir]  " : "       ") << e.value("path", std::string());
            if (is_dir) os << "/";
            else os << "  " << e.value("size", uint64_t{0}) << " bytes";
            std::string m = e.value("modified", std::string());
            if (!m.empty()) os << "  " << m;
            if (e.value("locked", false)) os << "  [locked]";
            os << "\n";
        }
        if (r.value("truncated", false)) os << "(list truncated)\n";
    }
    json result = text_result(os.str());
    result["structuredContent"] = r;
    return result;
}

json ProxyClient::tool_reload(const json& args) {
    std::optional<std::string> server;
    if (args.contains("server") && args["server"].is_string() && !args["server"].get<std::string>().empty())
        server = args["server"].get<std::string>();
    bool restart = args.contains("restart") && args["restart"].is_boolean() && args["restart"].get<bool>();
    try {
        api_.reload(server, restart);
    } catch (const std::exception& e) {
        return text_result(std::string("reload failed: ") + e.what(), true);
    }
    // Give the remote servers a moment to (re)connect and list their tools.
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    while (std::chrono::steady_clock::now() < deadline) {
        bool busy = false;
        try {
            for (const auto& s : api_.catalog().value("servers", json::array())) {
                if (server && s.value("name", "") != *server) continue;
                if (s.value("status", "") == "connecting") busy = true;
            }
        } catch (const std::exception&) {
            break;
        }
        if (!busy) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }
    refresh_catalog();
    json status = tool_status();
    status["content"][0]["text"] = "Reload done" + std::string(restart ? " (restart)" : "") + ".\n" +
                                   status["content"][0]["text"].get<std::string>();
    return status;
}

}  // namespace mcpp
