// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
// mcp-proxy-client: a local stdio MCP server (for Claude Desktop, Claude Code,
// or any MCP host) that exposes the remote MCP servers aggregated by
// mcp-proxy-server. With --worker it joins the server as a worker node
// instead, running calls of its services on this machine.

#include "client/proxy_client.hpp"
#include "client/worker.hpp"
#include "common/bench.hpp"
#include "common/log.hpp"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <sstream>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

using namespace mcpp;

namespace {

std::atomic<bool> g_stop{false};

void on_signal(int) { g_stop = true; }

void usage() {
    std::cerr << "mcp-proxy-client " MCP_PROXY_VERSION "\n\n"
                 "Usage: mcp-proxy-client --server URL [options]\n"
                 "       mcp-proxy-client --server URL --worker [--name NAME] [--services A,B] [--instances N]\n"
                 "       mcp-proxy-client --benchmark [--bench-ms N]\n\n"
                 "  --server URL        mcp-proxy-server address, e.g. http://host:8765 (or env MCP_PROXY_URL)\n"
                 "  --token KEY         client key from mcp-proxy-keygen, or shared token (or env MCP_PROXY_TOKEN)\n"
                 "  --ca-cert FILE      trust this PEM certificate for https (e.g. the server's server.crt)\n"
                 "  --insecure          do not verify the https certificate\n"
                 "  --separator SEP     between server name and tool name (default: __)\n"
                 "  --local-prefix P    name prefix of the reload/status tools (default: proxy)\n"
                 "  --no-local-tools    do not expose the reload/status tools\n"
                 "  --timeout-ms N      timeout of forwarded calls (default: the request_timeout_ms of\n"
                 "                      each service on the server, else its global one)\n"
                 "  --log-level LEVEL   debug | info | warn | error (default: info, on stderr)\n"
                 "\nWorker node (the server must list this client in workers.allowed_clients):\n"
                 "  --worker            join the server as a worker node: run the services it marks\n"
                 "                      pool.workers on this machine and take part of their calls\n"
                 "  --name NAME         worker name shown by the server (default: host name)\n"
                 "  --services A,B      run only these services (default: all those offered)\n"
                 "  --instances N       processes per service (default: pool.worker_instances, or as many\n"
                 "                      as the CPUs and free memory of this machine hold)\n"
                 "  --bench-ms N        duration of the startup benchmark (default: 1500)\n"
                 "  --files-dir DIR     replica of the server's shared folder: the files a call names are\n"
                 "                      fetched before it and what the tool writes is sent back (default:\n"
                 "                      the server's own path)\n"
                 "  --no-sync           do not replicate files\n"
                 "  --benchmark         measure CPU and memory of this machine, print the result and exit\n"
                 "  --version, --help\n";
}

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#else
    std::signal(SIGPIPE, SIG_IGN);
#endif
    std::ios::sync_with_stdio(false);

    std::string url, token, ca_cert;
    bool insecure = false;
    if (const char* e = std::getenv("MCP_PROXY_URL")) url = e;
    if (const char* e = std::getenv("MCP_PROXY_TOKEN")) token = e;
    ClientOptions opt;
    WorkerOptions wopt;
    bool worker = false, benchmark = false, bench_ms_set = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "missing value for " << a << "\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--server" || a == "-s") url = next();
        else if (a == "--token") token = next();
        else if (a == "--ca-cert") ca_cert = next();
        else if (a == "--insecure") insecure = true;
        else if (a == "--separator") opt.separator = next();
        else if (a == "--local-prefix") opt.local_prefix = next();
        else if (a == "--no-local-tools") opt.local_tools = false;
        else if (a == "--timeout-ms") opt.call_timeout_ms = std::atoi(next().c_str());
        else if (a == "--worker") worker = true;
        else if (a == "--benchmark") benchmark = true;
        else if (a == "--name") wopt.name = next();
        else if (a == "--instances") wopt.instances = std::atoi(next().c_str());
        else if (a == "--files-dir") wopt.files_dir = next();
        else if (a == "--no-sync") wopt.sync = false;
        else if (a == "--bench-ms") {
            wopt.bench_ms = std::atoi(next().c_str());
            bench_ms_set = true;
        }
        else if (a == "--services") {
            std::istringstream ss(next());
            std::string item;
            while (std::getline(ss, item, ',')) {
                if (!item.empty()) wopt.only.insert(item);
            }
        }
        else if (a == "--log-level") {
            log::Level l;
            if (!log::parse_level(next(), l)) {
                std::cerr << "invalid log level\n";
                return 2;
            }
            log::set_level(l);
        } else if (a == "--version") {
            std::cerr << MCP_PROXY_VERSION << "\n";
            return 0;
        } else if (a == "--help" || a == "-h") {
            usage();
            return 0;
        } else {
            std::cerr << "unknown option " << a << "\n";
            usage();
            return 2;
        }
    }
    if (benchmark) {
        std::cout << run_benchmark(bench_ms_set ? wopt.bench_ms : 3000).to_json().dump(2)
                  << std::endl;
        return 0;
    }
    if (url.empty()) {
        usage();
        return 2;
    }
    if (worker) {
        if (wopt.instances < 0 || wopt.instances > 64) {
            std::cerr << "--instances must be within 0..64\n";
            return 2;
        }
        std::signal(SIGINT, on_signal);
        std::signal(SIGTERM, on_signal);
#ifdef SIGBREAK
        std::signal(SIGBREAK, on_signal);  // Ctrl+Break on Windows
#endif
        int rc;
        try {
            auto* node = new WorkerNode(RemoteApi(url, token, ca_cert, insecure), wopt);
            rc = node->run(g_stop);
        } catch (const std::exception& e) {
            log::error(e.what());
            rc = 1;
        }
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(rc);
    }
    if (opt.call_timeout_ms < 0) opt.call_timeout_ms = 0;

    int rc;
    try {
        // Never destroyed: detached threads keep using it until _Exit.
        auto* client = new ProxyClient(RemoteApi(url, token, ca_cert, insecure), opt);
        rc = client->run();
    } catch (const std::exception& e) {
        log::error(e.what());
        rc = 1;
    }
    std::fflush(stdout);
    std::fflush(stderr);
    // The watcher thread may be blocked in a long poll: leave without
    // unwinding it.
    std::_Exit(rc);
}
