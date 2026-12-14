// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#include "common/files.hpp"

#include "common/crypto.hpp"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <fstream>
#include <random>
#include <sstream>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace mcpp {

namespace {

bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string host_name() {
#ifdef _WIN32
    char name[256];
    DWORD size = sizeof name;
    if (GetComputerNameA(name, &size)) return name;
    return "?";
#else
    char name[256] = {0};
    if (gethostname(name, sizeof name - 1) == 0) return name;
    return "?";
#endif
}

long process_id() {
#ifdef _WIN32
    return static_cast<long>(GetCurrentProcessId());
#else
    return static_cast<long>(getpid());
#endif
}

// Creates `p` only if it does not exist yet (atomically).
bool create_exclusive(const fs::path& p, const std::string& contents) {
#ifdef _WIN32
    int fd = _wopen(p.wstring().c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
    if (fd < 0) return false;
    _write(fd, contents.data(), static_cast<unsigned>(contents.size()));
    _close(fd);
#else
    int fd = ::open(p.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) return false;
    ssize_t n = ::write(fd, contents.data(), contents.size());
    (void)n;
    ::close(fd);
#endif
    return true;
}

}  // namespace

bool is_internal_name(const std::string& name) {
    return ends_with(name, ".lock") || name.find(".upload-") != std::string::npos ||
           name.find(".sync-tmp") != std::string::npos || ends_with(name, ".download-tmp") ||
           name == kSyncState || name == kRootMarker;
}

std::optional<std::string> safe_relative_path(const std::string& p) {
    if (p.empty() || p.size() > 1024) return std::nullopt;
    std::string out, part;
    auto flush = [&]() -> bool {
        if (part.empty() || part == "." || part == ".." || part.size() > 255) return false;
        if (part.back() == '.' || part.back() == ' ') return false;  // Windows would strip them
        if (is_internal_name(part)) return false;
        out += (out.empty() ? "" : "/") + part;
        part.clear();
        return true;
    };
    for (char c : p) {
        unsigned char u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7f || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
            c == '>' || c == '|')
            return std::nullopt;
        if (c == '/') {
            if (!flush()) return std::nullopt;
        } else {
            part.push_back(c);
        }
    }
    if (!flush()) return std::nullopt;
    return out;
}

bool path_within(const fs::path& root, const fs::path& p) {
    auto r = root.begin();
    auto q = p.begin();
    for (; r != root.end(); ++r, ++q) {
        if (r->empty()) continue;  // trailing separator
        if (q == p.end()) return false;
#ifdef _WIN32
        std::string a = r->u8string(), b = q->u8string();
        std::transform(a.begin(), a.end(), a.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        std::transform(b.begin(), b.end(), b.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (a != b) return false;
#else
        if (*r != *q) return false;
#endif
    }
    return true;
}

std::string sha256_hex(const std::string& data) {
    auto d = sha256(data);
    return to_hex(std::string(reinterpret_cast<const char*>(d.data()), d.size()));
}

bool read_whole_file(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream os;
    os << f.rdbuf();
    if (f.bad()) return false;
    out = os.str();
    return true;
}

std::string sha256_file(const fs::path& p, uint64_t* size) {
    std::string data;
    if (!read_whole_file(p, data)) return {};
    if (size) *size = data.size();
    return sha256_hex(data);
}

bool write_file_atomic(const fs::path& p, const std::string& data, std::string* error) {
    std::error_code ec;
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    fs::path tmp = p;
    tmp += ".sync-tmp-" + std::to_string(std::random_device{}());
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
        out.close();
        if (!out) {
            fs::remove(tmp, ec);
            if (error) *error = "cannot write " + tmp.u8string();
            return false;
        }
    }
    fs::remove(p, ec);  // rename does not replace files on Windows
    fs::rename(tmp, p, ec);
    if (ec) {
        if (error) *error = "cannot write " + p.u8string() + ": " + ec.message();
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

// ------------------------------------------------------------------ lock ---

fs::path FileLock::lock_path(const fs::path& file) {
    fs::path l = file;
    l += ".lock";
    return l;
}

FileLock& FileLock::operator=(FileLock&& o) noexcept {
    if (this != &o) {
        release();
        path_ = std::move(o.path_);
        o.path_.clear();
    }
    return *this;
}

void FileLock::release() {
    if (path_.empty()) return;
    std::error_code ec;
    fs::remove(path_, ec);
    path_.clear();
}

namespace {

bool stale_lock(const fs::path& lock, std::chrono::seconds stale) {
    std::error_code ec;
    auto t = fs::last_write_time(lock, ec);
    if (ec) return false;
    return fs::file_time_type::clock::now() - t > stale;
}

}  // namespace

bool FileLock::held(const fs::path& file, std::chrono::seconds stale) {
    fs::path l = lock_path(file);
    std::error_code ec;
    return fs::exists(l, ec) && !stale_lock(l, stale);
}

std::optional<FileLock> FileLock::acquire(const fs::path& file, const std::string& owner, const std::string& op,
                                          std::chrono::milliseconds wait, std::chrono::seconds stale) {
    fs::path l = lock_path(file);
    std::error_code ec;
    if (file.has_parent_path()) fs::create_directories(file.parent_path(), ec);
    json info{{"owner", owner},
              {"op", op},
              {"host", host_name()},
              {"pid", process_id()},
              {"since", static_cast<int64_t>(std::time(nullptr))}};
    const std::string contents = info.dump() + "\n";
    auto deadline = std::chrono::steady_clock::now() + wait;
    int failures = 0;
    for (;;) {
        if (create_exclusive(l, contents)) {
            FileLock lock;
            lock.path_ = l;
            return lock;
        }
        if (!fs::exists(l, ec)) {  // not a held lock: cannot create files there
            if (++failures > 3) return std::nullopt;
            continue;
        }
        if (stale_lock(l, stale)) {
            fs::remove(l, ec);  // left over by a crash
            continue;
        }
        if (std::chrono::steady_clock::now() >= deadline) return std::nullopt;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

}  // namespace mcpp
