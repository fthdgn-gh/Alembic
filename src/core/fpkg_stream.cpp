// SPDX-License-Identifier: GPL-3.0-or-later
// A package built as a stream (fpkg_build.hpp, "A package as a stream"): the
// three runs of the same deterministic build that let the console's
// installer read a package which is never a file.
#include "alembic/fpkg_build.hpp"

#include "alembic/bytes.hpp"

#include <algorithm>

namespace alembic::fpkg::build {

namespace {

constexpr std::size_t kBlock = 0x10000; // playgo-chunk.crc's unit

void append_crc(std::vector<std::uint8_t>& out, Bytes block) {
    std::uint8_t c[4];
    put_u32(c, crypto::crc32c(block));
    out.insert(out.end(), c, c + 4);
}

void append_crcs(std::vector<std::uint8_t>& out, Bytes data) {
    for (std::size_t at = 0; at < data.size(); at += kBlock) append_crc(out, data.subspan(at, std::min(kBlock, data.size() - at)));
}

// The PFS as it goes by: the CRC32C of each 64 KiB block and its length.
class CrcSink final : public ByteSink {
public:
    Status write(Bytes data) override {
        length_ += data.size();
        while (!data.empty()) {
            if (partial_.empty() && data.size() >= kBlock) {
                append_crc(crcs_, data.first(kBlock));
                data = data.subspan(kBlock);
                continue;
            }
            const std::size_t n = std::min(data.size(), kBlock - partial_.size());
            partial_.insert(partial_.end(), data.begin(), data.begin() + static_cast<std::ptrdiff_t>(n));
            data = data.subspan(n);
            if (partial_.size() == kBlock) {
                append_crc(crcs_, partial_);
                partial_.clear();
            }
        }
        return {};
    }
    // The CRCs of every block written (a last short one included).
    const std::vector<std::uint8_t>& close() {
        if (!partial_.empty()) {
            append_crc(crcs_, partial_);
            partial_.clear();
        }
        return crcs_;
    }
    std::uint64_t length() const { return length_; }

private:
    std::vector<std::uint8_t> crcs_, partial_;
    std::uint64_t length_ = 0;
};

// The PFS into a SHA3 that already holds the header (on a helper thread).
class Sha3Sink final : public ByteSink {
public:
    Sha3Sink(Bytes header, bool background) : hasher_(background) { hasher_.update(hash_, header); }
    Status write(Bytes data) override {
        length_ += data.size();
        hasher_.update(hash_, data);
        return {};
    }
    crypto::Digest finish(Bytes cnt) {
        hasher_.update(hash_, cnt);
        hasher_.wait();
        return hash_.finish();
    }
    std::uint64_t length() const { return length_; }

private:
    crypto::Sha3_256 hash_;
    crypto::BackgroundSha3 hasher_;
    std::uint64_t length_ = 0;
};

// Passes its bytes on and checks each 64 KiB block's CRC32C against the
// first run's (a source that reads differently each time: the installer's
// CRC check would refuse the package part way).
class CrcCheck final : public ByteSink {
public:
    CrcCheck(ByteSink& to, const std::vector<std::uint8_t>& expected) : to_(to), expected_(expected) {}
    Status write(Bytes data) override {
        ALEMBIC_TRY(to_.write(data));
        length_ += data.size();
        while (!data.empty()) {
            const std::size_t n = std::min(data.size(), kBlock - partial_.size());
            if (partial_.empty() && n == kBlock) {
                ALEMBIC_TRY(check(data.first(kBlock)));
            } else {
                partial_.insert(partial_.end(), data.begin(), data.begin() + static_cast<std::ptrdiff_t>(n));
                if (partial_.size() == kBlock) {
                    ALEMBIC_TRY(check(partial_));
                    partial_.clear();
                }
            }
            data = data.subspan(n);
        }
        return {};
    }
    Status close() {
        if (partial_.empty()) return {};
        Status s = check(partial_);
        partial_.clear();
        return s;
    }
    std::uint64_t length() const { return length_; }

private:
    Status check(Bytes block) {
        const std::uint64_t at = block_ * 4;
        ++block_;
        if (at + 4 > expected_.size()) return make_error(Errc::invalid_data, "the package came out longer than its first run");
        if (crypto::crc32c(block) != get_u32(expected_.data() + at))
            return make_error(Errc::invalid_data, "the game's files read differently from the first pass (package bytes " +
                                                      std::to_string((block_ - 1) * kBlock + 0x10000) + " to " +
                                                      std::to_string((block_ - 1) * kBlock + 0x10000 + block.size()) +
                                                      "): the installer would refuse it");
        return {};
    }
    ByteSink& to_;
    const std::vector<std::uint8_t>& expected_;
    std::vector<std::uint8_t> partial_;
    std::uint64_t block_ = 0, length_ = 0;
};

Error changed(const char* what) {
    return make_error(Errc::invalid_data, std::string("the package came out differently from its first run (") + what + ")");
}

bool same(Bytes a, const std::vector<std::uint8_t>& b) { return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin()); }

} // namespace

Result<StreamedPackage> plan_streamed_package(const tree::Source& source, const tree::Node& root, const PackageOptions& options,
                                              const ProgressFn& progress, const ProgressFn& second_progress) {
    StreamedPackage plan;
    // The first run checks which files are executables and hashes them; the
    // others reuse that.
    PackageOptions shared = options;
    if (!shared.known_files) shared.known_files = std::make_shared<KnownFiles>();
    plan.known_files = shared.known_files;

    // Run 1: the header and SC (and the CRCs, which need nothing else).
    std::vector<std::uint8_t> crc;
    {
        CrcSink sink;
        PackageStream s;
        s.pfs = &sink;
        s.checksums = [&](Bytes header, Bytes cnt, std::uint64_t mount_length)
            -> Result<std::pair<std::vector<std::uint8_t>, crypto::Digest>> {
            crc.clear();
            append_crcs(crc, header);
            const std::vector<std::uint8_t>& pfs = sink.close();
            crc.insert(crc.end(), pfs.begin(), pfs.end());
            plan.pfs_crcs = pfs;
            append_crcs(crc, cnt);
            if (header.size() + sink.length() + cnt.size() != mount_length) return changed("lengths");
            return std::make_pair(crc, crypto::Digest{}); // the SHA3 waits for run 2
        };
        s.finish = [&](std::vector<std::uint8_t> header, std::vector<std::uint8_t> cnt, std::vector<std::uint8_t>) -> Status {
            plan.header = std::move(header);
            plan.cnt = std::move(cnt);
            plan.pfs_length = sink.length();
            return {};
        };
        ALEMBIC_ASSIGN(plan.result, stream_package(source, root, shared, s, progress));
    }

    // Run 2: SHA3 of header + PFS + SC, which the SI carries.
    {
        Sha3Sink sink(plan.header, options.threads != 1);
        CrcCheck checked(sink, plan.pfs_crcs);
        PackageStream s;
        s.pfs = &checked;
        s.checksums = [&](Bytes header, Bytes cnt, std::uint64_t) -> Result<std::pair<std::vector<std::uint8_t>, crypto::Digest>> {
            ALEMBIC_TRY(checked.close());
            if (!same(header, plan.header)) return changed("header");
            if (!same(cnt, plan.cnt)) return changed("SC");
            if (sink.length() != plan.pfs_length) return changed("PFS length");
            return std::make_pair(crc, sink.finish(cnt));
        };
        s.finish = [&](std::vector<std::uint8_t>, std::vector<std::uint8_t>, std::vector<std::uint8_t> si) -> Status {
            plan.si = std::move(si);
            return {};
        };
        ALEMBIC_ASSIGN(PackageResult second, stream_package(source, root, shared, s, second_progress ? second_progress : progress));
        if (second.package_length != plan.length()) return changed("length");
    }
    return plan;
}

Status stream_package_pfs(const tree::Source& source, const tree::Node& root, const PackageOptions& options,
                          const StreamedPackage& plan, ByteSink& pfs, const ProgressFn& progress) {
    CrcCheck sink(pfs, plan.pfs_crcs);
    PackageStream s;
    s.pfs = &sink;
    s.checksums = [&](Bytes header, Bytes cnt, std::uint64_t mount_length) -> Result<std::pair<std::vector<std::uint8_t>, crypto::Digest>> {
        ALEMBIC_TRY(sink.close());
        if (!same(header, plan.header)) return changed("header");
        if (!same(cnt, plan.cnt)) return changed("SC");
        if (sink.length() != plan.pfs_length) return changed("PFS length");
        // Only the parts above matter here; the SI is the plan's.
        return std::make_pair(std::vector<std::uint8_t>(static_cast<std::size_t>((mount_length + kBlock - 1) / kBlock * 4), 0),
                              crypto::Digest{});
    };
    s.finish = [](std::vector<std::uint8_t>, std::vector<std::uint8_t>, std::vector<std::uint8_t>) -> Status { return {}; };
    PackageOptions shared = options;
    if (!shared.known_files) shared.known_files = plan.known_files;
    ALEMBIC_ASSIGN(PackageResult r, stream_package(source, root, shared, s, progress));
    (void)r;
    return {};
}

} // namespace alembic::fpkg::build
