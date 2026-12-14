// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#include "client/file_sync.hpp"

#include "common/log.hpp"

#include <stdexcept>

namespace mcpp {

namespace {

constexpr std::chrono::milliseconds kLockWait{30000};
constexpr std::chrono::seconds kLockStale{600};

std::string generic(const std::string& p) { return fs::u8path(p).generic_u8string(); }

bool is_sep(char c) { return c == '/' || c == '\\'; }

// Characters that end a path inside a longer string ("--in=/x/y.dsn,...").
bool ends_path(char c) {
    return c == '"' || c == '\'' || c == '\n' || c == '\r' || c == '\t' || c == ',' || c == ';' || c == '|' ||
           c == '<' || c == '>';
}

// Applies `fn` to every string of a JSON value, in place.
template <typename Fn>
void each_string(json& v, Fn&& fn) {
    if (v.is_string()) {
        fn(v.get_ref<std::string&>());
    } else if (v.is_array() || v.is_object()) {
        for (auto& x : v) each_string(x, fn);
    }
}

template <typename Fn>
void each_string(const json& v, Fn&& fn) {
    if (v.is_string()) {
        fn(v.get_ref<const std::string&>());
    } else if (v.is_array() || v.is_object()) {
        for (const auto& x : v) each_string(x, fn);
    }
}

}  // namespace

FileReplica::FileReplica(const RemoteApi& api, std::string owner, std::string server_root, std::string root_id,
                         std::string local_dir)
    : api_(api), owner_(std::move(owner)), server_root_(std::move(server_root)) {
    std::error_code ec;
    fs::path local = fs::u8path(local_dir);
    fs::create_directories(local, ec);
    if (!fs::is_directory(local, ec)) throw std::runtime_error("cannot create the files folder " + local_dir);
    local_root_ = fs::canonical(local, ec).u8string();
    std::string id;
    read_whole_file(local / kRootMarker, id);
    while (!id.empty() && (id.back() == '\n' || id.back() == '\r' || id.back() == ' ')) id.pop_back();
    shared_ = !root_id.empty() && id == root_id;
}

std::vector<std::string> FileReplica::referenced(const json& v) const {
    std::set<std::string> out;
    std::vector<std::string> forms{server_root_};
    if (generic(server_root_) != server_root_) forms.push_back(generic(server_root_));
    each_string(v, [&](const std::string& s) {
        for (const auto& root : forms) {
            for (size_t pos = s.find(root); pos != std::string::npos; pos = s.find(root, pos + 1)) {
                size_t after = pos + root.size();
                if (after < s.size() && !is_sep(s[after])) continue;  // "/srv/mcp/files2"
                size_t start = after;
                while (start < s.size() && is_sep(s[start])) ++start;
                size_t end = start;
                while (end < s.size() && !ends_path(s[end])) ++end;
                std::string rest = s.substr(start, end - start);
                for (auto& c : rest)
                    if (c == '\\') c = '/';
                // Trailing separators, and words after a space when the whole does not parse.
                for (;;) {
                    while (!rest.empty() && (rest.back() == '/' || rest.back() == ' ')) rest.pop_back();
                    if (rest.empty()) break;
                    if (auto rel = safe_relative_path(rest)) {
                        out.insert(*rel);
                        break;
                    }
                    size_t space = rest.find_last_of(' ');
                    if (space == std::string::npos) break;
                    rest.resize(space);
                }
            }
        }
    });
    return {out.begin(), out.end()};
}

void FileReplica::rewrite(json& v, const std::vector<std::pair<std::string, std::string>>& map) const {
    each_string(v, [&](std::string& s) {
        for (const auto& [from, to] : map) {
            if (from.empty() || from == to) continue;
            for (size_t pos = s.find(from); pos != std::string::npos; pos = s.find(from, pos)) {
                size_t after = pos + from.size();
                if (after < s.size() && !is_sep(s[after])) {
                    pos = after;
                    continue;
                }
                s.replace(pos, from.size(), to);
                pos += to.size();
            }
        }
    });
}

std::string FileReplica::local_sha(const std::string& rel, const fs::path& p) {
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) return {};
    uint64_t size = fs::file_size(p, ec);
    auto mtime = fs::last_write_time(p, ec);
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = cache_.find(rel);
        if (it != cache_.end() && it->second.size == size && it->second.mtime == mtime) return it->second.sha;
    }
    uint64_t read_size = 0;
    std::string sha = sha256_file(p, &read_size);
    if (sha.empty()) return sha;
    std::lock_guard<std::mutex> lk(mu_);
    cache_[rel] = Cached{read_size, mtime, sha};
    return sha;
}

std::map<std::string, std::string> FileReplica::snapshot(const Session& s) {
    std::map<std::string, std::string> out;
    fs::path root = fs::u8path(local_root_);
    auto add = [&](const fs::path& p) {
        std::error_code ec;
        if (is_internal_name(p.filename().u8string()) || !fs::is_regular_file(p, ec)) return;
        std::string rel = p.lexically_relative(root).generic_u8string();
        if (!safe_relative_path(rel)) return;
        std::string sha = local_sha(rel, p);
        if (!sha.empty()) out[rel] = sha;
    };
    for (const auto& rel : s.files) add(root / fs::u8path(rel));
    for (const auto& rel : s.dirs) {
        std::error_code ec;
        for (fs::recursive_directory_iterator it(root / fs::u8path(rel), fs::directory_options::skip_permission_denied, ec),
             end;
             !ec && it != end && out.size() < 5000; it.increment(ec))
            add(it->path());
    }
    for (const auto& rel : s.flat) {
        std::error_code ec;
        fs::path dir = rel.empty() ? root : root / fs::u8path(rel);
        for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end && out.size() < 5000; it.increment(ec))
            add(it->path());
    }
    return out;
}

FileReplica::Session FileReplica::prepare(json& params) {
    Session s;
    if (shared_) return s;  // the tools see the server's folder itself
    std::vector<std::string> refs = referenced(params);
    if (refs.empty()) return s;

    fs::path root = fs::u8path(local_root_);
    json d = api_.describe(refs);
    std::set<std::string> server_files, server_dirs;
    for (const auto& dir : d.value("directories", json::array()))
        if (dir.is_string()) server_dirs.insert(dir.get<std::string>());

    for (const auto& f : d.value("files", json::array())) {
        std::string rel = f.value("path", std::string());
        std::string sha = f.value("sha256", std::string());
        if (!safe_relative_path(rel) || sha.empty()) continue;
        server_files.insert(rel);
        fs::path lp = root / fs::u8path(rel);
        if (local_sha(rel, lp) == sha) continue;
        try {
            RemoteApi::Download dl = api_.download(rel);
            if (!dl.sha256.empty() && sha256_hex(dl.data) != dl.sha256) {
                log::warn("[files] ", rel, ": corrupted download, not replicated");
                continue;
            }
            auto lock = FileLock::acquire(lp, owner_, "replicate", kLockWait, kLockStale);
            if (!lock) {
                log::warn("[files] ", rel, " is locked here: not replicated");
                continue;
            }
            std::string err;
            if (!write_file_atomic(lp, dl.data, &err)) {
                log::warn("[files] ", err);
                continue;
            }
            ++s.fetched;
            log::debug("[files] fetched ", rel, " (", dl.data.size(), " bytes)");
        } catch (const std::exception& e) {
            log::warn("[files] cannot fetch ", rel, ": ", e.what());
        }
    }
    // Copies of files the server no longer has.
    auto drop = [&](const fs::path& lp, const std::string& rel) {
        auto lock = FileLock::acquire(lp, owner_, "delete", kLockWait, kLockStale);
        if (!lock) return;
        std::error_code ec;
        if (fs::remove(lp, ec)) log::debug("[files] removed stale copy ", rel);
    };
    for (const auto& m : d.value("missing", json::array())) {
        if (!m.is_string()) continue;
        std::error_code ec;
        fs::path lp = root / fs::u8path(m.get<std::string>());
        if (fs::is_regular_file(lp, ec)) drop(lp, m.get<std::string>());
    }
    if (!d.value("truncated", false)) {
        for (const auto& dir : server_dirs) {
            std::error_code ec;
            std::vector<std::pair<fs::path, std::string>> stale;
            for (fs::recursive_directory_iterator it(root / fs::u8path(dir), fs::directory_options::skip_permission_denied,
                                                     ec),
                 end;
                 !ec && it != end; it.increment(ec)) {
                std::error_code ec2;
                if (is_internal_name(it->path().filename().u8string()) || !fs::is_regular_file(it->path(), ec2))
                    continue;
                std::string rel = it->path().lexically_relative(root).generic_u8string();
                if (!server_files.count(rel)) stale.emplace_back(it->path(), rel);
            }
            for (auto& [p, rel] : stale) drop(p, rel);
        }
    }

    // What to compare after the call: the named files and the folders
    // holding them, the named folders with their subfolders.
    for (const auto& rel : refs) {
        std::error_code ec;
        if (server_dirs.count(rel) || fs::is_directory(root / fs::u8path(rel), ec)) {
            s.dirs.insert(rel);
        } else {
            s.files.insert(rel);
            size_t slash = rel.find_last_of('/');
            s.flat.insert(slash == std::string::npos ? std::string() : rel.substr(0, slash));
        }
    }
    s.before = snapshot(s);
    if (s.fetched) log::info("[files] fetched ", s.fetched, " file(s) from the server");

    rewrite(params, {{server_root_, local_root_}, {generic(server_root_), generic(local_root_)}});
    return s;
}

void FileReplica::finish(Session& s, json& result) {
    if (shared_) return;
    rewrite(result, {{local_root_, server_root_}, {generic(local_root_), generic(server_root_)}});
    if (s.files.empty() && s.dirs.empty()) return;

    fs::path root = fs::u8path(local_root_);
    std::map<std::string, std::string> after = snapshot(s);
    size_t sent = 0, deleted = 0;
    for (const auto& [rel, sha] : after) {
        auto b = s.before.find(rel);
        if (b != s.before.end() && b->second == sha) continue;
        fs::path lp = root / fs::u8path(rel);
        std::string data;
        {
            auto lock = FileLock::acquire(lp, owner_, "read", kLockWait, kLockStale);
            if (!lock || !read_whole_file(lp, data)) {
                log::warn("[files] cannot read ", rel, ": not sent back");
                continue;
            }
        }
        try {
            api_.upload(rel, data, false, b == s.before.end() ? std::string() : b->second);
            ++sent;
            log::debug("[files] sent back ", rel, " (", data.size(), " bytes)");
        } catch (const HttpError& e) {
            log::warn("[files] ", rel, " not sent back: ", e.what());
        } catch (const std::exception& e) {
            log::warn("[files] cannot send back ", rel, ": ", e.what());
        }
    }
    for (const auto& [rel, sha] : s.before) {
        if (after.count(rel)) continue;
        try {
            api_.delete_file(rel, sha);
            ++deleted;
        } catch (const HttpError& e) {
            if (e.status != 404) log::warn("[files] deletion of ", rel, " not sent: ", e.what());
        } catch (const std::exception& e) {
            log::warn("[files] cannot delete ", rel, " on the server: ", e.what());
        }
    }
    if (sent || deleted) log::info("[files] sent back ", sent, " file(s), deleted ", deleted, " on the server");
}

}  // namespace mcpp
