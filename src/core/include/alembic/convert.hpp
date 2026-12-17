// SPDX-License-Identifier: GPL-3.0-or-later
// Converts between dump formats. Every input is opened as a file tree, so any
// supported input can become any supported output without a temporary copy.
#pragma once

#include "alembic/ampr_emu.hpp"
#include "alembic/exfat.hpp"
#include "alembic/ffpfsc.hpp"
#include "alembic/fpkg_ps4.hpp"
#include "alembic/fpkg_build.hpp"
#include "alembic/game_update.hpp"
#include "alembic/io.hpp"
#include "alembic/lz4pack.hpp"
#include "alembic/resume.hpp"
#include "alembic/self_extract.hpp"
#include "alembic/tree.hpp"
#include "alembic/ufs2.hpp"
#include "alembic/zstdpack.hpp"

#include <functional>
#include <atomic>
#include <memory>
#include <array>
#include <optional>
#include <string>

namespace alembic::convert {

enum class Format { folder, exfat, ffpfsc, fpkg, ffpkg, ffpfs };

const char* name(Format format);
// "folder", "exfat", "ffpfsc", "fpkg", "ffpkg", "ffpfs" (ASCII case ignored).
std::optional<Format> parse_format(const std::string& text);
// From the output path: ".exfat"/".img" → exFAT, ".ffpfsc" → FFPFSC,
// ".pkg" → FPKG, ".ffpkg" → FFPKG (UFS2), ".ffpfs" → PFS, a trailing '/' or an existing folder → folder.
std::optional<Format> guess_output_format(const std::string& path);
// From the input's contents (or that it is a folder). A PS5 update package
// is an fpkg too: open() refuses it, as its files need the game it updates.
Result<Format> detect(const std::string& path);
// A PS5 update package ("\x7FLIH"): installed as it is, never converted.
bool is_update_package(const std::string& path);
// One of its plain sce_sys entries by name ("param.json", "icon0.png"), at most `max` bytes.
Result<std::vector<std::uint8_t>> update_package_entry(const std::string& path, const std::string& name, std::size_t max);

// Inputs that are not files on this machine (for the engine: a file a
// browser on another computer shares). The provider returns the file for
// such a path, else null; detect(), open() and run() then read it like a
// file on disk. Only file inputs (packages and images), not folders.
using FileProvider = std::function<std::shared_ptr<const RandomAccess>(const std::string& path)>;
// `handles` answers is_provided() by the path alone (an FTP path must not
// open a connection just to be recognised); without it the provider is asked.
void set_file_provider(FileProvider provider, std::function<bool(const std::string& path)> handles = {});
bool is_provided(const std::string& path);

// Outputs that are not files on this machine (for the engine: an FTP
// server). An output there is written front to back as one stream, so only
// formats written strictly in order can go there: folders, exFAT, FFPKG
// and FFPFS (FFPFSC and FPKG go back to earlier parts of the file). Such
// outputs are not resumable: a stopped one starts over.
class OutputStream : public ByteSink {
public:
    // Makes the file final; dropping the stream before this discards it.
    virtual Status commit() = 0;
};
struct OutputProvider {
    std::function<bool(const std::string& path)> handles;
    std::function<Result<std::unique_ptr<OutputStream>>(const std::string& path, bool overwrite)> create;
    std::function<Status(const std::string& path)> make_directory; // fine if it exists
    std::function<bool(const std::string& path)> exists;
};
void set_output_provider(OutputProvider provider);
bool is_output_provided(const std::string& path);
bool output_exists(const std::string& path); // provided or on disk

// An opened input: always a file tree, plus the raw image when there is one.
struct Input {
    Format format;
    std::string path;
    std::unique_ptr<tree::Source> tree;
    std::shared_ptr<const RandomAccess> image; // exFAT/UFS2/PFS image or FFPFSC payload; null for folders and FPKG
    std::optional<ffpfsc::Info> ffpfsc;        // FFPFSC inputs only
    bool image_is_ufs2 = false;                // the image is UFS2 rather than exFAT
    bool image_is_pfs = false;                 // the image is PFS rather than exFAT
    std::string detail;                        // e.g. the FPKG layout dialect
};
// `passcode` is used for FPKG inputs (default: 32 zeros).
// `closing`: a folder input is a running game's tree (tree::open_folder).
Result<Input> open(const std::string& path, const std::string& passcode = std::string(32, '0'),
                   std::shared_ptr<const std::atomic<bool>> closing = nullptr);

struct Options {
    // Rebuild the exFAT image from the file tree instead of copying the
    // existing image byte for byte. Rebuilt images use the deterministic
    // MkPFS/PS5PKGTool layout (and refresh ampr_emu.index).
    bool rebuild = false;
    bool overwrite = false;
    std::string passcode = std::string(32, '0'); // FPKG inputs
    exfat::BuildOptions exfat;
    ffpfsc::BuildOptions ffpfsc;
    // FFPKG output. An empty volume name becomes the title ID (else the output name).
    ufs2::BuildOptions ufs2;
    // .ffpfs output takes its block size, time stamp and case mode from
    // `ffpfsc` (pfs_block_size, build_timestamp, case_insensitive).
    // Pack the tree into LZ4 asset packs on the way (folder, exFAT and FFPFSC
    // outputs; images are rebuilt).
    std::optional<lz4pack::PackOptions> lz4;
    // Or into zstd packs (ampr-emu-ng's; zstdpack.hpp), on the way to any
    // output but FPKG. An LZ4- or zstd-packed input is unpacked first and its
    // files chosen afresh (as ps5-dump-forge does). Not resumable yet.
    std::optional<zstdpack::PackOptions> zstd;
    // FPKG output: keys_folder is required; `overwrite` comes from above.
    fpkg::build::PackageOptions fpkg;
    // FPKG output of a PS4 game (sce_sys/param.sfo, no param.json): a PS4
    // package; keys_file is required. Without its own timestamp, it takes
    // ffpfsc.build_timestamp.
    fpkg::ps4::PackageOptions fpkg_ps4;
    // Resumable output (every target, LZ4 packing included; see resume.hpp).
    resume::Session* resume = nullptr;
    // Serve LZ4-packed files as ordinary files again (drops the packs).
    bool lz4_unpack = false;
    // Serve zstd-packed files as ordinary files again (drops the packs).
    bool zstd_unpack = false;
    // ampr_emu's libSceAmpr.sprx (ampr_emu.hpp), added to the game's fakelib
    // folder when eboot.bin imports libSceAmpr and the game ships none. Every
    // output but FPKG (an installed package has the console's own APR); LZ4
    // packing adds its runtime by itself. Images are then rebuilt.
    std::shared_ptr<const RandomAccess> ampr_emulator;
    bool ampr_emulator_always = false; // add it even when the game does not seem to need it
    // FPKG output of a PS5 game is clean by default (issue #7): installed, it
    // reads with the console's own APR, so an AMPR emulator the input carries
    // (ampr_emu.hpp's strip) is left out and its LZ4 or zstd packs unpacked.
    // `keep_ampr_emulator` packages the game as it is; LZ4 packing (`lz4`)
    // keeps it too, since the packs need their runtime.
    bool keep_ampr_emulator = false;
    // FPKG output: a game's own PlayGo chunks are kept in the layout the
    // console's installer takes (PackageOptions::console_playgo): a game that
    // asks PlayGo about its chunks finds them (NOTES 2026-12-04; with one
    // chunk, a game could not resume its save). `keep_playgo_chunks` keeps
    // them as img_create writes them instead (round trips against
    // fpkg-build; the installer refuses that with more than one), and
    // `one_playgo_chunk` makes them one (single_playgo_chunk, 0.8.0's way).
    bool keep_playgo_chunks = false;
    bool one_playgo_chunk = false;
    // FPKG output: an AES-XTS outer PFS as img_create writes it (the console
    // does not mount it; PackageOptions::plaintext_outer off). Round trips.
    bool encrypt_outer_pfs = false;
    // FPKG output of a PS5 game with no package file: called, instead of
    // write_package, with the tree prepared as for a package and the options
    // it would be written with (the output path then only names the format;
    // nothing is written there). The engine streams it to the installer.
    std::function<Result<fpkg::build::PackageResult>(const tree::Source&, const tree::Node&, const fpkg::build::PackageOptions&,
                                                     const ProgressFn&)>
        package_writer;
    // Serve a PS5 game's unsigned executables (plain ELF) as fake-signed SELFs
    // (fself.hpp): the console refuses to start them otherwise. FPKG output
    // signs its modules as img_create does (ProsperoPkgTool's flavour).
    bool fake_sign = true;
    // Encode sce_sys/pic*.dds again as BC1 from their PNGs (dds.hpp): half
    // the size; a console test showed the home screen takes them. PS5 games.
    bool bc1_pictures = false;
    // Turn a running game's encrypted executables (eboot.bin, sce_module/*.prx)
    // back into plain ELFs on the way (self_extract.hpp): the console decrypts
    // them through this callback. Set only on the PS5, and only folder inputs
    // (a mounted game under /mnt/sandbox/pfsmnt/...) have the real paths it
    // needs. `decrypt_self_signing`: fake-signed as ps5-app-dumper's elf2fself
    // does, or kept as plain ELFs (fake_sign then leaves them alone too).
    self_extract::Decryptor decrypt_self;
    self_extract::Signing decrypt_self_signing = self_extract::Signing::elf2fself;
    // The input folder is a running game's tree: read with a file handle per
    // read, and not at all once this turns true (its game is closing).
    std::shared_ptr<const std::atomic<bool>> input_closing;
    // Files to add (or replace) under the game's sce_sys/. A running-game dump
    // uses it for the param.json, icon and pics that live in /user/appmeta, not
    // in the mounted tree. Name (no path) -> contents.
    std::vector<std::pair<std::string, std::shared_ptr<const RandomAccess>>> sce_sys_files;
    // The game's update (a dump folder, image or package of it), merged into
    // the input before anything else (game_update.hpp): the output is the
    // game at the update's version. Packed inputs are unpacked to merge them.
    std::string update;
};

// What merging an update did (Options::update).
struct UpdateReport {
    std::string base_version;
    std::string update_version;
    std::uint64_t replaced = 0;
    std::uint64_t added = 0;
    std::vector<std::string> left_out;
    std::vector<std::string> kept_base;
};

struct Report {
    Format from = Format::folder;
    Format to = Format::folder;
    std::string method; // what was done, for the user
    std::string detail; // e.g. FFPFSC inner name
    std::optional<lz4pack::PackStats> lz4; // set when packing
    std::string lz4_config_toml;            // the pack configuration, as ampr_pack.py TOML
    std::vector<std::string> lz4_forced_loose;
    std::optional<zstdpack::PackStats> zstd; // set when packing into zstd packs
    std::vector<std::string> warnings;
    bool resumable = false; // the session was used
    bool ampr_needed = false;       // the game imports libSceAmpr and ships no emulator
    bool ampr_emulator_added = false;
    std::string ampr_emulator_path; // where it went, e.g. "fakelib/libSceAmpr.sprx"
    std::vector<std::string> ampr_removed; // FPKG output: emulator files left out (keep_ampr_emulator)
    // FPKG output (PS5): an Unreal game's Saved/ folders (<name>/saved/ beside
    // <name>/content/), written at run time on a writable image and never in a
    // shipped game. Installed, /app0 is read-only and the console's kernel never
    // returns from the game's unlink() of such a file at start (NOTES,
    // 2026-12-03): the game hangs at its splash screen.
    std::vector<std::string> runtime_removed;
    std::string title_id;           // from sce_sys/param.json, when it has one
    std::vector<std::string> fake_signed; // executables served as fake-signed SELFs
    std::size_t fake_sign_index_records = 0;
    std::vector<std::string> bc1_pictures; // re-encoded as BC1 (bc1_pictures)
    std::uint64_t bc1_saved = 0;           // bytes they lost
    std::vector<std::string> decrypted_self; // encrypted executables turned into plain ELF (decrypt_self)
    std::vector<std::string> sce_sys_added;  // files added under sce_sys (sce_sys_files)
    std::optional<UpdateReport> update;      // set when an update was merged (Options::update) // ampr_emu.index records set to their SELF sizes
};

Result<Report> run(const std::string& input, const std::string& output, Format to, const Options& options = {},
                   const ProgressFn& progress = {});

// Compares the files of two inputs byte for byte. LZ4- and zstd-packed inputs are
// unpacked first; ampr_emu.index is ignored (outputs rebuild it).
struct Comparison {
    std::uint64_t files = 0; // compared (present in both)
    std::uint64_t bytes = 0;
    std::vector<std::string> only_in_a;
    std::vector<std::string> only_in_b;
    std::vector<std::string> different; // size or content
    bool same() const { return only_in_a.empty() && only_in_b.empty() && different.empty(); }
};
Result<Comparison> compare(const std::string& a, const std::string& b, const std::string& passcode = std::string(32, '0'),
                           const ProgressFn& progress = {});

// The same check by digests: each side can be worked out where its files are
// (another engine) and only the lists compared. Every file of the game at
// `path` (any format, LZ4 and zstd packs unpacked, ampr_emu.index left out, as
// compare() does) with its size and SHA-256, sorted by path.
struct FileDigest {
    std::string path;
    std::uint64_t size = 0;
    std::array<std::uint8_t, 32> sha256{};
};
Result<std::vector<FileDigest>> digest_tree(const std::string& path, const std::string& passcode = std::string(32, '0'),
                                            const ProgressFn& progress = {});
Comparison compare_digests(const std::vector<FileDigest>& a, const std::vector<FileDigest>& b);
// As text, one "sha256-hex size path" line each ('%', CR and LF in paths as
// %25, %0A, %0D), and back.
std::string digests_to_text(const std::vector<FileDigest>& list);
Result<std::vector<FileDigest>> digests_from_text(const std::string& text);

// Paths a game names that exist in it only with other letter case. An image
// (exFAT) finds them whatever their case; a file system that compares names
// exactly does not. Strings are taken from the executables (eboot.bin,
// .prx, .sprx, .elf) and small text files (.json, .xml, .ini, ...), ASCII
// and UTF-16; '\\' is read as '/', and "/app0/", "app0:/" and the like are
// dropped. A string is looked up whole and by its last one to three parts
// (a path relative to some folder), and its folders one by one (a path put
// together at run time). Paths built from pieces elsewhere are not found.
struct CaseMismatch {
    std::string wanted; // as the game names it
    std::string found;  // a path of the game that matches it ignoring case
    std::string source; // the file it was named in (the first)
    std::uint32_t sources = 0;
};
struct CaseScan {
    std::uint64_t files_read = 0;
    std::uint64_t bytes_read = 0;
    std::uint64_t paths_checked = 0; // strings that looked like paths
    std::uint64_t exact = 0;         // of those, found with the same case
    std::vector<CaseMismatch> mismatches;
};
Result<CaseScan> case_scan(const std::string& path, const std::string& passcode = std::string(32, '0'),
                           const ProgressFn& progress = {});

} // namespace alembic::convert
