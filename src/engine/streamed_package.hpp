// SPDX-License-Identifier: GPL-3.0-or-later
// A package the console's installer reads while it is built (fpkg_build.hpp,
// "A package as a stream"): the header, SC and SI from the first two runs,
// in memory; the PFS from a window the third run fills as the installer
// reads it front to back (two 18 MiB ranges in flight, NOTES 2026-10-31).
// The third run waits while it is far enough ahead; a read waits for bytes
// not made yet, and fails for bytes already let go.
#pragma once

#include "alembic/fpkg_build.hpp"
#include "alembic/io.hpp"

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace alembic::engine {

class PfsWindow final : public ByteSink {
public:
    // `ahead`: how far the build may run past what was read; `behind`: how
    // much already read is kept (a range still being read while the next is).
    PfsWindow(std::uint64_t length, std::size_t ahead = 64u << 20, std::size_t behind = 48u << 20);

    // The build's side.
    Status write(Bytes data) override;
    void finish(Status status); // the build is over (an error stops the readers)

    // The installer's side (offsets within the PFS).
    Status read(std::uint64_t offset, MutableBytes out);

    // Stops both sides (the job was cancelled, or the installer went away).
    void cancel(const std::string& why);

    std::uint64_t made() const;
    // Why a read was refused (it went back further than `behind`), "" if none:
    // the installer gets the same answer on every retry, so the job fails at once.
    std::string refused() const;

private:
    std::uint64_t floor_locked() const;

    const std::uint64_t length_;
    const std::size_t ahead_, behind_;
    std::vector<std::uint8_t> ring_; // [base_, end_) at their offsets modulo its size
    std::uint64_t base_ = 0, end_ = 0, read_high_ = 0;
    bool finished_ = false;
    Status status_;
    std::string refused_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
};

// The whole package as the installer sees it.
class StreamedPackageReader final : public RandomAccess {
public:
    StreamedPackageReader(std::shared_ptr<const fpkg::build::StreamedPackage> plan, std::shared_ptr<PfsWindow> pfs)
        : plan_(std::move(plan)), pfs_(std::move(pfs)) {}
    Result<std::uint64_t> size() const override { return plan_->length(); }
    Status read_at(std::uint64_t offset, MutableBytes out) const override;

private:
    std::shared_ptr<const fpkg::build::StreamedPackage> plan_;
    std::shared_ptr<PfsWindow> pfs_;
};

} // namespace alembic::engine
