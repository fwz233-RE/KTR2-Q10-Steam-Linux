/* SPDX-License-Identifier: GPL-2.0-or-later
 * ConfigFS filesystem identity checks. Mock metadata only; no mounts or devices.
 */
#define _GNU_SOURCE
#include <sys/stat.h>
#include <sys/vfs.h>
static int mock_statfs(const char *path, struct statfs *fs);
static int mock_lstat(const char *path, struct stat *st);
#define statfs(...) mock_statfs(__VA_ARGS__)
#define lstat(...) mock_lstat(__VA_ARGS__)
#define main ktr2_boot_main
#include "init.c"
#undef main
#undef statfs
#undef lstat

static long filesystem_magic;
static mode_t gadget_mode;
static int metadata_errno;

static int mock_statfs(const char *path, struct statfs *fs)
{
    if (strcmp(path, "/config")) { errno = ENOENT; return -1; }
    memset(fs, 0, sizeof(*fs));
    fs->f_type = filesystem_magic;
    return 0;
}

static int mock_lstat(const char *path, struct stat *st)
{
    if (metadata_errno) { errno = metadata_errno; return -1; }
    if (strcmp(path, "/config/usb_gadget")) { errno = ENOENT; return -1; }
    memset(st, 0, sizeof(*st));
    st->st_mode = gadget_mode;
    return 0;
}

#define CHECK(condition) do { \
    if (!(condition)) { fprintf(stderr, "failed line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

int main(void)
{
    /* Values are from Linux fs/configfs/mount.c and include/uapi/linux/magic.h. */
    filesystem_magic = 0x62656570;
    gadget_mode = S_IFDIR | 0755;
    CHECK(configfs_ready("/config"));
    filesystem_magic = 0x62656572;
    CHECK(!configfs_ready("/config"));
    filesystem_magic = 0x01021994;
    CHECK(!configfs_ready("/config"));
    filesystem_magic = 0x62656570;
    metadata_errno = ENOENT;
    CHECK(!configfs_ready("/config"));
    metadata_errno = 0;
    gadget_mode = S_IFLNK | 0777;
    CHECK(!configfs_ready("/config"));
    CHECK(!configfs_ready(NULL));
    puts("KTR2_CONFIGFS_IDENTITY_OK (mock metadata; no hardware validation)");
    return 0;
}
