// SPDX-License-Identifier: GPL-3.0-or-later
// Packages the engine serves to the console's installer over HTTP:
// sceAppInstUtilInstallByPackage takes an http:// URL as well as a path
// (ps5-web-file-manager src/pkg_installer.c does this for SMB packages), so a
// package the installer cannot see itself (on a network server, a paired
// engine) is handed over as http://127.0.0.1:<port>/pkg-source/<token>.pkg.
//
// Every request the installer makes is recorded (/api/pkg-sources): how it
// reads a package (order, range sizes, how often) is what streaming a
// package built on the fly would have to serve.
#pragma once

#include "alembic/result.hpp"
#include "http.hpp"
#include "json_value.hpp"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace alembic::engine::pkg_sources {

// Opens `path` (any path the engine reads, mounted ones included) and
// returns the token its URL carries. Sources stay until the engine stops:
// the installer keeps reading after it accepted the package.
Result<std::string> add(const std::string& path);
// A package that is not a file (streamed_package.hpp): `label` stands for its
// path in the report.
Result<std::string> add_stream(std::shared_ptr<const RandomAccess> package, const std::string& label);

// A game's icon0.png for the installer's download item, served as
// /pkg-source/<token>.png: under a package's token, or a new one (a package
// the installer reads from disk has none). The last 16 are kept, apart from
// the packages (the download list may ask again after an install).
std::string add_icon(std::vector<std::uint8_t> png, const std::string& token = "");

// GET or HEAD /pkg-source/<token>.pkg, with Range, or <token>.png. Only from
// this console (127.0.0.1): the token is the only other guard.
HttpResponse serve(const HttpRequest& request);

// The last `n` requests for a source, in words (for an install's error and the log).
std::string recent(const std::string& token, std::size_t n);
// Every source with the requests it got: for /api/pkg-sources.
JsonValue report();

// How far the installer has read a source: for jobs that wait for it.
struct Status {
    std::uint64_t size = 0;
    std::uint64_t served = 0;   // bytes sent (each about once, plus small repeated probes)
    std::uint64_t requests = 0;
    std::int64_t idle_ms = 0;   // since the last request started, or since it was added
};
std::optional<Status> status(const std::string& token);
// Forgets a source (its file is closed once no request uses it).
void remove(const std::string& token);

} // namespace alembic::engine::pkg_sources
