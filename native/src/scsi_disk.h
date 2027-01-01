// A disk behind a USB bridge. Works without root: the caller supplies a transport built on
// the file descriptor Android hands out after the user grants access (usbfs.h).
#pragma once
#include <atomic>
#include <functional>
#include <string>
#include "block_device.h"

class UsbTransport {
public:
    virtual ~UsbTransport() = default;
    // Return bytes moved or a negative errno (-EPIPE means the endpoint stalled).
    virtual int bulkOut(const void* data, int len, int timeoutMs) = 0;
    virtual int bulkIn(void* data, int len, int timeoutMs) = 0;
    virtual int clearHalt(bool in) = 0;
    virtual int massStorageReset() = 0;
    virtual int maxLun() { return 0; }  // docks with several bays have one unit per bay
    /**
     * A reset of the USB link hands the drive back to the phone's own driver although it was
     * never unplugged. Takes it over again; fails if the drive is really gone.
     */
    virtual int reclaim() { return -ENODEV; }
    /** Whether execute() is to be used in place of the calls above. */
    virtual bool carriesCommands() const { return false; }
    virtual int execute(const uint8_t* /*cdb*/, int /*cdbLen*/, uint8_t /*lun*/, bool /*in*/, void* /*data*/, uint32_t /*len*/,
                        uint32_t* /*moved*/, uint8_t* /*status*/, uint8_t* /*sense, 18 bytes*/, int /*timeoutMs*/) { return -ENOSYS; }
};

class ScsiDisk : public BlockDevice {
    static constexpr int kReclaims = 4;

public:
    explicit ScsiDisk(UsbTransport& usb, uint8_t lun = 0)
        : usb_(usb), lun_(lun), most_(usb.carriesCommands() ? 256 * 1024 : 512 * 1024) {}
    /**
     * Waits for a hard disk to start. -EHOSTDOWN: the enclosure doesn't answer; -ETIMEDOUT: it
     * does, but its disk never started; -ENOMEDIUM: it says there is no disk.
     */
    int init();
    std::function<void(const char*)> trace;  // told about every failed command
    int patienceMs = 60000;        // for a disk that is starting
    int mediumPatienceMs = 20000;  // some enclosures say "no disk" until it has started
    int reclaims = kReclaims;      // link resets to put up with before there is real progress
    int read(uint64_t off, void* buf, size_t len) override;
    int write(uint64_t off, const void* buf, size_t len) override;
    int flush() override;
    uint64_t size() const override { return blocks_ * blockSize_; }
    uint32_t sectorSize() const override { return blockSize_; }
    const std::string& name() const { return name_; }
    bool rotational() const { return rotational_; }  // known to be a hard disk
    /** Small requests with rests in between, for a port that can hardly feed the disk. */
    static std::atomic<bool> gentle;
    void park();  // stop a hard disk's motor so it is safe to unplug

private:
    enum class Dir { None, In, Out };
    struct Sense { uint8_t key = 0, asc = 0, ascq = 0; };
    int command(const uint8_t* cdb, int cdbLen, Dir dir, void* data, uint32_t len,
                uint32_t* moved, Sense* sense, int timeoutMs = kTimeoutMs);
    int transact(const uint8_t* cdb, int cdbLen, Dir dir, void* data, uint32_t len,
                 uint32_t* moved, uint8_t* status, int timeoutMs);
    int execute(const uint8_t* cdb, int cdbLen, Dir dir, void* data, uint32_t len,
                uint32_t* moved, uint8_t* status, uint8_t* sense, int timeoutMs);
    int transfer(Dir dir, uint64_t off, uint8_t* buf, size_t len);
    int waitReady(int mediumMs = 0);
    int readCapacity();
    void detectRotation();
    void recover();
    int lost(int r);
    void note(const char* what, int cdb0, int r, const Sense* sense = nullptr);

    static constexpr int kTimeoutMs = 30000;  // a sleeping hard disk needs time to spin up
    UsbTransport& usb_;
    uint8_t lun_;
    uint32_t most_;  // bytes per command
    int good_ = 0;  // commands since the last link reset
    uint32_t tag_ = 1;
    uint32_t blockSize_ = 512;
    uint64_t blocks_ = 0;
    uint32_t chunk_ = 256 * 1024;  // bytes per USB request; halved if the phone can't allocate it
    bool rotational_ = false;
    std::string name_;
};
