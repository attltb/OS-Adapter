/* osi_linux_int.h — osi_linux.c's helpers that osi_place.c uses too (Linux only). */
#ifndef OSI_LINUX_INT_H
#define OSI_LINUX_INT_H
#include <stddef.h>
#include <sys/types.h>
int  osi_find_ci(const char *dir, const char *name, char *out, size_t cap);
int  osi_own_esp(char *dev, size_t dcap, char *menu, size_t mcap, char *why, size_t wcap);
int  osi_esp_open(const char *dev, int rw, char *mnt, size_t cap, int *ours);
void osi_esp_close(const char *mnt, int ours);
int  osi_fw_ours(const char *dir);
/* the install folder on a volume that has none yet: the system's = /var/lib/os-adapter · another Linux volume's top =
 * os-adapter · one other systems use too (NTFS · exFAT …) = OS Adapter */
const char *osi_linux_folder_name(const char *fstype);
int  osi_vol_says(const char *uuid, char *tag, size_t tcap, char *mnt, size_t mcap);
int  osi_fw_entries_drop(const char *dev);
int  osi_esps(char (*dev)[64], int cap);
int  osi_boot_esp(const char *dest, char *dev, size_t dcap, char *why, size_t wcap);
int  osi_part_of(const char *dev, char *disk, size_t dcap, int *part, char *guid, size_t gcap);
/* a FAT volume's UUID as GRUB and lsblk spell it («1234-ABCD») from its boot sector · the partition that has it.
 * No lsblk / udev: the appliance has neither. */
int  osi_fat_uuid(const char *dev, char *out, size_t cap);
void osi_linux_give_to(const char *dest, uid_t u, gid_t g);
void osi_linux_give_roots_to(const char *dest, uid_t u, gid_t g);
int  osi_fat_by_uuid(const char *uuid, char *dev, size_t cap);
#endif
