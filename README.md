# Diskey

**NTFS? BitLocker? Something else? Your phone doesn't care anymore.**
Open your BitLocker drives right from your pocket. No root. No PC.

Diskey is an Android app that opens and edits files on drives connected over USB-C: NVMe and SATA
SSDs, hard disks and pen drives. It also shows the phone's own folders, copies and moves files
between phone and drives in both directions, and shows what fills each storage by file type.

<p><img src="docs/home-dark.png" width="200" alt="home, dark"> <img src="docs/drives-dark.png" width="200" alt="drives, dark"> <img src="docs/details-light.png" width="200" alt="details, light"> <img src="docs/home-light.png" width="200" alt="home, light"></p>

## What it opens

| Format | Open | Edit |
| --- | --- | --- |
| NTFS, and BitLocker with NTFS, exFAT or FAT32 inside | yes | yes |
| exFAT, FAT32, FAT16, FAT12 | yes | yes |
| ext4, ext3, ext2 (Linux) | yes | yes |
| HFS+, APFS, LUKS, XFS, Btrfs, F2FS | recognised only | no |

## Features

- Unlock BitLocker with a password or the 48-digit recovery key
- Copy, move, rename, delete and create files and folders, on the phone and on every drive
- Search a whole storage, or list all its pictures, videos, music, documents, apps or archives
- Storage details: how much each type of file takes up
- Edit text files in place, and open any file in other apps straight from the drive
- Live power use in watts, a low-power mode for hard disks, and a connection log for finding faults
- Dark and light look

## Safe with your data

- The app has no internet permission. Nothing leaves the phone.
- Passwords and recovery keys are never stored. They are wiped from the native code's memory after
  use, and the unlock window is left out of screenshots and screen recordings.
- Optional app lock with your fingerprint or screen lock.
- Android 12 and later: other apps can't draw over Diskey.
- Other apps only reach a drive through Android's own file picker, and only what you choose there.

Please report security problems as described in [SECURITY.md](SECURITY.md).

## What you need

- Android 10 or later on a 64-bit ARM phone with USB host (OTG) support
- A USB enclosure or adapter for a bare SSD or hard disk

The phone has to power the drive. 3.5-inch hard disks always need their own supply. 2.5-inch ones may
need a USB hub with its own power supply. No app can change how much power the port gives.

If Android offers to format the drive when you plug it in, dismiss that message. Formatting erases
everything.

## Limits

- TPM-only BitLocker drives need the recovery key.
- NTFS is read-only when Windows is hibernated or used Fast Startup, or BitLocker is still encrypting.
- EFS files, CompactOS-compressed files and online-only OneDrive files can't be opened.
- FAT32 can't hold files of 4 GB or more.
- Changes to ext volumes bypass the journal. If the drive is unplugged in the middle of one, the
  volume opens read-only until `fsck` has repaired it. Volumes with quota, casefold, encryption,
  verity, bigalloc, shared blocks or MMP are always read-only.
- Keep a backup of anything you can't afford to lose.

## Build

You need JDK 17 or later, the Android SDK with platform 37, NDK 28.2.13676358 and CMake 3.31.6.
Android Studio offers to install what is missing.

    gradlew assembleRelease

The first build unpacks `third_party.zip`, which holds the sources of the libraries. The release build
is signed with the local debug key. Use your own key before distributing.

If Gradle on Windows reports "Unable to establish loopback connection", set
`JAVA_TOOL_OPTIONS=-Djdk.net.unixdomain.tmpdir=<a short folder path>`.

## How it works

    USB enclosure -> SCSI over USB (usbfs, scsi_disk) -> partition (partitions) -> BitLocker (bitlocker)
                  -> cache with read-ahead (cached_device) -> filesystem (fs) -> JNI -> app

    fs: ntfs_fs (libntfs-3g) | fat_fs (FatFs) | ext_fs (libext2fs)

    Store: DriveFiles (a drive, through JNI) | PhoneFiles (the phone's shared storage)

The phone's files need Android's "All files access", which the user turns on in Settings. Without it
everything else still works. `Android/data` and `Android/obb` stay closed to all apps.

The app talks to an enclosure over Bulk-Only Transport or, if that doesn't work well, over UAS, and
remembers which one worked. When the USB link is reset, the phone's own driver takes the drive back;
the app takes it over again and repeats the command. If the drive drops out completely, the app
reconnects it and carries on with what was asked. "Connection log" on the Drives tab shows each step.

The Drives tab shows live how many watts the phone uses. Apps can't measure the USB port, so the
drive's share is an estimate: the rise since just before it was plugged in. It isn't available while
the phone charges.

`DriveDocumentsProvider` also exposes open drives to Android's file picker, so other apps can edit
files in place.

## Tests

`native/tests/run.sh` (Linux/WSL, root) checks decryption against BitLocker images from the
cryptsetup project and runs random changes against a model on every format, then cross-checks the
volumes with each format's own fsck and the Linux kernel. `scsitest` simulates USB drives that stall,
fail, sleep and disconnect. `native/tests/usb.sh` runs the USB code in virtual machines against Linux's
own USB stack, with simulated UAS and bulk-only drives whose port is reset during use.

The debug build can open a disk image without a drive attached:

    adb shell am start -n com.nvmefs.app/.ImageActivity --es image <file in the app's files folder>

and `ScreenCheck` walks through the real screens off-screen, saving pictures and `log.txt` to `files/shots`:

    adb shell am instrument -w -e image <file> com.nvmefs.app/.ScreenCheck

## License

GPL-2.0, see [LICENSE](LICENSE). The libraries keep their own licences: [THIRD_PARTY.md](THIRD_PARTY.md).
