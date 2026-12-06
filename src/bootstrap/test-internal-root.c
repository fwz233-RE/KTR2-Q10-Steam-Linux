/* SPDX-License-Identifier: GPL-2.0-or-later
 * Internal-UFS policy tests with synthetic sysfs. Never reads a device.
 */
#define main ktr2_boot_main
#define open fake_open
#define read fake_read
#define close fake_close
#define realpath fake_realpath
#define lstat fake_lstat
#define opendir fake_opendir
#define readdir fake_readdir
#define closedir fake_closedir
#include "init.c"
#undef main
#undef open
#undef read
#undef close
#undef realpath
#undef lstat
#undef opendir
#undef readdir
#undef closedir

static bool policy_present = true, correct_controller = true, correct_device = true;
static bool block_node = true, duplicate = false, use_v2_policy = false;
static const char *part_name = "userdata", *start_text = "22347776\n", *size_text = "476938176\n";
static unsigned int entries;

int fake_open(const char *path, int flags, ...)
{
    (void)flags;
    if (!strcmp(path, INTERNAL_POLICY)) {
        if (policy_present) return 10;
        errno = ENOENT; return -1;
    }
    if (strstr(path, "/uevent")) return 11;
    if (strstr(path, "/start")) return 12;
    if (strstr(path, "/size")) return 13;
    if (strstr(path, "/dev")) return 14;
    errno = ENOENT; return -1;
}
ssize_t fake_read(int fd, void *buffer, size_t capacity)
{
    char uevent[256];
    snprintf(uevent, sizeof(uevent), "MAJOR=259\nMINOR=59\nDEVTYPE=partition\nPARTNAME=%s\n", part_name);
    const char *pol = use_v2_policy
        ? "ktr2-internal-root-v2\nname=userdata\nmin_size_sectors=33554432\n"
        : "ktr2-internal-root-v1\nname=userdata\nstart_sectors=22347776\nsize_sectors=476938176\n";
    const char *text = fd == 10 ? pol :
        fd == 11 ? uevent : fd == 12 ? start_text : fd == 13 ? size_text : "259:59\n";
    size_t size = strlen(text);
    if (size > capacity) size = capacity;
    memcpy(buffer, text, size); return (ssize_t)size;
}
int fake_close(int fd) { (void)fd; return 0; }
char *fake_realpath(const char *path, char *resolved)
{
    (void)path;
    snprintf(resolved, PATH_MAX, "%s", correct_controller ?
             "/sys/devices/platform/soc/112b0000.ufshci/host0/block/sdc/sdc75" :
             "/sys/devices/platform/soc/other-controller/block/sdc/sdc75");
    return resolved;
}
int fake_lstat(const char *path, struct stat *st)
{
    (void)path;
    memset(st, 0, sizeof(*st));
    st->st_mode = block_node ? S_IFBLK : S_IFREG;
    st->st_rdev = makedev(259, correct_device ? 59 : 60);
    return 0;
}
DIR *fake_opendir(const char *path) { (void)path; entries = 0; return (DIR *)1; }
struct dirent *fake_readdir(DIR *dir)
{
    (void)dir;
    static struct dirent entry;
    if (entries >= (duplicate ? 2u : 1u)) return NULL;
    snprintf(entry.d_name, sizeof(entry.d_name), "%s", entries++ ? "sdc76" : "sdc75");
    return &entry;
}
int fake_closedir(DIR *dir) { (void)dir; return 0; }

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "internal policy failure at %d\n", __LINE__); return 1; } } while (0)
int main(void)
{
    char resolved[PATH_MAX];
    CHECK(internal_userdata_partition("/dev/sdc75"));
    CHECK(resolve_root_device("internal-userdata", resolved, sizeof(resolved)));
    CHECK(!strcmp(resolved, "/dev/sdc75"));
    duplicate = true;
    CHECK(!resolve_root_device("internal-userdata", resolved, sizeof(resolved)));
    duplicate = false;
    policy_present = false; CHECK(!internal_userdata_partition("/dev/sdc75")); policy_present = true;
    correct_controller = false; CHECK(!internal_userdata_partition("/dev/sdc75")); correct_controller = true;
    part_name = "super"; CHECK(!internal_userdata_partition("/dev/sdc75")); part_name = "userdata";
    start_text = "22347777\n"; CHECK(!internal_userdata_partition("/dev/sdc75")); start_text = "22347776\n";
    size_text = "476938177\n"; CHECK(!internal_userdata_partition("/dev/sdc75")); size_text = "476938176\n";
    correct_device = false; CHECK(!internal_userdata_partition("/dev/sdc75")); correct_device = true;
    block_node = false; CHECK(!internal_userdata_partition("/dev/sdc75")); block_node = true;
    use_v2_policy = true;
    start_text = "21397504\n"; size_text = "228000000\n";
    CHECK(internal_userdata_partition("/dev/sdc71"));
    size_text = "1000\n";
    CHECK(!internal_userdata_partition("/dev/sdc71"));
    size_text = "228000000\n";
    part_name = "super";
    CHECK(!internal_userdata_partition("/dev/sdc71"));
    puts("KTR2_INTERNAL_ROOT_POLICY_OK (synthetic sysfs; no disk mounts/writes)");
    return 0;
}
