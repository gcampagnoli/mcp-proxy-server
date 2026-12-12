// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
// SHA-256 / HMAC-SHA-256 (self-contained, no OpenSSL needed) and the client
// keys built on them.
//
// A client key is "mcpk1.<client>.<expires>.<signature>":
//   client     1-64 characters among A-Z a-z 0-9 _ - @
//   expires    Unix time after which the key is refused, 0 = never
//   signature  hex HMAC-SHA-256 of "mcpk1.<client>.<expires>" with the key
//              SHA-256("mcp-proxy-server client key v1\n" + secret key file)
// so keys are checked without a database, and replacing the server's secret
// key revokes all of them.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>

namespace mcpp {

std::array<uint8_t, 32> sha256(const std::string& data);
std::string hmac_sha256(const std::string& key, const std::string& message);  // raw 32 bytes
std::string to_hex(const std::string& bytes);
bool constant_time_equal(const std::string& a, const std::string& b);

bool valid_client_name(const std::string& name);

// Derives the signing secret from the contents of the secret key file.
std::string client_key_secret(const std::string& secret_key_file_contents);

std::string make_client_key(const std::string& secret, const std::string& client, int64_t expires);

struct ClientKeyInfo {
    std::string client;
    int64_t expires = 0;
};

// Returns the client on success; otherwise sets `why`.
std::optional<ClientKeyInfo> verify_client_key(const std::string& secret, const std::string& key, int64_t now,
                                               std::string& why);

}  // namespace mcpp
