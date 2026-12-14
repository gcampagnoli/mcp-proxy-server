// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
// Child process with piped stdin/stdout (stderr is inherited), used to run
// stdio MCP servers. On Windows the child and all its descendants live in a
// job object, so terminate() also kills e.g. the node.exe started by npx.cmd.
#pragma once

#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace mcpp {

struct ProcessSpec {
    std::string command;
    std::vector<std::string> args;
    std::map<std::string, std::string> env;  // added to / overriding the parent's environment
    std::string cwd;
};

class Process {
public:
    Process();
    ~Process();
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;

    // Throws std::runtime_error if the process cannot be created.
    void start(const ProcessSpec& spec);

    // Not thread-safe: callers serialise writes.
    bool write_all(const std::string& data);

    // Blocks. Returns >0 bytes read, 0 at end of stream, <0 on error.
    long read_some(char* buf, size_t n);

    void close_stdin();
    // After close_stdin(): waits for the process to end by itself, and reaps it. False once
    // `grace_ms` (read again on every turn, so it can be cut short) has passed.
    bool wait_exit(const std::atomic<int>& grace_ms);
    // Kills the process (tree) and reaps it. Safe to call more than once.
    void terminate();
    long pid() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace mcpp
