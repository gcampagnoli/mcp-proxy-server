// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#pragma once

#include <string>

namespace mcpp {

// "https://host:8443/a/b?x=1" -> origin "https://host:8443", path "/a/b?x=1".
struct SplitUrl {
    std::string origin;  // scheme://host[:port], as cpp-httplib's Client wants it
    std::string path;    // always starts with '/'
    bool https = false;
};

// Throws std::invalid_argument on anything that is not http(s)://...
SplitUrl split_url(const std::string& url);

// Joins a base path ("/prefix" or "") and an API path ("/v1/x").
std::string join_path(const std::string& base, const std::string& path);

std::string url_encode(const std::string& s);

}  // namespace mcpp
