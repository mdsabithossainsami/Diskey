// Sector-addressed storage used by every layer (USB disk, partition, BitLocker, cache).
#pragma once
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <list>
#include <memory>
#include <unordered_map>
#include <vector>

// All calls return 0 on success or a negative errno.
class BlockDevice {
public:
    virtual ~BlockDevice() = default;
    // Offset and length must be multiples of sectorSize(), except on CachedDevice.
    virtual int read(uint64_t off, void* buf, size_t len) = 0;
    virtual int write(uint64_t off, const void* buf, size_t len) = 0;
    virtual int flush() = 0;
    virtual uint64_t size() const = 0;
    virtual uint32_t sectorSize() const = 0;
    virtual bool readOnly() const { return false; }

protected:
    int checkRange(uint64_t off, size_t len) const {
        if (off > size() || len > size() - off) return -EINVAL;
        return (off % sectorSize() || len % sectorSize()) ? -EINVAL : 0;
    }
};

// A partition: a window onto a larger device. Does not own the parent.
class SliceDevice : public BlockDevice {
public:
    SliceDevice(BlockDevice& parent, uint64_t start, uint64_t length)
        : parent_(parent), start_(start), length_(length) {}
    int read(uint64_t off, void* buf, size_t len) override {
        if (int r = checkRange(off, len)) return r;
        return parent_.read(start_ + off, buf, len);
    }
    int write(uint64_t off, const void* buf, size_t len) override {
        if (int r = checkRange(off, len)) return r;
        return parent_.write(start_ + off, buf, len);
    }
    int flush() override { return parent_.flush(); }
    uint64_t size() const override { return length_; }
    uint32_t sectorSize() const override { return parent_.sectorSize(); }
    bool readOnly() const override { return parent_.readOnly(); }

private:
    BlockDevice& parent_;
    uint64_t start_, length_;
};

// Byte-addressed LRU cache with read-ahead. Writes that continue one another are joined into
// one large transfer, which matters on hard disks; they are never reordered. settle() is
// called after every filesystem operation, so nothing is left in RAM if the cable is pulled.
class CachedDevice : public BlockDevice {
public:
    explicit CachedDevice(BlockDevice& parent, size_t maxLines = 512)
        : parent_(parent), maxLines_(maxLines) {}
    int read(uint64_t off, void* buf, size_t len) override;
    int write(uint64_t off, const void* buf, size_t len) override;
    int flush() override;
    int settle();  // hand joined writes to the disk
    uint64_t size() const override { return parent_.size(); }
    uint32_t sectorSize() const override { return parent_.sectorSize(); }
    bool readOnly() const override { return parent_.readOnly(); }

private:
    static constexpr size_t kLine = 64 * 1024;
    static constexpr size_t kMaxRun = 16;            // read-ahead limit, in lines
    static constexpr size_t kJoin = 1024 * 1024;     // joined write limit, in bytes
    struct Line {
        uint64_t index;
        std::vector<uint8_t> data;
    };
    struct Stream { uint64_t next = 0; size_t run = 0; };
    using LineList = std::list<Line>;
    Line* find(uint64_t index);
    int load(uint64_t index, size_t want, Line** out);
    size_t readAhead(uint64_t index);
    int put(uint64_t off, const uint8_t* buf, size_t len);
    void update(uint64_t off, const uint8_t* buf, size_t len);  // buf == nullptr drops the lines
    bool overlapsJoined(uint64_t off, uint64_t len) const {
        return !joined_.empty() && off < joinedAt_ + joined_.size() && joinedAt_ < off + len;
    }

    BlockDevice& parent_;
    size_t maxLines_;
    LineList lines_;
    std::unordered_map<uint64_t, LineList::iterator> map_;
    Stream streams_[4];
    unsigned nextStream_ = 0;
    std::vector<uint8_t> joined_;
    uint64_t joinedAt_ = 0;
};
