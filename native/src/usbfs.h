// Talks to a USB drive through the file descriptor Android hands out, in either of the two
// ways enclosures offer: Bulk-Only Transport, or the newer USB Attached SCSI (UAS).
#pragma once
#include <linux/usbdevice_fs.h>
#include "scsi_disk.h"

// The kernel's structures end in empty arrays, which are not used here
#pragma clang diagnostic ignored "-Wgnu-variable-sized-type-not-at-end"

class UsbfsTransport : public UsbTransport {
public:
    UsbfsTransport(int fd, int interfaceNumber, int alternate, int epIn, int epOut)
        : fd_(fd), iface_(interfaceNumber), alternate_(alternate), epIn_(epIn), epOut_(epOut) {}
    /** Selects this way of talking. The interface must have been claimed. */
    virtual int start();
    int bulkOut(const void* data, int len, int timeoutMs) override;
    int bulkIn(void* data, int len, int timeoutMs) override;
    int clearHalt(bool in) override;
    int massStorageReset() override;
    int maxLun() override;
    int reclaim() override;

protected:
    int fd_, iface_, alternate_;

private:
    int bulk(int ep, void* data, int len, int timeoutMs);
    int epIn_, epOut_;
};

class UasTransport : public UsbfsTransport {
public:
    UasTransport(int fd, int interfaceNumber) : UsbfsTransport(fd, interfaceNumber, 0, 0, 0) {}
    bool offered() { return findPipes(); }
    int start() override;  // -ENOTSUP if the enclosure doesn't offer UAS
    int maxLun() override { return 0; }
    bool carriesCommands() const override { return true; }
    int execute(const uint8_t* cdb, int cdbLen, uint8_t lun, bool in, void* data, uint32_t len,
                uint32_t* moved, uint8_t* status, uint8_t sense[18], int timeoutMs) override;

private:
    struct Request { bool busy; usbdevfs_urb urb; };
    bool findPipes();
    int submit(Request& r, int ep, void* data, uint32_t len, uint32_t stream);
    int reap(int timeoutMs);  // waits for any request; 1 if one finished, 0 if none did
    void cancel(Request& r);
    int run(const uint8_t* cdb, int cdbLen, uint8_t lun, bool in, void* data, uint32_t len,
            uint32_t* moved, uint8_t* status, uint8_t* sense, int timeoutMs);

    int pipes_[5] = {};      // endpoint addresses: command 1, status 2, data in 3, data out 4
    uint32_t maxStreams_ = 0, streams_ = 0;  // USB 3 gives each command its own streams
    uint16_t tag_ = 0;
    bool dead_ = false;
    Request command_{}, status_{}, data_{};
};
