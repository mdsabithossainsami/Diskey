#include "usbfs.h"
#include <algorithm>
#include <chrono>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace {
constexpr int kStreams = 32;

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

/** The descriptors of the drive as it is connected now. */
std::vector<uint8_t> descriptors(int fd) {
    std::vector<uint8_t> d(4096);
    const ssize_t n = pread(fd, d.data(), d.size(), 0);
    d.resize(n > 0 ? n : 0);
    return d;
}
}  // namespace

int UsbfsTransport::start() {
    usbdevfs_setinterface s{};
    s.interface = iface_;
    s.altsetting = alternate_;
    if (ioctl(fd_, USBDEVFS_SETINTERFACE, &s) < 0) return -errno;

    // On USB 3, Android's own storage drivers keep the link awake because many bridges drop the
    // connection when it naps between two commands. For an app the phone turns the naps on.
    const auto d = descriptors(fd_);
    if (d.size() > 3 && d[3] >= 3) for (const int nap : {48, 49}) {  // U1_ENABLE, U2_ENABLE
        usbdevfs_ctrltransfer c{};
        c.bRequest = 1;  // CLEAR_FEATURE
        c.wValue = nap;
        c.timeout = 1000;
        ioctl(fd_, USBDEVFS_CONTROL, &c);  // only a help, so a refusal doesn't matter
    }
    return 0;
}

int UsbfsTransport::reclaim() {
    for (const int64_t end = nowMs() + 10000; nowMs() < end; usleep(100000)) {
        usbdevfs_disconnect_claim c{};
        c.interface = iface_;
        if (!ioctl(fd_, USBDEVFS_DISCONNECT_CLAIM, &c) && !start()) return 0;
        if (errno == ENODEV || errno == EBADF) return -ENODEV;
    }
    return -ENODEV;
}

int UsbfsTransport::bulk(int ep, void* data, int len, int timeoutMs) {
    usbdevfs_bulktransfer t{};
    t.ep = ep;
    t.len = len;
    t.timeout = timeoutMs;
    t.data = data;
    int r = ioctl(fd_, USBDEVFS_BULK, &t);
    return r < 0 ? -errno : r;
}

int UsbfsTransport::bulkOut(const void* data, int len, int timeoutMs) {
    return bulk(epOut_, const_cast<void*>(data), len, timeoutMs);
}

int UsbfsTransport::bulkIn(void* data, int len, int timeoutMs) {
    return bulk(epIn_, data, len, timeoutMs);
}

int UsbfsTransport::clearHalt(bool in) {
    unsigned ep = in ? epIn_ : epOut_;
    return ioctl(fd_, USBDEVFS_CLEAR_HALT, &ep) < 0 ? -errno : 0;
}

int UsbfsTransport::massStorageReset() {
    usbdevfs_ctrltransfer c{};
    c.bRequestType = 0x21;  // class request to interface
    c.bRequest = 0xFF;
    c.wIndex = (uint16_t)iface_;
    c.timeout = 5000;
    return ioctl(fd_, USBDEVFS_CONTROL, &c) < 0 ? -errno : 0;
}

int UsbfsTransport::maxLun() {
    uint8_t n = 0;
    usbdevfs_ctrltransfer c{};
    c.bRequestType = 0xA1;
    c.bRequest = 0xFE;
    c.wIndex = (uint16_t)iface_;
    c.wLength = 1;
    c.timeout = 2000;
    c.data = &n;
    // Drives with a single unit may answer with a stall.
    return ioctl(fd_, USBDEVFS_CONTROL, &c) == 1 && n < 16 ? n : 0;
}

bool UasTransport::findPipes() {
    const auto d = descriptors(fd_);
    int found[5] = {};
    uint32_t streams = 0;
    bool here = false, complete = false;
    int endpoint = 0, companion = 0;
    for (size_t i = 0; i + 2 <= d.size() && d[i] >= 2 && i + d[i] <= d.size(); i += d[i]) {
        const uint8_t* p = &d[i];
        if (p[1] == 4 && p[0] >= 9) {  // interface
            if (complete) break;
            here = p[2] == iface_ && p[5] == 8 && p[7] == 0x62;
            if (here) alternate_ = p[3];
            std::fill(found, found + 5, 0);
            streams = 0;
        } else if (here && p[1] == 5 && p[0] >= 7) {  // endpoint
            endpoint = p[2];
            companion = 0;
        } else if (here && p[1] == 0x30 && p[0] >= 6) {  // its USB 3 companion
            companion = p[3] & 31;
        } else if (here && p[1] == 0x24 && p[0] >= 3 && p[2] >= 1 && p[2] <= 4) {  // its role
            found[p[2]] = endpoint;
            if (p[2] == 2 && companion) streams = 1u << std::min(companion, 16);
            complete = found[1] && found[2] && found[3] && found[4];
        }
    }
    if (!complete) return false;
    std::copy(found, found + 5, pipes_);
    maxStreams_ = streams;
    return true;
}

int UasTransport::start() {
    if (!findPipes()) return -ENOTSUP;
    if (int r = UsbfsTransport::start()) return r;
    streams_ = 0;
    tag_ = 0;
    if (!maxStreams_) return 0;
    struct { usbdevfs_streams head; unsigned char ep[3]; } s{};
    s.head.num_streams = std::min<uint32_t>(kStreams, maxStreams_);
    s.head.num_eps = 3;
    auto* ep = reinterpret_cast<unsigned char*>(&s) + offsetof(usbdevfs_streams, eps);
    for (int i = 0; i < 3; i++) ep[i] = (unsigned char)pipes_[2 + i];
    const int r = ioctl(fd_, USBDEVFS_ALLOC_STREAMS, &s);
    if (r < 0) return -errno;
    streams_ = r;
    return streams_ ? 0 : -ENOTSUP;
}

int UasTransport::submit(Request& r, int ep, void* data, uint32_t len, uint32_t stream) {
    r.urb = {};
    r.urb.type = USBDEVFS_URB_TYPE_BULK;
    r.urb.endpoint = (unsigned char)ep;
    r.urb.buffer = data;
    r.urb.buffer_length = (int)len;
    r.urb.stream_id = stream;
    r.urb.usercontext = &r;
    if (ioctl(fd_, USBDEVFS_SUBMITURB, &r.urb) < 0) return -errno;
    r.busy = true;
    return 0;
}

int UasTransport::reap(int timeoutMs) {
    for (const int64_t end = nowMs() + timeoutMs;;) {
        usbdevfs_urb* u = nullptr;
        if (!ioctl(fd_, USBDEVFS_REAPURBNDELAY, &u)) {
            static_cast<Request*>(u->usercontext)->busy = false;
            return 1;
        }
        if (errno == EFAULT || errno == ENODEV || errno == EBADF) return -errno;
        const int64_t left = end - nowMs();
        if (left <= 0) return 0;
        pollfd p{fd_, POLLOUT, 0};
        poll(&p, 1, (int)std::min<int64_t>(left, 1000));
    }
}

// The kernel hands a request's result over when it is reaped, so none may be left behind.
void UasTransport::cancel(Request& r) {
    if (!r.busy) return;
    ioctl(fd_, USBDEVFS_DISCARDURB, &r.urb);
    while (r.busy) if (reap(3000) != 1) { dead_ = true; return; }
}

int UasTransport::run(const uint8_t* cdb, int cdbLen, uint8_t lun, bool in, void* data, uint32_t len,
                      uint32_t* moved, uint8_t* status, uint8_t* sense, int timeoutMs) {
    tag_ = tag_ >= (streams_ ? streams_ : 0xFFFFu) ? 1 : tag_ + 1;
    const uint32_t stream = streams_ ? tag_ : 0;
    uint8_t iu[32] = {1, 0, (uint8_t)(tag_ >> 8), (uint8_t)tag_};
    iu[9] = lun;
    memcpy(iu + 16, cdb, cdbLen);
    uint8_t answer[112];
    auto askData = [&] { return submit(data_, pipes_[in ? 3 : 4], data, len, stream); };

    // Data first: it is the only one large enough for the phone to refuse
    int r = len && streams_ ? askData() : 0;
    if (!r) r = submit(status_, pipes_[2], answer, sizeof answer, stream);
    if (!r) r = submit(command_, pipes_[1], iu, sizeof iu, 0);
    bool finished = false;
    for (const int64_t end = nowMs() + timeoutMs; !r;) {
        // With the final answer in, the data has either arrived or isn't coming
        if (finished && !command_.busy && (!data_.busy || *status)) break;
        const int got = reap(finished ? 2000 : (int)std::max<int64_t>(0, end - nowMs()));
        if (got < 0) r = got;
        else if (!got) { if (!finished) r = -ETIMEDOUT; break; }
        else if (!command_.busy && command_.urb.status) r = command_.urb.status;
        else if (!status_.busy && !finished) {
            if (status_.urb.status) { r = status_.urb.status; break; }
            const int n = status_.urb.actual_length;
            if (n < 4 || (answer[2] << 8 | answer[3]) != tag_) { r = -EPROTO; break; }
            if (answer[0] == 3 && n >= 16) {
                *status = answer[6];
                memcpy(sense, answer + 16, std::min(18, n - 16));
                finished = true;
            } else if ((answer[0] == 6 || answer[0] == 7) && !streams_ && len) {  // ready for the data
                r = askData();
                if (!r) r = submit(status_, pipes_[2], answer, sizeof answer, 0);
            } else {
                r = -EPROTO;
            }
        }
    }
    cancel(command_);
    cancel(status_);
    cancel(data_);
    if (!r && len && !*status) {
        if (data_.urb.status && data_.urb.status != -ENOENT) r = data_.urb.status;
        else *moved = (uint32_t)data_.urb.actual_length;
    }
    return r;
}

int UasTransport::execute(const uint8_t* cdb, int cdbLen, uint8_t lun, bool in, void* data, uint32_t len,
                          uint32_t* moved, uint8_t* status, uint8_t sense[18], int timeoutMs) {
    if (dead_) return -EBADF;
    data_.urb = {};
    const int r = run(cdb, cdbLen, lun, in, data, len, moved, status, sense, timeoutMs);
    if (dead_) return -EBADF;
    if (!r || r == -ENOMEM || r == -ENODEV || r == -ESHUTDOWN || r == -ENOENT || r == -EBUSY) return r;
    // There is no gentler way to make a bridge forget a command than resetting it
    ioctl(fd_, USBDEVFS_RESET, 0);
    return reclaim() ? -EBADF : r;
}
