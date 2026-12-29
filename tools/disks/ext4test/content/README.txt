OS Adapter file picker test content.

This file (and its siblings) lives inside test ext4 / NTFS / FAT
images that fs_volume.c enumerates during stage 2/3 verification.
It exists so the boot-time read test in fs_volume_init has a
predictable file to open and dump first bytes from.

Magic check: file starts with "UEFI" so the dev verification block
can recognize a successful read at a glance.
