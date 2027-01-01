#pragma once
#include <string>
#include <vector>
#include "block_device.h"

// Same order as VolumeKind in DriveManager.kt. Kinds after Ext are recognised but can't be opened.
enum class VolumeKind { Unknown, Ntfs, BitLocker, ExFat, Fat, Ext, HfsPlus, Apfs, Luks, Xfs, Btrfs, F2fs };

struct Partition {
    uint64_t start = 0, size = 0;
    VolumeKind kind = VolumeKind::Unknown;
    std::string label;  // GPT name, UTF-8
};

VolumeKind probeVolume(BlockDevice& dev);
int listPartitions(BlockDevice& disk, std::vector<Partition>& out);
