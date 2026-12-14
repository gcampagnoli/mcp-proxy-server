// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
// The shared file folder: path rules, ".lock" files and hashing, used by the
// server (upload_dir) and by the clients that replicate it.
//
// While the proxy has a file open (writing an upload or a replicated copy,
// reading it for a download) it holds "<file>.lock": created exclusively
// when the file is opened, deleted when it is closed. Another opener waits
// for the lock to go away; a lock older than the stale age is left over
// from a crash and is removed.
#pragma once

#include "common/jsonrpc.hpp"

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>

namespace mcpp {

namespace fs = std::filesystem;

// Validates a relative path ("dir/file.pcb"): no absolute paths, drive
// letters, backslashes, "." or ".." components, control characters, names
// the proxy keeps for itself. Returns it normalised, or nothing.
std::optional<std::string> safe_relative_path(const std::string& p);

// True if `p` is `root` or lies below it (both already canonical).
bool path_within(const fs::path& root, const fs::path& p);

// Files of the proxy itself, never listed or replicated: locks, temporary
// files of uploads/downloads/replication, the replication state and the
// folder marker.
bool is_internal_name(const std::string& filename);

constexpr const char* kRootMarker = ".mcp-proxy-root";       // id of a shared folder
constexpr const char* kSyncState = ".mcp-proxy-sync.json";   // replica state

// Hex SHA-256 of a file's contents; empty if it cannot be read.
std::string sha256_file(const fs::path& p, uint64_t* size = nullptr);
std::string sha256_hex(const std::string& data);

// Reads / writes a whole file; write goes through a temporary file and a
// rename, so readers never see half a file.
bool read_whole_file(const fs::path& p, std::string& out);
bool write_file_atomic(const fs::path& p, const std::string& data, std::string* error = nullptr);

class FileLock {
public:
    FileLock() = default;
    FileLock(FileLock&& o) noexcept : path_(std::move(o.path_)) { o.path_.clear(); }
    FileLock& operator=(FileLock&& o) noexcept;
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
    ~FileLock() { release(); }

    // Creates "<file>.lock" (and the file's directory). Waits up to `wait`
    // while another holder has it; removes a lock older than `stale`.
    // Returns nothing if the lock stayed taken.
    static std::optional<FileLock> acquire(const fs::path& file, const std::string& owner, const std::string& op,
                                           std::chrono::milliseconds wait, std::chrono::seconds stale);
    // True if "<file>.lock" exists and is not stale.
    static bool held(const fs::path& file, std::chrono::seconds stale);
    static fs::path lock_path(const fs::path& file);

    void release();

private:
    fs::path path_;
};

}  // namespace mcpp
