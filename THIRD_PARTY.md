# Libraries in Diskey

`third_party.zip` holds the sources these versions were built from, each with its own licence text.

| Library | Version | Used for | Licence |
| --- | --- | --- | --- |
| [libntfs-3g](https://github.com/tuxera/ntfs-3g) | 2026.12.17 | NTFS | GPL-2.0-or-later |
| [FatFs](https://github.com/abbrev/fatfs) | R0.16, with its official patches 1 and 2 | exFAT, FAT | FatFs licence (BSD-style) |
| [e2fsprogs, libext2fs](https://github.com/tytso/e2fsprogs) | 1.47.4 | ext2, ext3, ext4 | LGPL-2.0, journal recovery GPL-2.0 |
| [Mbed TLS](https://github.com/Mbed-TLS/mbedtls) | 3.6.8 | AES and SHA-256 for BitLocker | Apache-2.0 or GPL-2.0-or-later |
| [Jetpack Compose and AndroidX](https://developer.android.com/jetpack) | see `app/build.gradle.kts` | screens | Apache-2.0 |

Tests, documentation and translations of these projects are left out of the archive.
