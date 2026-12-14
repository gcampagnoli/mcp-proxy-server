// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
// On-demand replica of the server's shared folder on a worker node.
//
// Before a call the worker looks in its arguments for paths of the shared
// folder ("/srv/mcp/files/boards/x.dsn"), asks the server for their state
// (folders expanded) and fetches the files that are missing or changed; the
// paths are rewritten if the replica lives elsewhere. After the call it
// sends back what the tool created, changed or deleted in those paths and
// in the folders holding the named files, so that a "x.ses" written next to
// "x.dsn" reaches the server before the answer does. Every write to the
// server is conditional on the hash the replica started from, so a file
// changed meanwhile by someone else is never overwritten. Files are written
// under "<file>.lock", like on the server.
#pragma once

#include "client/remote_api.hpp"
#include "common/files.hpp"

#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace mcpp {

class FileReplica {
public:
    // server_root / root_id: as the server announced them; local_dir: where
    // the copies live (created if needed). Throws std::runtime_error.
    FileReplica(const RemoteApi& api, std::string owner, std::string server_root, std::string root_id,
                std::string local_dir);

    // The local folder is the server's own (same machine or shared mount):
    // nothing to copy.
    bool shared() const { return shared_; }
    const std::string& local_root() const { return local_root_; }
    const std::string& server_root() const { return server_root_; }

    struct Session {
        std::set<std::string> files;  // relative paths to compare after the call
        std::set<std::string> dirs;   // folders scanned recursively
        std::set<std::string> flat;   // folders scanned without subfolders
        std::map<std::string, std::string> before;  // relative path -> sha256
        size_t fetched = 0;
    };

    // Fetches what `params` names and rewrites its paths. Throws on errors
    // that make the call pointless (server unreachable).
    Session prepare(json& params);
    // Sends back the changes; rewrites the paths of `result` to the server's.
    void finish(Session& s, json& result);

    // Relative paths of the shared folder named in a JSON value (exposed for tests).
    std::vector<std::string> referenced(const json& v) const;

private:
    std::map<std::string, std::string> snapshot(const Session& s);
    std::string local_sha(const std::string& rel, const fs::path& p);
    void rewrite(json& v, const std::vector<std::pair<std::string, std::string>>& map) const;

    RemoteApi api_;
    std::string owner_;
    std::string server_root_;
    std::string local_root_;
    bool shared_ = false;

    struct Cached {
        uint64_t size = 0;
        fs::file_time_type mtime{};
        std::string sha;
    };
    std::mutex mu_;
    std::map<std::string, Cached> cache_;
};

}  // namespace mcpp
