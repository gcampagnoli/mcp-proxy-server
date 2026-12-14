// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#include "server/file_store.hpp"

#include "common/log.hpp"

#include <cstdio>
#include <random>
#include <set>
#include <stdexcept>

namespace mcpp {

namespace {
constexpr size_t kMaxFiles = 5000;
}

FileStore::FileStore(std::string root, std::chrono::seconds lock_stale)
    : root_(std::move(root)), lock_stale_(lock_stale) {}

void FileStore::start() {
    std::error_code ec;
    fs::path r = fs::u8path(root_);
    fs::create_directories(r, ec);
    if (!fs::is_directory(r, ec)) throw std::runtime_error("cannot create upload_dir " + root_);
    root_ = fs::canonical(r, ec).u8string();
    // Marker: a worker that finds the same id in its folder is using this
    // very folder (same machine or shared mount) and copies nothing.
    fs::path marker = fs::u8path(root_) / kRootMarker;
    std::string id;
    read_whole_file(marker, id);
    while (!id.empty() && (id.back() == '\n' || id.back() == '\r' || id.back() == ' ')) id.pop_back();
    if (id.size() < 16) {
        std::random_device rd;
        char buf[33];
        std::snprintf(buf, sizeof buf, "%08x%08x%08x%08x", rd(), rd(), rd(), rd());
        id = buf;
        std::string err;
        if (!write_file_atomic(marker, id, &err)) log::warn("cannot write ", marker.u8string(), ": ", err);
    }
    root_id_ = id;
}

std::string FileStore::hash(const std::string& rel, const fs::path& p, uint64_t& size) {
    std::error_code ec;
    uint64_t sz = fs::file_size(p, ec);
    auto mtime = fs::last_write_time(p, ec);
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = cache_.find(rel);
        if (it != cache_.end() && it->second.size == sz && it->second.mtime == mtime) {
            size = sz;
            return it->second.sha;
        }
    }
    std::string sha = sha256_file(p, &size);
    if (sha.empty()) return sha;
    std::lock_guard<std::mutex> lk(mu_);
    cache_[rel] = Cached{size, mtime, sha};
    return sha;
}

json FileStore::describe(const std::vector<std::string>& paths) {
    fs::path root = fs::u8path(root_);
    json files = json::array(), dirs = json::array(), missing = json::array();
    std::set<std::string> seen;
    bool truncated = false;
    auto add_file = [&](const fs::path& p, const std::string& rel) {
        if (seen.count(rel)) return;
        if (seen.size() >= kMaxFiles) {
            truncated = true;
            return;
        }
        uint64_t size = 0;
        std::string sha = hash(rel, p, size);
        if (sha.empty()) return;
        seen.insert(rel);
        json f{{"path", rel}, {"size", size}, {"sha256", sha}};
        if (FileLock::held(p, lock_stale_)) f["locked"] = true;
        files.push_back(std::move(f));
    };
    for (const auto& asked : paths) {
        auto rel = safe_relative_path(asked);
        if (!rel) continue;
        std::error_code ec;
        fs::path p = root / fs::u8path(*rel);
        fs::path real = fs::weakly_canonical(p, ec);
        if (ec || !path_within(root, real)) continue;  // link leading outside
        if (fs::is_regular_file(real, ec)) {
            add_file(real, *rel);
        } else if (fs::is_directory(real, ec)) {
            dirs.push_back(*rel);
            for (fs::recursive_directory_iterator it(real, fs::directory_options::skip_permission_denied, ec), end;
                 !ec && it != end && !truncated; it.increment(ec)) {
                std::error_code ec2;
                if (is_internal_name(it->path().filename().u8string())) continue;
                fs::path r2 = fs::weakly_canonical(it->path(), ec2);
                if (ec2 || !path_within(root, r2)) {
                    if (it->is_directory(ec2)) it.disable_recursion_pending();
                    continue;
                }
                if (!fs::is_regular_file(r2, ec2)) continue;
                std::string rel2 = it->path().lexically_relative(root).generic_u8string();
                if (safe_relative_path(rel2)) add_file(r2, rel2);
            }
        } else {
            missing.push_back(*rel);
        }
    }
    return {{"root", root_}, {"rootId", root_id_}, {"files", files}, {"directories", dirs},
            {"missing", missing}, {"truncated", truncated}};
}

}  // namespace mcpp
