// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
// The shared file folder of the server (upload_dir), one for every client.
// Worker nodes replicate it on demand: before a call they ask for the files
// (or folders) its arguments name and fetch those that are missing or
// changed, after it they send back what the tool wrote.
#pragma once

#include "common/files.hpp"
#include "common/jsonrpc.hpp"

#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace mcpp {

class FileStore {
public:
    FileStore(std::string root, std::chrono::seconds lock_stale);

    // Creates the folder and its marker. Throws std::runtime_error.
    void start();

    const std::string& root() const { return root_; }      // canonical
    const std::string& root_id() const { return root_id_; }

    // The current state of some paths of the folder (relative): files with
    // size and sha256, folders expanded (recursively, at most 5000 files in
    // all). {root, files: [{path, size, sha256, locked?}], directories: [...],
    // missing: [...], truncated}
    json describe(const std::vector<std::string>& paths);

private:
    struct Cached {
        uint64_t size = 0;
        fs::file_time_type mtime{};
        std::string sha;
    };
    // Hash of a file, reusing the last one while size and time do not change.
    std::string hash(const std::string& rel, const fs::path& p, uint64_t& size);

    std::string root_;
    std::string root_id_;
    std::chrono::seconds lock_stale_;
    std::mutex mu_;
    std::map<std::string, Cached> cache_;
};

}  // namespace mcpp
