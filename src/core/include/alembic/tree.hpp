// SPDX-License-Identifier: GPL-3.0-or-later
// A file tree that every container can expose: a folder, an exFAT image, the
// payload of an FFPFSC, and later an FPKG. Writers (exFAT, FFPFSC, folder)
// consume a tree, so any input converts to any output without extracting to
// disk first.
#pragma once

#include "alembic/io.hpp"

#include <cstdint>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace alembic::resume {
struct Session;
}

namespace alembic::tree {

struct Node {
    std::string name; // UTF-8; empty for the root
    bool is_directory = false;
    std::uint64_t size = 0;
    std::int64_t mtime = 0; // Unix seconds
    std::uint64_t id = 0;   // meaning is up to the Source
    std::vector<Node> children;
};

class Source {
public:
    virtual ~Source() = default;
    // The whole tree, loaded when the source is opened.
    virtual const Node& root() const = 0;
    virtual Result<std::shared_ptr<const RandomAccess>> open(const Node& file) const = 0;
    // A human name for the tree (folder or image file name), used when a
    // payload name has to be made up.
    virtual const std::string& label() const = 0;
    // The file's real path on disk, when the source is a folder; "" for an
    // image, a package or any wrapper (their files have no on-disk path). Used
    // only where a step needs a real file descriptor (self_extract.hpp, which
    // maps a SELF through the console kernel).
    virtual std::string real_path(const Node&) const { return {}; }
    // True when open() and reads of the files it returns may run on several
    // threads at once (each thread its own files, or the same ones).
    virtual bool concurrent_reads() const { return false; }
};

// A folder on disk. Skips symlinks and OS junk files (.DS_Store, ._*,
// Thumbs.db, ...); fails on FIFOs, sockets and devices.
// With `closing` set, a file is opened for each read and closed right after,
// and nothing is opened once `*closing` is true: for a running game's tree,
// which the PS5 unmounts when the game closes (a file held open then makes
// the unmount fail, and the system shell aborts and restarts the console).
Result<std::unique_ptr<Source>> open_folder(const std::string& path,
                                            std::shared_ptr<const std::atomic<bool>> closing = nullptr);

// Finds a node by '/'-separated path (exact match). Returns null if missing.
const Node* find(const Node& root, std::string_view path);
// Finds a direct child by name, ignoring ASCII case.
const Node* find_child_icase(const Node& directory, std::string_view name);

struct Totals {
    std::uint64_t files = 0;
    std::uint64_t directories = 0; // not counting `node` itself
    std::uint64_t bytes = 0;
};
Totals totals(const Node& node);

// Writes `directory` (usually the root) into `output_folder`, creating it if
// needed. Existing files are an error unless `overwrite`. Sets file times.
// With a session (resume.hpp), every interval bytes it flushes the files to
// disk and saves how many are complete (in tree order); continuing from that
// keeps those files (when their size matches) and writes the rest again.
Status extract(const Source& source, const Node& directory, const std::string& output_folder, bool overwrite = false,
               const ProgressFn& progress = {}, resume::Session* session = nullptr);

// `source` without what `drop` names (called with each node's '/'-separated
// path from the root; a folder dropped goes whole). Null when nothing was
// dropped (then `source` serves as it is). `removed` gets the files left out.
std::unique_ptr<Source> without(const Source& source,
                                const std::function<bool(const std::string& path, const Node& node)>& drop,
                                std::vector<std::string>* removed);

// Junk files that operating systems drop into folders (.DS_Store, ._x, ...).
bool is_os_junk(std::string_view name);

} // namespace alembic::tree
