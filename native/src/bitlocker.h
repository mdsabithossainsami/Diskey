// BitLocker volume: unlocks with a password, a 48-digit recovery key or a suspended
// protector, then presents the decrypted volume. Never changes BitLocker's own metadata.
#pragma once
#include <memory>
#include <string>
#include <vector>
#include "block_device.h"

class BitLockerVolume : public BlockDevice {
public:
    enum ProtectorType : uint16_t {
        kClearKey = 0x0000, kTpm = 0x0100, kStartupKey = 0x0200, kTpmPin = 0x0500,
        kRecoveryPassword = 0x0800, kPassword = 0x2000,
    };
    struct Protector {
        uint16_t type;
        std::string id;  // the "Key ID" Windows and account.microsoft.com show
    };

    static bool probe(const uint8_t bootSector[512]);

    explicit BitLockerVolume(BlockDevice& parent);
    ~BitLockerVolume() override;

    int load();  // reads metadata; no key needed
    const std::vector<Protector>& protectors() const;

    // 0 on success, -EACCES for a wrong key, -ENOKEY if no such protector exists.
    int unlockPassword(const std::u16string& password);
    int unlockRecoveryKey(const std::string& digits);  // -EINVAL if mistyped
    int unlockClearKey();

    int read(uint64_t off, void* buf, size_t len) override;
    int write(uint64_t off, const void* buf, size_t len) override;
    int flush() override { return parent_.flush(); }
    uint64_t size() const override { return parent_.size(); }
    uint32_t sectorSize() const override;
    bool readOnly() const override;

private:
    struct State;
    enum class Region { Data, Header, Hidden, Plain };
    Region locate(uint64_t off, uint64_t* phys, uint64_t* run) const;
    int unlock(uint16_t type, const uint8_t* initialHash);
    int finishUnlock(const uint8_t* vmk);
    void crypt(uint64_t phys, uint8_t* buf, size_t len, bool encrypt) const;

    BlockDevice& parent_;
    std::unique_ptr<State> s_;
};
