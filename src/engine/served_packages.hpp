// SPDX-License-Identifier: GPL-3.0-or-later
// Packages this engine builds for another engine's install (serve_package
// jobs): an image here becomes an installed game on a paired console, the
// package built here while the console's installer reads it. The console
// reads it as a file of ours, /.alembic-stream/<token>.pkg, through the peer
// file service (main.cpp peer_fs_action), and only the engine that asked for
// it may.
#pragma once

#include "alembic/io.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace alembic::engine::served_packages {

inline constexpr const char* kPrefix = "/.alembic-stream/";

// The path the other engine reads, for a token (32 hex digits).
std::string path_for(const std::string& token);
bool valid_token(const std::string& token);

void add(const std::string& token, const std::string& owner, std::shared_ptr<const RandomAccess> package);
void remove(const std::string& token);

struct Reading {
    std::uint64_t size = 0;
    std::uint64_t served = 0;     // bytes read so far
    std::uint64_t highest_end = 0;
    std::uint64_t reads = 0;
    std::int64_t idle_ms = 0;     // since the last read started, or since it was added
};
std::optional<Reading> reading(const std::string& token);

// For the peer file service: the package at `path` when `owner` may read it.
std::shared_ptr<const RandomAccess> find(const std::string& path, const std::string& owner);
// A read of it went out (for reading()).
void record(const std::string& path, std::uint64_t offset, std::uint64_t length);

} // namespace alembic::engine::served_packages
