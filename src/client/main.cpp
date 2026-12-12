// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
// mcp-proxy-client: a local stdio MCP server (for Claude Desktop, Claude Code,
// or any MCP host) that exposes the remote MCP servers aggregated by
// mcp-proxy-server.

#include "client/proxy_client.hpp"
#include "common/log.hpp"

#include <cstdio>
#include <cstdlib>
#include <iostream>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <csignal>
#endif

using namespace mcpp;

namespace {

void usage() {
    std::cerr << "mcp-proxy-client " MCP_PROXY_VERSION "\n\n"
                 "Usage: mcp-proxy-client --server URL [options]\n\n"
                 "  --server URL        mcp-proxy-server address, e.g. http://host:8765 (or env MCP_PROXY_URL)\n"
                 "  --token KEY         client key from mcp-proxy-keygen, or shared token (or env MCP_PROXY_TOKEN)\n"
                 "  --ca-cert FILE      trust this PEM certificate for https (e.g. the server's server.crt)\n"
                 "  --insecure          do not verify the https certificate\n"
                 "  --separator SEP     between server name and tool name (default: __)\n"
                 "  --local-prefix P    name prefix of the reload/status tools (default: proxy)\n"
                 "  --no-local-tools    do not expose the reload/status tools\n"
                 "  --timeout-ms N      timeout of forwarded calls (default: 120000)\n"
                 "  --log-level LEVEL   debug | info | warn | error (default: info, on stderr)\n"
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
    if (url.empty()) {
        usage();
        return 2;
    }
    if (opt.call_timeout_ms <= 0) opt.call_timeout_ms = 120000;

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
