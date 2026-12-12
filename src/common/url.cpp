// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#include "common/url.hpp"

#include <cctype>
#include <stdexcept>

namespace mcpp {

SplitUrl split_url(const std::string& url) {
    SplitUrl out;
    std::string rest;
    if (url.rfind("http://", 0) == 0) {
        rest = url.substr(7);
    } else if (url.rfind("https://", 0) == 0) {
        rest = url.substr(8);
        out.https = true;
    } else {
        throw std::invalid_argument("URL must start with http:// or https://: " + url);
    }
    size_t slash = rest.find_first_of("/?");
    std::string host = rest.substr(0, slash);
    if (host.empty()) throw std::invalid_argument("URL without host: " + url);
    out.origin = (out.https ? "https://" : "http://") + host;
    out.path = slash == std::string::npos ? "/" : rest.substr(slash);
    if (out.path[0] != '/') out.path = "/" + out.path;
    return out;
}

std::string join_path(const std::string& base, const std::string& path) {
    std::string b = base;
    while (!b.empty() && b.back() == '/') b.pop_back();
    return b + path;
}

std::string url_encode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        }
    }
    return out;
}

}  // namespace mcpp
