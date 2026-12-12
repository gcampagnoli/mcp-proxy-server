// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
// Minimal thread-safe logger writing to stderr (stdout is reserved for the
// MCP stdio protocol in the client).
#pragma once

#include <sstream>
#include <string>
#include <utility>

namespace mcpp::log {

enum class Level { Debug = 0, Info, Warn, Error };

void set_level(Level level);
Level level();
bool parse_level(const std::string& text, Level& out);
void write(Level level, const std::string& message);

template <typename... A>
void emit(Level l, A&&... a) {
    if (l < level()) return;
    std::ostringstream os;
    (os << ... << std::forward<A>(a));
    write(l, os.str());
}

template <typename... A> void debug(A&&... a) { emit(Level::Debug, std::forward<A>(a)...); }
template <typename... A> void info(A&&... a) { emit(Level::Info, std::forward<A>(a)...); }
template <typename... A> void warn(A&&... a) { emit(Level::Warn, std::forward<A>(a)...); }
template <typename... A> void error(A&&... a) { emit(Level::Error, std::forward<A>(a)...); }

}  // namespace mcpp::log
