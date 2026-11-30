// SPDX-License-Identifier: GPL-3.0-or-later
#include "served_packages.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>

namespace alembic::engine::served_packages {

namespace {

struct Entry {
    std::string owner;
    std::shared_ptr<const RandomAccess> package;
    std::uint64_t size = 0, served = 0, highest_end = 0, reads = 0;
    std::chrono::steady_clock::time_point last;
};

std::mutex mutex;
std::map<std::string, Entry> entries; // by token

std::string token_of(const std::string& path) {
    const std::string prefix = kPrefix;
    if (path.rfind(prefix, 0) != 0) return {};
    std::string name = path.substr(prefix.size());
    if (name.size() < 4 || name.compare(name.size() - 4, 4, ".pkg") != 0) return {};
    name.resize(name.size() - 4);
    return valid_token(name) ? name : std::string();
}

} // namespace

std::string path_for(const std::string& token) { return std::string(kPrefix) + token + ".pkg"; }

bool valid_token(const std::string& token) {
    return token.size() == 32 && std::all_of(token.begin(), token.end(), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}

void add(const std::string& token, const std::string& owner, std::shared_ptr<const RandomAccess> package) {
    Entry e;
    e.owner = owner;
    auto size = package->size();
    e.size = size.ok() ? *size : 0;
    e.package = std::move(package);
    e.last = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex);
    entries[token] = std::move(e);
}

void remove(const std::string& token) {
    std::lock_guard<std::mutex> lock(mutex);
    entries.erase(token);
}

std::optional<Reading> reading(const std::string& token) {
    std::lock_guard<std::mutex> lock(mutex);
    auto it = entries.find(token);
    if (it == entries.end()) return std::nullopt;
    Reading r;
    r.size = it->second.size;
    r.served = it->second.served;
    r.highest_end = it->second.highest_end;
    r.reads = it->second.reads;
    r.idle_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - it->second.last).count();
    return r;
}

std::shared_ptr<const RandomAccess> find(const std::string& path, const std::string& owner) {
    const std::string token = token_of(path);
    if (token.empty()) return nullptr;
    std::lock_guard<std::mutex> lock(mutex);
    auto it = entries.find(token);
    if (it == entries.end() || it->second.owner != owner) return nullptr;
    return it->second.package;
}

void record(const std::string& path, std::uint64_t offset, std::uint64_t length) {
    const std::string token = token_of(path);
    std::lock_guard<std::mutex> lock(mutex);
    auto it = entries.find(token);
    if (it == entries.end()) return;
    ++it->second.reads;
    it->second.served += length;
    it->second.highest_end = std::max(it->second.highest_end, offset + length);
    it->second.last = std::chrono::steady_clock::now();
}

} // namespace alembic::engine::served_packages
