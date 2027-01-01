#include <algorithm>
#include "block_device.h"

CachedDevice::Line* CachedDevice::find(uint64_t index) {
    auto it = map_.find(index);
    if (it == map_.end()) return nullptr;
    lines_.splice(lines_.begin(), lines_, it->second);
    return &lines_.front();
}

// How many lines to fetch for a miss at `index`: more each time a sequential run continues.
size_t CachedDevice::readAhead(uint64_t index) {
    for (Stream& s : streams_) {
        if (!s.run || s.next != index) continue;
        s.run = std::min(s.run * 2, kMaxRun);
        s.next = index + s.run;
        return s.run;
    }
    streams_[nextStream_++ % 4] = {index + 1, 1};
    return 1;
}

int CachedDevice::load(uint64_t index, size_t want, Line** out) {
    if ((*out = find(index))) return 0;
    const uint64_t last = (size() - 1) / kLine;
    size_t n = std::min({std::max(readAhead(index), want), kMaxRun, std::max<size_t>(maxLines_ / 2, 1)});
    n = (size_t)std::min<uint64_t>(n, last - index + 1);
    for (size_t i = 1; i < n; i++) if (map_.count(index + i)) n = i;

    std::vector<uint8_t> data;
    int r;
    for (;; n = 1) {
        const uint64_t at = index * kLine;
        const size_t len = (size_t)std::min<uint64_t>(n * kLine, size() - at);
        if (overlapsJoined(at, len) && (r = settle())) return r;
        data.resize(len);
        r = parent_.read(at, data.data(), len);
        if (!r) break;
        if (n == 1 || r == -ENODEV) return r;  // otherwise the bad sector may be in the part read ahead
    }
    while (!lines_.empty() && lines_.size() + n > maxLines_) {
        map_.erase(lines_.back().index);
        lines_.pop_back();
    }
    for (size_t i = n; i-- > 0;) {
        auto from = data.begin() + i * kLine;
        auto to = data.size() > (i + 1) * kLine ? from + kLine : data.end();
        lines_.push_front({index + i, std::vector<uint8_t>(from, to)});
        map_[index + i] = lines_.begin();
    }
    *out = &lines_.front();
    return 0;
}

int CachedDevice::read(uint64_t off, void* buf, size_t len) {
    if (off > size() || len > size() - off) return -EINVAL;
    auto* out = static_cast<uint8_t*>(buf);
    while (len) {
        const uint64_t index = off / kLine;
        const size_t in = off % kLine;
        // Long uncached runs bypass the cache: file contents would only evict metadata.
        if (!in && len >= kLine * kMaxRun / 2) {
            size_t run = 0;
            while (len - run >= kLine && !map_.count(index + run / kLine)) run += kLine;
            if (run >= kLine * kMaxRun / 2) {
                int r = overlapsJoined(off, run) ? settle() : 0;
                if (r || (r = parent_.read(off, out, run))) return r;
                off += run; out += run; len -= run;
                continue;
            }
        }
        Line* line;
        if (int r = load(index, (in + len + kLine - 1) / kLine, &line)) return r;
        const size_t n = std::min(len, line->data.size() - in);
        memcpy(out, line->data.data() + in, n);
        off += n; out += n; len -= n;
    }
    return 0;
}

void CachedDevice::update(uint64_t off, const uint8_t* buf, size_t len) {
    for (uint64_t i = off / kLine; i <= (off + len - 1) / kLine; i++) {
        auto it = map_.find(i);
        if (it == map_.end()) continue;
        if (!buf) {
            lines_.erase(it->second);
            map_.erase(it);
            continue;
        }
        const uint64_t base = i * kLine;
        const uint64_t from = std::max(off, base);
        const uint64_t to = std::min<uint64_t>(off + len, base + it->second->data.size());
        memcpy(it->second->data.data() + (from - base), buf + (from - off), to - from);
    }
}

int CachedDevice::settle() {
    if (joined_.empty()) return 0;
    const int r = parent_.write(joinedAt_, joined_.data(), joined_.size());
    if (r) update(joinedAt_, nullptr, joined_.size());  // the disk content is now unknown
    joined_.clear();
    return r;
}

int CachedDevice::flush() {
    const int r = settle();
    return r ? r : parent_.flush();
}

// Whole sectors only.
int CachedDevice::put(uint64_t off, const uint8_t* buf, size_t len) {
    const uint64_t end = joinedAt_ + joined_.size();
    if (!joined_.empty() && off >= joinedAt_ && off + len <= end) {
        memcpy(&joined_[off - joinedAt_], buf, len);
        update(off, buf, len);
        return 0;
    }
    if (joined_.empty() || off != end || joined_.size() + len > kJoin) {
        if (int r = settle()) return r;
        if (len >= kJoin) {
            const int r = parent_.write(off, buf, len);
            update(off, r ? nullptr : buf, len);
            return r;
        }
        joinedAt_ = off;
        joined_.reserve(kJoin);
    }
    joined_.insert(joined_.end(), buf, buf + len);
    update(off, buf, len);
    return 0;
}

int CachedDevice::write(uint64_t off, const void* buf, size_t len) {
    if (readOnly()) return -EROFS;
    if (off > size() || len > size() - off) return -EINVAL;
    auto* in = static_cast<const uint8_t*>(buf);
    const uint32_t ss = sectorSize();
    std::vector<uint8_t> sector;
    while (len) {
        const size_t pos = off % ss;
        size_t n;
        int r;
        if (!pos && len >= ss) {
            n = len - len % ss;
            r = put(off, in, n);
        } else {  // part of a sector: read it, patch it, write it back
            n = std::min(len, (size_t)(ss - pos));
            sector.resize(ss);
            if ((r = read(off - pos, sector.data(), ss))) return r;
            memcpy(&sector[pos], in, n);
            r = put(off - pos, sector.data(), ss);
        }
        if (r) return r;
        off += n; in += n; len -= n;
    }
    return 0;
}
