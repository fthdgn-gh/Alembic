// SPDX-License-Identifier: GPL-3.0-or-later
#include "streamed_package.hpp"

#include <algorithm>
#include <cstring>

namespace alembic::engine {

PfsWindow::PfsWindow(std::uint64_t length, std::size_t ahead, std::size_t behind, std::chrono::milliseconds pin)
    : length_(length), ahead_(ahead), behind_(behind), pin_(pin), ring_(ahead + behind) {}

namespace {
constexpr std::size_t kMaxCursors = 64;
// What a cursor keeps below its end: a response read up to there may have
// reached the installer only in part (the rest was in socket buffers when it
// broke off), and the installer asks again from what it received. One of its
// ranges (18 MiB) covers that; the rehearsal (tools/streamed/installer.py)
// failed with the cursor's end alone.
constexpr std::uint64_t kCursorSlack = 18u << 20;
}

void PfsWindow::prune_locked() const {
    const auto now = std::chrono::steady_clock::now();
    std::erase_if(cursors_, [&](const Cursor& c) { return now - c.last > pin_; });
    // One whose end another has read past: its continuation was read (the next range).
    std::vector<bool> drop(cursors_.size(), false);
    for (std::size_t i = 0; i < cursors_.size(); ++i)
        for (std::size_t j = 0; j < cursors_.size() && !drop[i]; ++j)
            if (i != j && !drop[j] && cursors_[j].start <= cursors_[i].end && cursors_[i].end < cursors_[j].end) drop[i] = true;
    std::size_t k = 0;
    for (std::size_t i = 0; i < cursors_.size(); ++i)
        if (!drop[i]) cursors_[k++] = cursors_[i];
    cursors_.resize(k);
}

// Below this nothing will be read again: what was read, less `behind`, and
// nothing a live cursor goes on from.
std::uint64_t PfsWindow::floor_locked() const {
    prune_locked();
    std::uint64_t f = read_high_ > behind_ ? read_high_ - behind_ : std::uint64_t{0};
    for (const Cursor& c : cursors_) f = std::min(f, std::max(c.start, c.end > kCursorSlack ? c.end - kCursorSlack : 0));
    return std::max(base_, f);
}

Status PfsWindow::write(Bytes data) {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!data.empty()) {
        if (!status_.ok()) return status_;
        if (end_ + data.size() > length_) {
            status_ = make_error(Errc::invalid_data, "the package's PFS came out longer than planned");
            changed_.notify_all();
            return status_;
        }
        // Room: the ring holds [floor, end); wait for the readers to move on
        // (looking again each second: a cursor that went quiet stops holding it).
        while (status_.ok() && end_ - floor_locked() >= ring_.size()) changed_.wait_for(lock, std::chrono::seconds(1));
        if (!status_.ok()) return status_;
        base_ = floor_locked();
        const std::size_t room = ring_.size() - static_cast<std::size_t>(end_ - base_);
        std::size_t n = std::min(data.size(), room);
        // Copy in at most two pieces (the ring wraps).
        for (std::size_t done = 0; done < n;) {
            const std::size_t at = static_cast<std::size_t>((end_ + done) % ring_.size());
            const std::size_t piece = std::min(n - done, ring_.size() - at);
            std::memcpy(ring_.data() + at, data.data() + done, piece);
            done += piece;
        }
        end_ += n;
        data = data.subspan(n);
        changed_.notify_all();
    }
    return {};
}

void PfsWindow::finish(Status status) {
    std::lock_guard<std::mutex> lock(mutex_);
    finished_ = true;
    if (status_.ok() && !status.ok()) status_ = status;
    if (status_.ok() && end_ != length_) status_ = make_error(Errc::invalid_data, "the package's PFS came out shorter than planned");
    changed_.notify_all();
}

void PfsWindow::cancel(const std::string& why) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (status_.ok()) status_ = make_error(Errc::cancelled, why);
    changed_.notify_all();
}

std::string PfsWindow::refused() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return refused_;
}

std::uint64_t PfsWindow::made() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return end_;
}

Status PfsWindow::read(std::uint64_t offset, MutableBytes out) {
    if (offset + out.size() > length_) return make_error(Errc::invalid_argument, "a read past the package's PFS");
    std::unique_lock<std::mutex> lock(mutex_);
    changed_.wait(lock, [&] { return !status_.ok() || end_ >= offset + out.size(); });
    if (end_ < offset + out.size()) return status_;
    if (offset < base_) {
        if (refused_.empty())
            refused_ = "the installer went back to a part of the package already sent (PFS offset " + std::to_string(offset) +
                       ", kept from " + std::to_string(base_) + ", read up to " + std::to_string(read_high_) + ")";
        return make_error(Errc::unsupported, refused_);
    }
    for (std::size_t done = 0; done < out.size();) {
        const std::size_t at = static_cast<std::size_t>((offset + done) % ring_.size());
        const std::size_t piece = std::min(out.size() - done, ring_.size() - at);
        std::memcpy(out.data() + done, ring_.data() + at, piece);
        done += piece;
    }
    read_high_ = std::max(read_high_, offset + out.size());
    const auto now = std::chrono::steady_clock::now();
    auto it = std::find_if(cursors_.begin(), cursors_.end(), [&](const Cursor& c) { return c.end == offset; });
    if (it != cursors_.end()) {
        it->end = offset + out.size();
        it->last = now;
    } else {
        if (cursors_.size() >= kMaxCursors)
            cursors_.erase(std::min_element(cursors_.begin(), cursors_.end(),
                                            [](const Cursor& a, const Cursor& b) { return a.last < b.last; }));
        cursors_.push_back({offset, offset + out.size(), now});
    }
    prune_locked();
    changed_.notify_all();
    return {};
}

Status StreamedPackageReader::read_at(std::uint64_t offset, MutableBytes out) const {
    const fpkg::build::StreamedPackage& p = *plan_;
    const std::uint64_t pfs_at = p.header.size(), cnt_at = pfs_at + p.pfs_length, si_at = cnt_at + p.cnt.size(), end = si_at + p.si.size();
    if (offset + out.size() > end) return make_error(Errc::invalid_argument, "a read past the package");
    auto copy = [&](const std::vector<std::uint8_t>& part, std::uint64_t at, std::uint64_t off, MutableBytes dst) {
        std::memcpy(dst.data(), part.data() + (off - at), dst.size());
    };
    while (!out.empty()) {
        std::size_t n;
        if (offset < pfs_at) {
            n = static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), pfs_at - offset));
            copy(p.header, 0, offset, out.first(n));
        } else if (offset < cnt_at) {
            n = static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), cnt_at - offset));
            ALEMBIC_TRY(pfs_->read(offset - pfs_at, out.first(n)));
        } else if (offset < si_at) {
            n = static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), si_at - offset));
            copy(p.cnt, cnt_at, offset, out.first(n));
        } else {
            n = out.size();
            copy(p.si, si_at, offset, out.first(n));
        }
        offset += n;
        out = out.subspan(n);
    }
    return {};
}

} // namespace alembic::engine
