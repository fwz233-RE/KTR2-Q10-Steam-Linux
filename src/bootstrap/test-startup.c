/* SPDX-License-Identifier: GPL-2.0-or-later
 * Fully mocked PID-1 early startup tests: no host mounts/nodes/device writes.
 */
#define main ktr2_boot_main
#define getpid mock_getpid
#define mkdir mock_mkdir
#define mknod mock_mknod
#define lstat mock_lstat
#define fstat mock_fstat
#define open mock_open
#define read mock_read
#define write mock_write
#define close mock_close
#define mount mock_mount
#define chmod mock_chmod
#define symlink mock_symlink
#define opendir mock_opendir
#define dprintf mock_dprintf
#define sleep mock_sleep
#include "init.c"
#undef main
#undef getpid
#undef mkdir
#undef mknod
#undef lstat
#undef fstat
#undef open
#undef read
#undef write
#undef close
#undef mount
#undef chmod
#undef symlink
#undef opendir
#undef dprintf
#undef sleep
#include <setjmp.h>

static jmp_buf held;
static const char *mount_failure, *pmsg_number, *startup_cmdline;
static int pmsg_nodes, log_before_mount, mount_calls, unexpected;
static char kernel_output[32768], pmsg_output[32768];

static void append_output(char *output, size_t size, const char *data, size_t n)
{
    size_t used = strlen(output);
    if (n >= size - used) n = size - used - 1;
    memcpy(output + used, data, n);
    output[used + n] = 0;
}

pid_t mock_getpid(void) { return 1; }
int mock_mkdir(const char *path, mode_t mode) { (void)path; (void)mode; return 0; }
int mock_chmod(const char *path, mode_t mode) { (void)path; (void)mode; return 0; }
int mock_symlink(const char *target, const char *path) { (void)target; (void)path; return 0; }
int mock_lstat(const char *path, struct stat *st)
{
    (void)path;
    memset(st, 0, sizeof(*st)); st->st_mode = S_IFDIR | 0755; return 0;
}
int mock_mknod(const char *path, mode_t mode, dev_t dev)
{
    (void)mode;
    if (!strcmp(path, "/dev/pmsg0")) {
        pmsg_nodes++;
        /* Use a number deliberately different from the old hardcoded 253:0. */
        if (dev != makedev(247, 3)) unexpected++;
    }
    return 0;
}
int mock_open(const char *path, int flags, ...)
{
    (void)flags;
    if (!strcmp(path, "/dev/kmsg")) return 10;
    if (!strcmp(path, "/dev/pmsg0")) return 20;
    if (!strcmp(path, "/proc/sys/kernel/random/boot_id")) return 30;
    if (!strcmp(path, "/sys/class/pmsg/pmsg0/dev")) return 31;
    if (!strcmp(path, "/run/ktr2/boot.log")) return 40;
    if (!strcmp(path, "/proc/cmdline") && startup_cmdline) return 32;
    errno = ENOENT;
    return -1; /* In particular stop startup at missing /proc/cmdline. */
}
int mock_fstat(int fd, struct stat *st)
{
    memset(st, 0, sizeof(*st)); st->st_mode = S_IFCHR | 0600;
    if (fd == 10) st->st_rdev = makedev(1, 11);
    else if (fd == 20) st->st_rdev = makedev(247, 3);
    else { unexpected++; errno = EBADF; return -1; }
    return 0;
}
ssize_t mock_read(int fd, void *buf, size_t count)
{
    const char *value = fd == 30 ? "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee\n" :
                        fd == 32 ? startup_cmdline : pmsg_number;
    if (fd != 30 && fd != 31 && fd != 32) { unexpected++; errno = EBADF; return -1; }
    size_t n = strlen(value);
    if (n > count) n = count;
    memcpy(buf, value, n); return (ssize_t)n;
}
ssize_t mock_write(int fd, const void *buf, size_t count)
{
    if (fd == 20) append_output(pmsg_output, sizeof(pmsg_output), buf, count);
    else unexpected++;
    return (ssize_t)count;
}
int mock_close(int fd) { (void)fd; return 0; }
int mock_dprintf(int fd, const char *format, ...)
{
    char value[4096]; va_list args;
    va_start(args, format); int n = vsnprintf(value, sizeof(value), format, args); va_end(args);
    if (fd == 10) append_output(kernel_output, sizeof(kernel_output), value, strlen(value));
    if (fd == 20) append_output(pmsg_output, sizeof(pmsg_output), value, strlen(value));
    return n;
}
int mock_mount(const char *source, const char *target, const char *type,
               unsigned long flags, const void *data)
{
    (void)source; (void)type; (void)flags; (void)data;
    if (!mount_calls) log_before_mount = strstr(kernel_output, "stage=entry") != NULL;
    mount_calls++;
    if (mount_failure && !strcmp(target, mount_failure)) { errno = EACCES; return -1; }
    return 0;
}
DIR *mock_opendir(const char *path) { (void)path; errno = ENOENT; return NULL; }
unsigned int mock_sleep(unsigned int seconds) { (void)seconds; longjmp(held, 1); }

#define CHECK(condition) do { \
    if (!(condition)) { fprintf(stderr, "failed line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

static void run_startup(const char *failure, const char *number)
{
    mount_failure = failure; pmsg_number = number;
    pmsg_nodes = 0; log_before_mount = 0; mount_calls = 0; unexpected = 0;
    klog = filelog = pmsg_log = usb_log = -1;
    early_log_used = 0; early_log[0] = 0;
    kernel_output[0] = pmsg_output[0] = 0;
    if (!setjmp(held)) {
        char *argv[] = {"init", NULL};
        ktr2_boot_main(1, argv);
        unexpected++; /* PID 1 must hold rather than return on startup failure. */
    }
}

int main(void)
{
    const char *failures[] = {"/proc", "/sys", "/dev", "/run", "/dev/pts", NULL};
    for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]); i++) {
        run_startup(failures[i], "247:3\n");
        CHECK(!unexpected && log_before_mount);
        CHECK(strstr(kernel_output, "diagnostic hold:") != NULL);
        if (i >= 2) {
            CHECK(pmsg_nodes > 0);
            CHECK(strstr(pmsg_output, "stage=entry") != NULL); /* Early-prefix replay */
            CHECK(strstr(pmsg_output, "boot identity:") != NULL);
            CHECK(strstr(pmsg_output, "diagnostic hold:") != NULL);
        } else CHECK(pmsg_nodes == 0);
    }
    run_startup(NULL, "invalid\n");
    CHECK(!unexpected && log_before_mount && pmsg_nodes == 0);
    CHECK(strstr(kernel_output, "pmsg unavailable") != NULL);
    CHECK(strstr(kernel_output, "missing-cmdline") != NULL);
    /* Real retained failure: root/USB passed through, module opt-in absent.
     * Also reject empty keys instead of silently selecting stage one. */
    const char *bad_options[] = {
        "console=ttynull ktr2.usbdiag=1 ktr2.root=internal-userdata",
        "ktr2.modules=", "ktr2.modules", "ktr2.usbdiag=", "ktr2.root=",
        "ktr2.modules=bringup ktr2.modules=bringup",
        "ktr2.modules=bringup ktr2.usbdiag=2"
    };
    for (size_t i = 0; i < sizeof(bad_options) / sizeof(bad_options[0]); i++) {
        startup_cmdline = bad_options[i];
        run_startup(NULL, "247:3\n");
        CHECK(!unexpected && log_before_mount);
        CHECK(strstr(pmsg_output, "runtime cmdline offset=0 text=") != NULL);
        CHECK(strstr(pmsg_output, startup_cmdline) != NULL);
        CHECK(strstr(pmsg_output, "parsed options: mode=rejected") != NULL);
        CHECK(strstr(pmsg_output, "invalid-or-incomplete-options") != NULL);
        CHECK(strstr(pmsg_output, "mount begin: /config") == NULL);
        CHECK(strstr(pmsg_output, "stage1: init_boot-only") == NULL);
    }
    static char long_cmdline[8192];
    memset(long_cmdline, 'x', sizeof(long_cmdline) - 1);
    startup_cmdline = long_cmdline;
    run_startup(NULL, "247:3\n");
    CHECK(!unexpected && strstr(pmsg_output, "truncated-cmdline") != NULL);
    startup_cmdline = NULL;
    /* Failure context must survive rollover of the original USB error line.
     * No controller was selected: snapshots must still observe its role. */
    selected_udc[0] = selected_udc_path[0] = 0;
    kernel_output[0] = pmsg_output[0] = 0;
    errno = ENODEV;
    CHECK(usb_fail("role-unavailable") == -1);
    CHECK(!strcmp(usb_failure_stage, "role-unavailable") && usb_failure_errno == ENODEV);
    CHECK(errno == ENODEV);
    CHECK(strstr(pmsg_output, "/sys/class/usb_role/11201000.usb0-role-switch/role") != NULL);
    CHECK(selected_udc[0] == 0 && selected_udc_path[0] == 0);
    kernel_output[0] = pmsg_output[0] = 0;
    if (!setjmp(held)) idle("stage1-usb-failure");
    CHECK(strstr(pmsg_output, "USB retained failure: stage=role-unavailable errno=19 build=") != NULL);
    puts("KTR2_EARLY_LOG_REGRESSION_OK (mock PID 1/syscalls; no hardware validation)");
    return 0;
}
