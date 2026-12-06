/* SPDX-License-Identifier: GPL-2.0-or-later
 * KT-R2 Linux early userspace. No flashing, formatting, reboot, or network shell.
 * Boot actions require PID 1. --self-test and --check-runtime are read-only.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <sys/utsname.h>
#include <signal.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>

#define MODULE_PLAN "/etc/ktr2/modules.plan"
#define INTERNAL_POLICY "/etc/ktr2/internal-root.policy"
#define ROOT_MARKER "ktr2-linux-rootfs-v1\n"
#ifndef KTR2_BUILD_ID
#define KTR2_BUILD_ID "unidentified"
#endif
#define USB_GADGET_BASE "/config/usb_gadget/ktr2_diag"
#define USB_UDC_ROOT "/sys/class/udc"
#define USB_PREFERRED_UDC "11201000.usb0"
#define USB_UDC_NAME_MAX 256
#define OPTIONAL_MODULE_TIMEOUT_MS 10000
#define CONNINFRA_LOADER_TIMEOUT_MS 10000
static char selected_udc[USB_UDC_NAME_MAX];
static char selected_udc_path[PATH_MAX];
static int klog = -1, filelog = -1, pmsg_log = -1, usb_log = -1;
static char usb_failure_stage[128];
static int usb_failure_errno;
/* Replay the bounded early prefix when the dynamically discovered pmsg opens. */
static char early_log[8192];
static size_t early_log_used;
#define ROOTFS_BOOTLOG_POLICY "/etc/ktr2/rootfs-bootlog.policy"
#define ROOTFS_BOOTLOG_LIMIT (1024 * 1024)
static int rootfs_bootlog = -1;
static pid_t rootfs_bootlog_child;
#define ROOTFS_BOOTLOG_HEADER_RESERVE 256
static size_t rootfs_bootlog_bytes, rootfs_bootlog_prefix_used;
static char rootfs_bootlog_prefix[65536];
static bool rootfs_bootlog_enabled, rootfs_bootlog_stopped;
static void rootfs_bootlog_record(const char *message);
static void setup_rootfs_bootlog(void);

/* CLOCK_MONOTONIC is independent of Android's unset wall clock. -1 is an
 * explicit missing value, never a fabricated zero-duration observation. */
static long long monotonic_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) || now.tv_sec < 0 ||
        now.tv_sec > (LLONG_MAX - 999) / 1000 || now.tv_nsec < 0 || now.tv_nsec >= 1000000000L)
        return -1;
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void logmsg(const char *fmt, ...)
{
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    dprintf(STDERR_FILENO, "ktr2-init: %s\n", msg);
    if (klog >= 0) dprintf(klog, "<6>ktr2-init: %s\n", msg);
    if (filelog >= 0) dprintf(filelog, "%s\n", msg);
    if (pmsg_log >= 0) dprintf(pmsg_log, "ktr2-init: %s\n", msg);
    else if (early_log_used < sizeof(early_log) - 1) {
        size_t available = sizeof(early_log) - early_log_used;
        int added = snprintf(early_log + early_log_used, available, "ktr2-init: %s\n", msg);
        if (added > 0) early_log_used += (size_t)added < available ? (size_t)added : available - 1;
    }
    if (usb_log >= 0) dprintf(usb_log, "ktr2-init: %s\r\n", msg);
    int saved_errno = errno;
    rootfs_bootlog_record(msg);
    errno = saved_errno;
}

static bool safe_name(const char *s)
{
    if (!s || !*s || *s == '/' || strlen(s) > 240) return false;
    const char *start = s;
    for (const char *p = s;; p++) {
        if (*p == '/' || !*p) {
            size_t n = (size_t)(p - start);
            if (!n || (n == 1 && start[0] == '.') ||
                (n == 2 && start[0] == '.' && start[1] == '.')) return false;
            if (!*p) return true;
            start = p + 1;
        } else if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                     (*p >= '0' && *p <= '9') || strchr("_-.:+", *p))) return false;
    }
}

static void trim_line(char *value)
{
    if (value) value[strcspn(value, "\r\n")] = 0;
}

static int read_text(const char *path, char *buf, size_t capacity)
{
    if (!buf || capacity < 2) { errno = EINVAL; return -1; }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n;
    do { n = read(fd, buf, capacity - 1); } while (n < 0 && errno == EINTR);
    int err = errno;
    close(fd);
    if (n < 0) { errno = err; return -1; }
    buf[n] = 0;
    return (int)n;
}

static int mkdir_tree(const char *path, mode_t mode)
{
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp)) return -1;
    for (char *p = tmp + 1;; p++) {
        if (*p == '/' || !*p) {
            char save = *p;
            *p = 0;
            if (mkdir(tmp, mode) < 0 && errno != EEXIST) return -1;
            struct stat st;
            if (lstat(tmp, &st) < 0 || !S_ISDIR(st.st_mode)) return -1;
            *p = save;
            if (!save) break;
        }
    }
    return 0;
}

static int node(const char *name, mode_t kind, unsigned int major, unsigned int minor)
{
    if (!safe_name(name)) return -1;
    char path[PATH_MAX], parent[PATH_MAX];
    snprintf(path, sizeof(path), "/dev/%s", name);
    snprintf(parent, sizeof(parent), "%s", path);
    *strrchr(parent, '/') = 0;
    if (mkdir_tree(parent, 0755) < 0) return -1;
    dev_t dev = makedev(major, minor);
    if (mknod(path, kind | 0600, dev) == 0) return 0;
    struct stat st;
    return errno == EEXIST && lstat(path, &st) == 0 &&
           (st.st_mode & S_IFMT) == kind && st.st_rdev == dev ? 0 : -1;
}

static bool parse_dev_number(const char *text, unsigned int *maj, unsigned int *min)
{
    if (!text || text[0] < '0' || text[0] > '9') return false;
    char *end;
    errno = 0;
    unsigned long a = strtoul(text, &end, 10);
    if (errno || *end != ':' || a == 0 || a > 0xfff) return false;
    const char *start = end + 1;
    if (*start < '0' || *start > '9') return false;
    unsigned long b = strtoul(start, &end, 10);
    if (errno || b > 0xfffff || (*end && strcmp(end, "\n"))) return false;
    *maj = (unsigned int)a;
    *min = (unsigned int)b;
    return true;
}

static int open_log_node(const char *name, unsigned int maj, unsigned int min)
{
    if (node(name, S_IFCHR, maj, min)) return -1;
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "/dev/%s", name);
    int fd = open(path, O_WRONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISCHR(st.st_mode) || st.st_rdev != makedev(maj, min)) {
        close(fd);
        errno = ENODEV;
        return -1;
    }
    return fd;
}

static void setup_pmsg(void)
{
    char text[64];
    unsigned int maj, min;
    if (read_text("/sys/class/pmsg/pmsg0/dev", text, sizeof(text)) < 0 ||
        !parse_dev_number(text, &maj, &min)) {
        logmsg("pmsg unavailable: no valid sysfs device number; kernel log retained as fallback");
        return;
    }
    /* After mounting tmpfs /dev, recreate the node but retain the open log fd. */
    if (node("pmsg0", S_IFCHR, maj, min)) {
        logmsg("pmsg node rejected: errno=%d", errno);
        return;
    }
    if (pmsg_log >= 0) return;
    pmsg_log = open_log_node("pmsg0", maj, min);
    if (pmsg_log < 0) { logmsg("pmsg open failed: errno=%d", errno); return; }
    if (early_log_used) {
        ssize_t written = write(pmsg_log, early_log, early_log_used);
        if (written != (ssize_t)early_log_used) logmsg("pmsg early-prefix replay incomplete");
        early_log_used = 0;
    }
    logmsg("pmsg opened from sysfs: major=%u minor=%u", maj, min);
}

static int mount_fs(const char *src, const char *target, const char *type,
                    unsigned long flags, const char *options)
{
    logmsg("mount begin: %s type=%s", target, type);
    if (mkdir_tree(target, 0755) < 0) {
        int err = errno;
        logmsg("mountpoint %s failed: errno=%d %s", target, err, strerror(err));
        errno = err;
        return -1;
    }
    if (mount(src, target, type, flags, options) == 0) {
        logmsg("mount complete: %s", target);
        return 0;
    }
    int err = errno;
    logmsg("mount %s (%s) failed: errno=%d %s", target, type, err, strerror(err));
    errno = err;
    return -1;
}

/* Matches complete key tokens, not substrings; repeated keys are rejected. */
static int option(const char *cmdline, const char *key, char *value, size_t size)
{
    size_t k = strlen(key);
    int found = 0;
    for (const char *p = cmdline; *p;) {
        p += strspn(p, " \t\n");
        if (!*p) break;
        size_t n = strcspn(p, " \t\n");
        if (n >= k && !strncmp(p, key, k) && (n == k || p[k] == '=')) {
            /* A present but empty/malformed option must never become the
             * implicit no-options stage-one mode. */
            if (n <= k + 1 || found || n - k - 1 >= size) return -1;
            memcpy(value, p + k + 1, n - k - 1);
            value[n - k - 1] = 0;
            found = 1;
        }
        p += n;
    }
    return found;
}

/* Returns 1 only for a truly absent custom configuration (stage one), 0 for
 * an explicit board plan, and -1 for incomplete/unsupported options. Never
 * infer module loading permission from a root or USB option alone. */
static int boot_options(const char *cmdline, char *root, size_t root_size,
                        char *usb, size_t usb_size, char *modules, size_t modules_size)
{
    root[0] = usb[0] = modules[0] = 0;
    int r = option(cmdline, "ktr2.root", root, root_size);
    int u = option(cmdline, "ktr2.usbdiag", usb, usb_size);
    int m = option(cmdline, "ktr2.modules", modules, modules_size);
    if (r < 0 || u < 0 || m < 0) return -1;
    if (!r && !u && !m) return 1;
    if (m != 1 || strcmp(modules, "bringup")) return -1;
    if (u && strcmp(usb, "0") && strcmp(usb, "1")) return -1;
    return 0;
}

static int coldplug(const char *kind, mode_t type)
{
    char dirpath[64];
    snprintf(dirpath, sizeof(dirpath), "/sys/dev/%s", kind);
    DIR *dir = opendir(dirpath);
    if (!dir) return 0;
    struct dirent *de;
    int count = 0;
    while ((de = readdir(dir))) {
        unsigned int maj, min;
        char extra, path[PATH_MAX], text[4096];
        if (sscanf(de->d_name, "%u:%u%c", &maj, &min, &extra) != 2) continue;
        snprintf(path, sizeof(path), "%s/%s/uevent", dirpath, de->d_name);
        if (read_text(path, text, sizeof(text)) < 0) continue;
        char *save, *line = strtok_r(text, "\n", &save);
        for (; line; line = strtok_r(NULL, "\n", &save)) {
            if (!strncmp(line, "DEVNAME=", 8) && node(line + 8, type, maj, min) == 0) {
                count++;
                break;
            }
        }
    }
    closedir(dir);
    return count;
}

static void scan_devices(void)
{
    coldplug("block", S_IFBLK);
    coldplug("char", S_IFCHR);
    int saved_errno = errno;
    setup_rootfs_bootlog();
    errno = saved_errno;
}

static bool module_path(const char *s)
{
    size_t n = strlen(s);
    return safe_name(s) && !strncmp(s, "lib/modules/", 12) &&
           n > 15 && !strcmp(s + n - 3, ".ko");
}

/* Correlates the exact plan bytes with the build manifest. FNV-1a is NOT a
 * cryptographic integrity check or permission to insert a module. The host
 * manifest/verifier separately uses SHA-256. Fingerprint before any inserts. */
#define MODULE_PLAN_MAX_BYTES 65536
static int plan_fingerprint(FILE *f, uint64_t *fingerprint, size_t *bytes)
{
    uint64_t hash = UINT64_C(14695981039346656037);
    size_t total = 0, n;
    unsigned char buf[4096];
    while ((n = fread(buf, 1, sizeof(buf), f)) != 0) {
        if (n > MODULE_PLAN_MAX_BYTES - total) { errno = EFBIG; return -1; }
        total += n;
        for (size_t i = 0; i < n; i++) hash = (hash ^ buf[i]) * UINT64_C(1099511628211);
    }
    if (ferror(f)) { errno = EIO; return -1; }
    if (!total) { errno = EINVAL; return -1; }
    if (fseek(f, 0, SEEK_SET)) return -1;
    *fingerprint = hash;
    *bytes = total;
    return 0;
}

#define DISPLAY_HOLD_POLICY "/etc/ktr2/display-probe-hold"
#define DISPLAY_MASTER "/sys/bus/platform/devices/14000000.dispsys-config"
#define DISPLAY_HOLD_NAME "ktr2-display-probe-hold"
#define DISPLAY_HOLD_VALUE "ktr2-display-probe-hold-v1\n"
static int write_text(const char *path, const char *value);
static int write_state_text(const char *path, const char *value);

/* Opt-in diagnostic policy only. Hold the UNBOUND display master before any
 * module insertion; retain the hold through the authenticated rootfs handoff.
 * Never unbind a live driver or automatically release the hold. */
static int display_probe_hold(const char *policy, const char *master)
{
    char value[128], path[PATH_MAX];
    int n = read_text(policy, value, sizeof(value));
    if (n < 0) return errno == ENOENT ? 0 : -1;
    if (n != (int)strlen(DISPLAY_HOLD_VALUE) || strcmp(value, DISPLAY_HOLD_VALUE)) {
        errno = EINVAL; return -1;
    }
    if (snprintf(path, sizeof(path), "%s/driver", master) >= (int)sizeof(path)) {
        errno = ENAMETOOLONG; return -1;
    }
    struct stat st;
    if (!lstat(path, &st)) { errno = EBUSY; return -1; }
    if (errno != ENOENT) return -1;
    if (snprintf(path, sizeof(path), "%s/driver_override", master) >= (int)sizeof(path)) {
        errno = ENAMETOOLONG; return -1;
    }
    if (read_text(path, value, sizeof(value)) < 0) return -1;
    if (value[0] && strcmp(value, "\n") && strcmp(value, "(null)\n")) {
        errno = EBUSY; return -1;
    }
    if (write_text(path, DISPLAY_HOLD_NAME "\n")) return -1;
    if (read_text(path, value, sizeof(value)) < 0) return -1;
    if (strcmp(value, DISPLAY_HOLD_NAME "\n")) { errno = EIO; return -1; }
    logmsg("display probe held: master=%s override=%s; manual release only", master, DISPLAY_HOLD_NAME);
    return 0;
}

#define USB_FIRST_POLICY "/etc/ktr2/usb-first-coldboot"
#define USB_FIRST_VALUE "ktr2-usb-first-coldboot-v1\n"
#define TRANSPORT_PLAN "/etc/ktr2/modules.transport.plan"
#define OPTIONAL_PLAN "/etc/ktr2/modules.optional.plan"
#define WIFI_POSTLOADER_PLAN "/etc/ktr2/modules.wifi-postloader.plan"
#define WIFI_PRELOADER_PLAN "/etc/ktr2/modules.wifi-preloader.plan"

/* Run an optional module's init in a child. A stuck kernel probe is bounded
 * independently of PID 1. SIGKILL is followed by bounded zombie reaping; if
 * the kernel leaves the child in uninterruptible sleep, PID 1 still records
 * that fact and continues without waiting forever. */
static int insert_module(int fd, const char *path, bool bounded)
{
    if (!bounded) return (int)syscall(SYS_finit_module, fd, "", 0);
    pid_t child = fork();
    if (child < 0) return -1;
    if (!child) {
        int rc = (int)syscall(SYS_finit_module, fd, "", 0);
        int err = rc == 0 ? 0 : errno;
        _exit(err > 0 && err < 256 ? err : rc == 0 ? 0 : EIO);
    }
    int status = 0;
    long long started = monotonic_ms();
    for (;;) {
        pid_t result = waitpid(child, &status, WNOHANG);
        if (result == child) {
            if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return 0;
            errno = WIFEXITED(status) && WEXITSTATUS(status) ? WEXITSTATUS(status) : EIO;
            return -1;
        }
        if (result < 0 && errno != EINTR) return -1;
        long long elapsed = started >= 0 && monotonic_ms() >= started
            ? monotonic_ms() - started : OPTIONAL_MODULE_TIMEOUT_MS;
        if (elapsed >= OPTIONAL_MODULE_TIMEOUT_MS) break;
        if (elapsed >= 1000 && elapsed % 2000 < 100)
            logmsg("module still waiting: path=%s child=%ld elapsed_ms=%lld",
                   path, (long)child, elapsed);
        usleep(100000);
    }
    int timeout_errno = ETIMEDOUT;
    if (kill(child, SIGKILL) < 0 && errno != ESRCH) timeout_errno = errno;
    bool reaped = false;
    for (int attempt = 0; attempt < 20; attempt++) {
        pid_t result = waitpid(child, &status, WNOHANG);
        if (result == child) { reaped = true; break; }
        if (result < 0 && errno == ECHILD) { reaped = true; break; }
        if (result < 0 && errno != EINTR) break;
        usleep(50000);
    }
    logmsg("optional module timeout: path=%s child=%ld timeout_ms=%d kill_errno=%d reaped=%d; parent resumed, plan policy decides continuation",
           path, (long)child, OPTIONAL_MODULE_TIMEOUT_MS,
           timeout_errno == ETIMEDOUT ? 0 : timeout_errno, reaped ? 1 : 0);
    errno = ETIMEDOUT;
    return -1;
}

static int load_module_plan(const char *plan, bool hold_display, bool bounded,
                            bool continue_after_failure)
{
    FILE *f = fopen(plan, "re");
    if (!f) { logmsg("module plan missing"); return -1; }
    uint64_t fingerprint;
    size_t plan_bytes;
    if (plan_fingerprint(f, &fingerprint, &plan_bytes)) {
        int err = errno;
        fclose(f);
        logmsg("module plan fingerprint failed: errno=%d; no modules inserted", err);
        return -1;
    }
    if (hold_display && display_probe_hold(DISPLAY_HOLD_POLICY, DISPLAY_MASTER)) {
        int err = errno;
        fclose(f);
        logmsg("display hold failed: errno=%d; no modules inserted", err);
        return -1;
    }
    logmsg("module phase: plan=%s bounded=%d", plan, bounded);
    logmsg("module plan identity: fnv1a64=%016llx bytes=%zu mono_ms=%lld; correlation-only",
           (unsigned long long)fingerprint, plan_bytes, monotonic_ms());
    char line[1024];
    int inserted = 0, already_present = 0, failed = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!strchr(line, '\n') && !feof(f)) { failed++; break; }
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0] || line[0] == '#') continue;
        if (!module_path(line)) { logmsg("unsafe module plan entry"); failed++; break; }
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "/%s", line);
        int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        struct stat st;
        if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode)) {
            logmsg("module unreadable: %s", line);
            if (fd >= 0) close(fd);
            failed++;
            if (!continue_after_failure) break;
            logmsg("module failure recorded: %s; continuing independent plan entries", line);
            continue;
        }
        /* No force flags, ignored symbol versions, or signature bypasses. */
        logmsg("module begin: path=%s mono_ms=%lld", line, monotonic_ms());
        int rc = insert_module(fd, line, bounded);
        int err = rc == 0 ? 0 : errno;
        close(fd);
        logmsg("module end: path=%s rc=%d errno=%d mono_ms=%lld; hardware-probe=unverified",
               line, rc, err, monotonic_ms());
        if (rc == 0) inserted++;
        else if (err == EEXIST) already_present++;
        else {
            failed++;
            logmsg("module failed: %s: %s", line, strerror(err));
            if (!continue_after_failure) break;
            logmsg("module failure recorded: %s; continuing independent plan entries", line);
        }
        scan_devices();
    }
    if (ferror(f)) failed++;
    fclose(f);
    logmsg("module result: inserted=%d already-present=%d failed=%d; hardware-probe=unverified",
           inserted, already_present, failed);
    return failed ? -1 : 0;
}

/* Only the Wi-Fi cold-boot overlay contains this opt-in policy. Preserve
 * firmware in /run so request_firmware still works after Ubuntu chroot. */
#define CONNINFRA_POLICY "/etc/ktr2/conninfra-coldboot"
#define CONNINFRA_VALUE "ktr2-stock-conninfra-coldboot-v1\n"
static int prepare_conninfra_firmware(void)
{
    char value[128];
    int n = read_text(CONNINFRA_POLICY, value, sizeof(value));
    if (n < 0) return errno == ENOENT ? 0 : -1;
    if (strcmp(value, CONNINFRA_VALUE)) { errno = EINVAL; return -1; }
    if (mkdir_tree("/run/ktr2/firmware", 0755) ||
        mount("/lib/firmware", "/run/ktr2/firmware", NULL, MS_BIND, NULL) ||
        write_text("/sys/module/firmware_class/parameters/path", "/run/ktr2/firmware")) {
        logmsg("conninfra firmware preparation failed: errno=%d", errno);
        return -1;
    }
    logmsg("conninfra firmware ready: /run/ktr2/firmware; retained across root handoff");
    return 0;
}

static int conninfra_coldboot(void)
{
    char value[128];
    int n = read_text(CONNINFRA_POLICY, value, sizeof(value));
    if (n < 0) return errno == ENOENT ? 0 : -1;
    if (strcmp(value, CONNINFRA_VALUE)) { errno = EINVAL; return -1; }
    scan_devices();
    logmsg("conninfra loader begin: after modules before root handoff mono_ms=%lld", monotonic_ms());
    pid_t child = fork();
    if (child < 0) { logmsg("conninfra fork failed: errno=%d", errno); return -1; }
    if (!child) {
        int fd = open("/run/ktr2/conninfra-loader.log", O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0 || dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0) _exit(126);
        if (fd > STDERR_FILENO) close(fd);
        char *const argv[] = {"/sbin/conninfra_loader_linux", "--init", NULL};
        char *const envp[] = {"PATH=/sbin:/bin", NULL};
        execve(argv[0], argv, envp);
        perror("exec conninfra_loader_linux");
        _exit(127);
    }
    /* The driver may block in ioctl. Keep the Ubuntu console reachable even
     * on that failure; a killed D-state child cannot be synchronously reaped. */
    int status = 0;
    bool done = false;
    for (int attempt = 0; attempt < CONNINFRA_LOADER_TIMEOUT_MS / 100; attempt++) {
        pid_t result = waitpid(child, &status, WNOHANG);
        if (result == child) { done = true; break; }
        if (result < 0 && errno != EINTR) break;
        usleep(100000);
    }
    if (!done) {
        kill(child, SIGKILL);
        waitpid(child, &status, WNOHANG);
        logmsg("conninfra loader timeout: pid=%ld timeout_ms=%d; continuing to Ubuntu, no retry",
               (long)child, CONNINFRA_LOADER_TIMEOUT_MS);
    }
    FILE *output = fopen("/run/ktr2/conninfra-loader.log", "re");
    if (output) {
        char line[512];
        for (int i = 0; i < 64 && fgets(line, sizeof(line), output); i++) {
            line[strcspn(line, "\r\n")] = 0;
            logmsg("conninfra loader: %s", line);
        }
        fclose(output);
    }
    scan_devices();
    int rc = done && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    logmsg("conninfra loader end: rc=%d mono_ms=%lld; Wi-Fi power-on/link not verified", rc, monotonic_ms());
    return rc;
}

static int write_text(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t n = strlen(value);
    ssize_t written;
    do { written = write(fd, value, n); } while (written < 0 && errno == EINTR);
    int err = written < 0 ? errno : EIO;
    close(fd);
    if (written == (ssize_t)n) return 0;
    errno = err;
    return -1;
}

static int write_state_text(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    size_t n = strlen(value);
    ssize_t written;
    do { written = write(fd, value, n); } while (written < 0 && errno == EINTR);
    int err = written < 0 ? errno : EIO;
    close(fd);
    if (written == (ssize_t)n) return 0;
    errno = err;
    return -1;
}

#define USB_FIRST_POLICY "/etc/ktr2/usb-first-coldboot"

/* A gadget is usable only in the kernel's device data role. Never force the
 * role from PID 1: a host-role controller must remain untouched. Some vendor
 * kernels do not expose /sys/class/usb_role even though their UDC is usable;
 * in that case an existing UDC is positive device-role evidence, while an
 * explicit host role still wins and blocks the gadget. */
static int usb_device_role(void)
{
    int device = 0, host = 0;
    DIR *dir = opendir("/sys/class/usb_role");
    if (dir) {
        struct dirent *entry;
        while ((entry = readdir(dir))) {
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..") ||
                !safe_name(entry->d_name)) continue;
            char path[PATH_MAX], value[64];
            if (snprintf(path, sizeof(path), "/sys/class/usb_role/%s/role", entry->d_name) >= (int)sizeof(path))
                continue;
            if (read_text(path, value, sizeof(value)) < 0) continue;
            value[strcspn(value, "\r\n")] = 0;
            logmsg("USB role: path=%s value=%s", path, value);
            if (!strcmp(value, "device")) device = 1;
            else if (!strcmp(value, "host")) host = 1;
        }
        closedir(dir);
    } else if (errno != ENOENT) {
        logmsg("USB role class unavailable: errno=%d", errno);
    }
    if (host && !device) { errno = EBUSY; return 0; }
    if (device) return 1;

    /* Older MTK Type-C glue exposes the role below the platform device rather
     * than through the class. Read-only probing is enough; no role is forced. */
    const char *const role_paths[] = {
        "/sys/bus/platform/devices/11201000.usb0/role",
        "/sys/bus/platform/devices/11201000.usb0/usb_role/role",
        "/sys/devices/platform/11201000.usb0/role",
        "/sys/devices/platform/11201000.usb0/usb_role/role",
    };
    for (size_t i = 0; i < sizeof(role_paths) / sizeof(role_paths[0]); i++) {
        char value[64];
        if (read_text(role_paths[i], value, sizeof(value)) < 0) continue;
        value[strcspn(value, "\r\n")] = 0;
        logmsg("USB role fallback: path=%s value=%s", role_paths[i], value);
        if (!strcmp(value, "host")) { errno = EBUSY; return 0; }
        if (!strcmp(value, "device") || !strcmp(value, "peripheral")) return 1;
    }

    /* A UDC is created only for a peripheral-capable controller. This is the
     * safe compatibility path for kernels without a role-switch class. */
    dir = opendir(USB_UDC_ROOT);
    if (dir) {
        struct dirent *entry;
        while ((entry = readdir(dir))) {
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..") ||
                !safe_name(entry->d_name)) continue;
            char path[PATH_MAX];
            if (snprintf(path, sizeof(path), "%s/%s", USB_UDC_ROOT, entry->d_name) >= (int)sizeof(path))
                continue;
            if (access(path, F_OK) == 0) {
                closedir(dir);
                logmsg("USB role fallback: no role attribute; usable UDC=%s", entry->d_name);
                return 1;
            }
        }
        closedir(dir);
    }
    errno = ENODEV;
    return -1;
}

static int clear_stale_udc_binding(const char *base)
{
    char path[PATH_MAX], bound[USB_UDC_NAME_MAX];
    if (snprintf(path, sizeof(path), "%s/UDC", base) >= (int)sizeof(path)) {
        errno = ENAMETOOLONG; return -1;
    }
    int n = read_text(path, bound, sizeof(bound));
    if (n < 0) return errno == ENOENT ? 0 : -1;
    bound[strcspn(bound, "\r\n")] = 0;
    if (!bound[0]) return 0;
    char udc[PATH_MAX];
    if (snprintf(udc, sizeof(udc), "%s/%s", USB_UDC_ROOT, bound) >= (int)sizeof(udc)) {
        errno = ENAMETOOLONG; return -1;
    }
    if (access(udc, F_OK) == 0) return 0;
    logmsg("USB stale UDC binding cleared: gadget=%s old=%s", base, bound);
    /* ConfigFS store callbacks require a nonempty write to clear UDC. */
    return write_text(path, "\n");
}
static int select_udc(void)
{
    char preferred[PATH_MAX];
    if (snprintf(preferred, sizeof(preferred), "%s/%s", USB_UDC_ROOT,
                 USB_PREFERRED_UDC) >= (int)sizeof(preferred)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (access(preferred, F_OK) == 0) {
        snprintf(selected_udc, sizeof(selected_udc), "%s", USB_PREFERRED_UDC);
        snprintf(selected_udc_path, sizeof(selected_udc_path), "%s", preferred);
        logmsg("USB UDC selected: name=%s policy=preferred", selected_udc);
        return 0;
    }
    DIR *dir = opendir(USB_UDC_ROOT);
    if (!dir) return -1;
    char candidate[USB_UDC_NAME_MAX] = "";
    unsigned int count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..") ||
            !safe_name(entry->d_name))
            continue;
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/%s", USB_UDC_ROOT,
                     entry->d_name) >= (int)sizeof(path) || access(path, F_OK))
            continue;
        count++;
        if (count == 1) snprintf(candidate, sizeof(candidate), "%s", entry->d_name);
    }
    closedir(dir);
    if (count != 1) {
        errno = count ? EEXIST : ENODEV;
        logmsg("USB UDC selection failed: candidates=%u errno=%d", count, errno);
        return -1;
    }
    snprintf(selected_udc, sizeof(selected_udc), "%s", candidate);
    if (snprintf(selected_udc_path, sizeof(selected_udc_path), "%s/%s",
                 USB_UDC_ROOT, selected_udc) >= (int)sizeof(selected_udc_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    logmsg("USB UDC selected: name=%s policy=unique-only", selected_udc);
    return 0;
}

/* ConfigFS may already be mounted by the bootloader's early userspace. A
 * second mount returns EBUSY even though the existing tree is usable; inspect
 * the filesystem type and required top-level directory before attempting it. */
#ifndef CONFIGFS_MAGIC
#define CONFIGFS_MAGIC 0x62656570
#endif
static bool configfs_ready(const char *mountpoint)
{
    struct statfs fs;
    struct stat st;
    char gadget_root[PATH_MAX];
    if (!mountpoint || statfs(mountpoint, &fs) < 0 ||
        (unsigned long)fs.f_type != (unsigned long)CONFIGFS_MAGIC)
        return false;
    if (snprintf(gadget_root, sizeof(gadget_root), "%s/usb_gadget", mountpoint) >= (int)sizeof(gadget_root))
        return false;
    return lstat(gadget_root, &st) == 0 && S_ISDIR(st.st_mode);
}

/* A UDC can have a ConfigFS owner before the Linux PID 1 runs. The owner is
 * safe to replace only when the controller is not attached to a host. The
 * vendor Android path commonly leaves a gadget bound while the state is
 * "not attached"/"UNKNOWN"; treating that as permanent ownership prevents
 * the Linux ACM console from ever enumerating. Unknown non-empty states stay
 * protected so an active host is never disconnected by guesswork. */
static int udc_host_active(const char *udc)
{
    if (!udc || !safe_name(udc)) return -1;
    char path[PATH_MAX], state[64];
    if (snprintf(path, sizeof(path), "%s/%s/state", USB_UDC_ROOT, udc) >= (int)sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (read_text(path, state, sizeof(state)) < 0) return -1;
    trim_line(state);
    if (!state[0] || !strcmp(state, "not attached") || !strcmp(state, "UNKNOWN") ||
        !strcmp(state, "unknown") || !strcmp(state, "disconnected")) {
        logmsg("USB UDC owner is inactive: udc=%s state=%s", udc, state[0] ? state : "<empty>");
        return 0;
    }
    if (!strcmp(state, "configured") || !strcmp(state, "connected") ||
        !strcmp(state, "addressed") || !strcmp(state, "default") ||
        !strcmp(state, "attached") || !strcmp(state, "powered")) {
        logmsg("USB UDC host attachment is active: udc=%s state=%s", udc, state);
        return 1;
    }
    logmsg("USB UDC state is unknown; preserving owner: udc=%s state=%s", udc, state);
    return -1;
}

/* A bootloader or Android init may already own the UDC with another ConfigFS
 * gadget. The Linux image is explicitly opting into ACM diagnostics, so the
 * well-known Android gadget (Google VID or ADB/gser functions) is a stale
 * handoff owner and may be detached. This causes one intentional USB
 * disconnect followed by host re-enumeration as ACM. Unknown gadgets remain
 * protected, especially when a host may be using them. */
static bool android_gadget(const char *gadget)
{
    char path[PATH_MAX], vendor[64], product[64];
    if (!gadget || snprintf(path, sizeof(path), "%s/idVendor", gadget) >= (int)sizeof(path))
        return false;
    if (read_text(path, vendor, sizeof(vendor)) >= 0) {
        trim_line(vendor);
        if (!strcmp(vendor, "0x18d1") || !strcmp(vendor, "18d1")) return true;
    }
    if (snprintf(path, sizeof(path), "%s/idProduct", gadget) >= (int)sizeof(path))
        return false;
    if (read_text(path, product, sizeof(product)) >= 0) {
        trim_line(product);
        /* The Android composite product is not unique, so only use it as
         * supporting evidence together with the standard function names. */
    }
    const char *functions[] = {"ffs.adb", "gser.gs0", "gser.gs1", "gser.gs2"};
    for (size_t i = 0; i < sizeof(functions) / sizeof(functions[0]); i++) {
        if (snprintf(path, sizeof(path), "%s/functions/%s", gadget, functions[i]) >= (int)sizeof(path))
            continue;
        if (access(path, F_OK) == 0) return true;
    }
    return false;
}

static bool other_gadget_bound(const char *ours)
{
    DIR *dir = opendir("/config/usb_gadget");
    if (!dir) return false;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..") ||
            !safe_name(entry->d_name))
            continue;
        char gadget[PATH_MAX], udc_path[PATH_MAX], bound[USB_UDC_NAME_MAX];
        if (snprintf(gadget, sizeof(gadget), "/config/usb_gadget/%s", entry->d_name) >= (int)sizeof(gadget) ||
            !strcmp(gadget, ours) ||
            snprintf(udc_path, sizeof(udc_path), "%s/UDC", gadget) >= (int)sizeof(udc_path))
            continue;
        int n = read_text(udc_path, bound, sizeof(bound));
        if (n < 0) continue;
        bound[strcspn(bound, "\r\n")] = 0;
        if (bound[0]) {
            int active = udc_host_active(bound);
            if (android_gadget(gadget)) {
                if (write_text(udc_path, "\n")) {
                    logmsg("USB Android gadget handoff failed: gadget=%s udc=%s errno=%d",
                           gadget, bound, errno);
                    closedir(dir);
                    return true;
                }
                logmsg("USB Android gadget detached for ACM handoff: gadget=%s udc=%s; host re-enumeration expected",
                       gadget, bound);
                continue;
            }
            if (active != 0) {
                logmsg("USB ownership preserved: gadget=%s udc=%s host_state=%s",
                       gadget, bound, active > 0 ? "active" : "unknown");
                closedir(dir);
                return true;
            }
            if (write_text(udc_path, "\n")) {
                logmsg("USB inactive gadget could not be detached: gadget=%s udc=%s errno=%d",
                       gadget, bound, errno);
                closedir(dir);
                return true;
            }
            logmsg("USB inactive gadget detached without host disconnect: gadget=%s udc=%s",
                   gadget, bound);
        }
    }
    closedir(dir);
    return false;
}

/* The ConfigFS directory is not the only source of truth on vendor kernels:
 * a legacy gadget or a partially torn-down Android gadget can still own the
 * UDC while its ConfigFS node is absent. Check the selected controller again
 * immediately before binding, and refuse the bind rather than disconnecting
 * the existing host connection. */
static bool udc_claimed_by_other(const char *udc, const char *ours)
{
    bool android_detached = false;
    DIR *dir = opendir("/config/usb_gadget");
    if (dir) {
        struct dirent *entry;
        while ((entry = readdir(dir))) {
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..") ||
                !safe_name(entry->d_name))
                continue;
            char gadget[PATH_MAX], udc_path[PATH_MAX], bound[USB_UDC_NAME_MAX];
            if (snprintf(gadget, sizeof(gadget), "/config/usb_gadget/%s", entry->d_name) >= (int)sizeof(gadget) ||
                !strcmp(gadget, ours) ||
                snprintf(udc_path, sizeof(udc_path), "%s/UDC", gadget) >= (int)sizeof(udc_path))
                continue;
            int n = read_text(udc_path, bound, sizeof(bound));
            if (n < 0) continue;
            bound[strcspn(bound, "\r\n")] = 0;
            if (!strcmp(bound, udc)) {
                if (android_gadget(gadget)) {
                    if (write_text(udc_path, "\n")) {
                        logmsg("USB Android gadget final handoff failed: gadget=%s udc=%s errno=%d",
                               gadget, udc, errno);
                        closedir(dir);
                        return true;
                    }
                    logmsg("USB Android gadget detached during final ACM claim: gadget=%s udc=%s; host re-enumeration expected",
                           gadget, udc);
                    android_detached = true;
                    continue;
                }
                logmsg("USB selected UDC is already owned: gadget=%s udc=%s", gadget, udc);
                closedir(dir);
                return true;
            }
        }
        closedir(dir);
    }
    if (android_detached) {
        /* The UDC state can remain configured briefly after ConfigFS unbind.
         * Wait only for the kernel to report the old host link gone; never
         * force a role change or write a second gadget during this window. */
        for (int attempt = 0; attempt < 20; attempt++) {
            int active = udc_host_active(udc);
            if (active == 0) break;
            usleep(100000);
        }
    }
    int active = udc_host_active(udc);
    if (active > 0) {
        logmsg("USB selected UDC is already attached to a host: udc=%s", udc);
        return true;
    }
    if (active < 0) {
        logmsg("USB selected UDC ownership is indeterminate: udc=%s", udc);
        return true;
    }
    return false;
}

/* ConfigFS resolves the target at symlink syscall time against the caller's
 * cwd. PID 1 runs at /, so use an absolute target. Q10 exposes its own relative
 * readlink spelling; compare resolved objects when the link already exists. */
static int link_usb_function(const char *base)
{
    char link[PATH_MAX], target[PATH_MAX], existing[PATH_MAX], expected[PATH_MAX];
    if (!base || base[0] != '/') { errno = EINVAL; return -1; }
    if (snprintf(link, sizeof(link), "%s/configs/c.1/acm.gs0", base) >= (int)sizeof(link) ||
        snprintf(target, sizeof(target), "%s/functions/acm.gs0", base) >= (int)sizeof(target)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (symlink(target, link) == 0) return 0;
    if (errno != EEXIST) return -1;
    if (!realpath(link, existing) || !realpath(target, expected)) return -1;
    if (strcmp(existing, expected)) { errno = EEXIST; return -1; }
    logmsg("USB ACM link already present: %s target=%s", link, existing);
    return 0;
}

static void usb_snapshot(const char *stage)
{
    logmsg("USB snapshot clock stage=%s udc=%s mono_ms=%lld", stage,
           selected_udc[0] ? selected_udc : "<none>", monotonic_ms());
    /* A pre-bind failure still needs role/UDC evidence. Observing the preferred
     * controller here does not claim it or change selected_udc. */
    const char *udc_path = selected_udc_path[0] ? selected_udc_path : USB_UDC_ROOT "/" USB_PREFERRED_UDC;
    const char *udc_name = selected_udc[0] ? selected_udc : USB_PREFERRED_UDC;
    char state[PATH_MAX], speed[PATH_MAX], runtime[PATH_MAX], role[PATH_MAX];
    char mode[PATH_MAX], soft_connect[PATH_MAX];
    if (snprintf(state, sizeof(state), "%s/state", udc_path) >= (int)sizeof(state) ||
        snprintf(speed, sizeof(speed), "%s/current_speed", udc_path) >= (int)sizeof(speed) ||
        snprintf(runtime, sizeof(runtime), "%s/device/power/runtime_status", udc_path) >= (int)sizeof(runtime) ||
        snprintf(role, sizeof(role), "/sys/class/usb_role/%s-role-switch/role", udc_name) >= (int)sizeof(role) ||
        snprintf(mode, sizeof(mode), "/sys/devices/platform/soc/%s/mode", udc_name) >= (int)sizeof(mode) ||
        snprintf(soft_connect, sizeof(soft_connect), "%s/soft_connect", udc_path) >= (int)sizeof(soft_connect)) {
        logmsg("USB snapshot stage=%s path construction failed", stage);
        return;
    }
    const char *paths[] = {
        state, speed, runtime, role, mode, soft_connect,
        "/sys/class/tty/ttyGS0/dev", USB_GADGET_BASE "/UDC",
    };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        char value[128];
        if (read_text(paths[i], value, sizeof(value)) < 0)
            logmsg("USB snapshot stage=%s path=%s unavailable errno=%d", stage, paths[i], errno);
        else {
            value[strcspn(value, "\r\n")] = 0;
            logmsg("USB snapshot stage=%s path=%s value=%s", stage, paths[i], value);
        }
    }
}

/* The early userspace mounts a plain tmpfs over /dev because this Android
 * kernel does not provide devtmpfs. ConfigFS creates ttyGS0 in sysfs after
 * the ACM function is bound, but it cannot populate that tmpfs. Discover the
 * kernel-assigned character device number from sysfs and create the exact
 * node before opening it; never guess a major/minor pair. */
static int open_acm_log(void)
{
    const char *sysfs_dev = "/sys/class/tty/ttyGS0/dev";
    char text[64];
    unsigned int major, minor;
    for (int attempt = 0; attempt < 50; attempt++) {
        if (read_text(sysfs_dev, text, sizeof(text)) >= 0 &&
            parse_dev_number(text, &major, &minor)) {
            if (node("ttyGS0", S_IFCHR, major, minor)) {
                logmsg("ACM node creation failed: major=%u minor=%u errno=%d",
                       major, minor, errno);
                return -1;
            }
            int fd = open_log_node("ttyGS0", major, minor);
            if (fd >= 0) {
                logmsg("ACM tty opened from sysfs: major=%u minor=%u", major, minor);
                return fd;
            }
            logmsg("ACM node open failed: major=%u minor=%u errno=%d",
                   major, minor, errno);
            return -1;
        }
        usleep(100000);
    }
    errno = ENODEV;
    logmsg("ACM sysfs device number unavailable: path=%s", sysfs_dev);
    return -1;
}

/* Only these fixed standard sysfs attributes are read. Never open a watchdog
 * device, issue an ioctl, poke registers, write roles, or rebind drivers here.
 * This is bounded by entries/bytes, not a guarantee of driver read latency. */
static void passive_attribute(const char *stage, const char *path)
{
    char value[192];
    int n = read_text(path, value, sizeof(value));
    if (n < 0) {
        int err = errno;
        logmsg("passive snapshot stage=%s path=%s unavailable errno=%d mono_ms=%lld",
               stage, path, err, monotonic_ms());
        return;
    }
    /* Preserve multiline extcon state in one record, with truncation explicit. */
    for (int i = 0; i < n; i++) {
        if (value[i] == '\n' || value[i] == '\r') value[i] = ';';
        else if ((unsigned char)value[i] < 32 || (unsigned char)value[i] > 126) value[i] = '?';
    }
    logmsg("passive snapshot stage=%s path=%s value=%s possibly_truncated=%d mono_ms=%lld",
           stage, path, value, n == (int)sizeof(value) - 1, monotonic_ms());
}

static void passive_class(const char *stage, const char *base,
                          const char *const *attributes, size_t count)
{
    DIR *dir = opendir(base);
    if (!dir) {
        int err = errno;
        logmsg("passive class stage=%s path=%s unavailable errno=%d", stage, base, err);
        return;
    }
    unsigned int seen = 0;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        if (!safe_name(entry->d_name) || strchr(entry->d_name, '/')) continue;
        if (seen++ >= 8) {
            logmsg("passive class stage=%s path=%s truncated limit=8", stage, base);
            break;
        }
        for (size_t i = 0; i < count; i++) {
            char path[PATH_MAX];
            int n = snprintf(path, sizeof(path), "%s/%s/%s", base, entry->d_name, attributes[i]);
            if (n > 0 && n < (int)sizeof(path)) passive_attribute(stage, path);
        }
    }
    if (!seen) logmsg("passive class stage=%s path=%s empty", stage, base);
    closedir(dir);
}

static void passive_snapshot(const char *stage)
{
    logmsg("passive snapshot begin stage=%s mono_ms=%lld; sysfs-only no watchdog-device access",
           stage, monotonic_ms());
    const char *const paths[] = {
        "/sys/module/mtk_wdt/initstate",
        "/sys/module/watchdog/parameters/handle_boot_enabled",
        "/sys/module/watchdog/parameters/open_timeout",
        "/sys/class/watchdog/watchdog0/identity",
        "/sys/class/watchdog/watchdog0/state",
        "/sys/class/watchdog/watchdog0/timeout",
        "/sys/class/watchdog/watchdog0/timeleft",
        "/sys/class/watchdog/watchdog0/nowayout",
        "/sys/class/watchdog/watchdog0/bootstatus",
        "/sys/class/watchdog/watchdog0/status",
        "/sys/class/typec/port0/data_role",
        "/sys/class/typec/port0/power_role",
        "/sys/class/typec/port0/port_type",
        "/sys/class/typec/port0/power_operation_mode",
    };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) passive_attribute(stage, paths[i]);
    const char *const extcon[] = {"name", "state"};
    const char *const supply[] = {"type", "online", "usb_type", "status"};
    passive_class(stage, "/sys/class/extcon", extcon, sizeof(extcon) / sizeof(extcon[0]));
    passive_class(stage, "/sys/class/power_supply", supply, sizeof(supply) / sizeof(supply[0]));
    logmsg("passive snapshot end stage=%s mono_ms=%lld", stage, monotonic_ms());
}

static void board_snapshot(const char *stage)
{
    const char *devices[] = {
        "/sys/bus/platform/devices/11201000.usb0",
        "/sys/bus/platform/devices/112b0000.ufshci",
        "/sys/bus/platform/devices/extcon-usb",
        "/sys/bus/platform/devices/1c00a000.watchdog",
        "/sys/bus/platform/devices/11280000.i2c:mt6375@34:chg",
        "/sys/bus/platform/devices/11280000.i2c:mt6375@34:tcpc",
        "/sys/bus/platform/devices/rt-pd-manager",
        "/sys/bus/platform/devices/firmware:scmi",
    };
    for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++) {
        char path[PATH_MAX], target[PATH_MAX], value[128];
        snprintf(path, sizeof(path), "%s/driver", devices[i]);
        ssize_t n = readlink(path, target, sizeof(target) - 1);
        if (n >= 0) target[n] = 0;
        logmsg("board snapshot stage=%s device=%s driver=%s", stage, devices[i], n >= 0 ? target : "unbound-or-absent");
        snprintf(path, sizeof(path), "%s/waiting_for_supplier", devices[i]);
        if (read_text(path, value, sizeof(value)) >= 0) {
            value[strcspn(value, "\r\n")] = 0;
            logmsg("board snapshot device=%s waiting_for_supplier=%s", devices[i], value);
        }
        if (!strcmp(devices[i], "/sys/bus/platform/devices/11201000.usb0") ||
            !strcmp(devices[i], "/sys/bus/platform/devices/extcon-usb")) {
            DIR *suppliers = opendir(devices[i]);
            if (suppliers) {
                struct dirent *supplier;
                unsigned int count = 0;
                while ((supplier = readdir(suppliers)) && count < 32) {
                    if (strncmp(supplier->d_name, "supplier:", 9)) continue;
                    if (snprintf(path, sizeof(path), "%s/%s/supplier/driver", devices[i],
                                 supplier->d_name) >= (int)sizeof(path)) continue;
                    n = readlink(path, target, sizeof(target) - 1);
                    int err = n < 0 ? errno : 0;
                    if (n >= 0) target[n] = 0;
                    logmsg("board snapshot supplier device=%s link=%s driver=%s errno=%d",
                           devices[i], supplier->d_name, n >= 0 ? target : "unbound-or-unexposed", err);
                    if (snprintf(path, sizeof(path), "%s/%s/status", devices[i],
                                 supplier->d_name) < (int)sizeof(path) &&
                        read_text(path, value, sizeof(value)) >= 0) {
                        trim_line(value);
                        logmsg("board snapshot supplier device=%s link=%s status=%s",
                               devices[i], supplier->d_name, value);
                    }
                    count++;
                }
                if (!count) logmsg("board snapshot supplier device=%s links=none", devices[i]);
                closedir(suppliers);
            } else {
                logmsg("board snapshot supplier device=%s unavailable errno=%d", devices[i], errno);
            }
        }
    }
    DIR *dir = opendir("/sys/class/block");
    if (dir) {
        unsigned int count = 0;
        struct dirent *entry;
        while ((entry = readdir(dir)) && count < 32) {
            if (strncmp(entry->d_name, "mmcblk", 6) && strncmp(entry->d_name, "sd", 2)) continue;
            logmsg("block observed: %s; mount/readiness not verified", entry->d_name);
            count++;
        }
        if (!count) logmsg("no SD/UFS block device observed at stage=%s", stage);
        closedir(dir);
    }
}

static bool kernel_record_relevant(const char *record)
{
    const char *const needles[] = {
        "drm", "dsi", "ft8707", "panel", "backlight", "framebuffer",
        "mali", "panthor", "panfrost", "gpu", "gpueb", "firmware",
        "conninfra", "connsys", "wlan", "wifi", "mt76", "rtw"
    };
    for (size_t i = 0; i < sizeof(needles) / sizeof(needles[0]); i++)
        if (strstr(record, needles[i])) return true;
    return false;
}

/* Read-only kernel evidence is captured before rootfs handoff. Module return
 * codes only prove that finit_module returned; this snapshot is the separate
 * probe/error evidence needed for display, GPU and Wi-Fi acceptance. */
static void kernel_capability_log(const char *stage)
{
    int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        logmsg("kernel capability log stage=%s unavailable errno=%d", stage, errno);
        return;
    }
    char record[4096];
    unsigned int seen = 0, relevant = 0;
    for (unsigned int attempt = 0; attempt < 256; attempt++) {
        ssize_t n = read(fd, record, sizeof(record) - 1);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (n <= 0) break;
        record[n] = 0;
        for (ssize_t i = 0; i < n; i++) {
            unsigned char ch = (unsigned char)record[i];
            if (ch == '\n' || ch == '\r') record[i] = ' ';
            else if (ch < 32 || ch > 126) record[i] = '?';
        }
        seen++;
        if (kernel_record_relevant(record)) {
            relevant++;
            logmsg("kernel capability stage=%s record=%s", stage, record);
        }
    }
    close(fd);
    logmsg("kernel capability summary stage=%s records=%u relevant=%u; probe-result=unverified",
           stage, seen, relevant);
}

static void capability_snapshot(const char *stage)
{
    logmsg("capability snapshot begin stage=%s mono_ms=%lld; sysfs/dev read-only",
           stage, monotonic_ms());
    const char *const drm[] = {"status", "enabled", "modes", "name", "dev"};
    const char *const graphics[] = {"name", "virtual_size", "bits_per_pixel", "dev"};
    const char *const backlight[] = {"brightness", "actual_brightness", "max_brightness", "type"};
    const char *const net[] = {"operstate", "carrier", "type", "address"};
    passive_class(stage, "/sys/class/drm", drm, sizeof(drm) / sizeof(drm[0]));
    passive_class(stage, "/sys/class/graphics", graphics, sizeof(graphics) / sizeof(graphics[0]));
    passive_class(stage, "/sys/class/backlight", backlight, sizeof(backlight) / sizeof(backlight[0]));
    passive_class(stage, "/sys/class/net", net, sizeof(net) / sizeof(net[0]));

    DIR *platform = opendir("/sys/bus/platform/devices");
    if (platform) {
        struct dirent *entry;
        unsigned int seen = 0;
        while ((entry = readdir(platform)) && seen < 64) {
            if (!safe_name(entry->d_name) ||
                (!strstr(entry->d_name, "dsi") && !strstr(entry->d_name, "disp") &&
                 !strstr(entry->d_name, "mmsys") && !strstr(entry->d_name, "mali") &&
                 !strstr(entry->d_name, "gpu") && !strstr(entry->d_name, "gpueb") &&
                 !strstr(entry->d_name, "conn") && !strstr(entry->d_name, "wlan") &&
                 !strstr(entry->d_name, "wifi")))
                continue;
            char driver_path[PATH_MAX], target[PATH_MAX];
            snprintf(driver_path, sizeof(driver_path),
                     "/sys/bus/platform/devices/%s/driver", entry->d_name);
            ssize_t n = readlink(driver_path, target, sizeof(target) - 1);
            if (n >= 0) target[n] = 0;
            logmsg("platform capability stage=%s device=%s driver=%s", stage,
                   entry->d_name, n >= 0 ? target : "unbound-or-absent");
            seen++;
        }
        if (!seen) logmsg("platform capability stage=%s no display/gpu/wifi names observed", stage);
        closedir(platform);
    } else {
        logmsg("platform capability stage=%s unavailable errno=%d", stage, errno);
    }
    kernel_capability_log(stage);
    logmsg("capability snapshot end stage=%s mono_ms=%lld; hardware-function=unverified",
           stage, monotonic_ms());
}

static int usb_fail(const char *stage)
{
    int err = errno;
    snprintf(usb_failure_stage, sizeof(usb_failure_stage), "%s", stage);
    usb_failure_errno = err;
    logmsg("USB diagnostics failed at %s: errno=%d %s", stage, err, strerror(err));
    usb_snapshot(stage);
    errno = err;
    return -1;
}

static int usb_diagnostics(void)
{
    /* Android's MT6878 userspace mounts configfs at /config. */
    const char *configfs = "/config";
    const char *base = USB_GADGET_BASE;
    /* The rootfs handoff preserves /config, so a previous early mount is
     * expected. Only mount when it is not already a usable ConfigFS tree. */
    if (!configfs_ready(configfs)) {
        if (mount_fs("configfs", configfs, "configfs", 0, NULL) &&
            !configfs_ready(configfs))
            return usb_fail("mount-configfs");
    } else {
        logmsg("configfs already mounted and usable: %s", configfs);
    }
    if (!configfs_ready(configfs)) return usb_fail("verify-configfs");
    char path[PATH_MAX];
    /* A different gadget owns the controller. Leave its descriptors and UDC
     * binding untouched; tearing it down is what made the previous image
     * disconnect from the host. */
    if (other_gadget_bound(base)) {
        /* Never tear down a gadget that may already be enumerated by the
         * host. Android/bootloader gadgets can be transient during handoff,
         * so wait briefly for a clean release before claiming the UDC. A
         * persistent owner is a real failure: rootfs must not report ttyGS0
         * as available when this process never created it. */
        logmsg("USB diagnostics waiting for another gadget to release the UDC");
        bool owner_busy = true;
        for (int attempt = 0; attempt < 20; attempt++) {
            usleep(250000);
            if (!other_gadget_bound(base)) {
                owner_busy = false;
                break;
            }
        }
        if (owner_busy) {
            errno = EBUSY;
            return usb_fail("other-gadget-owner");
        }
        logmsg("USB previous gadget released; continuing with KTR2 ACM setup");
    }
    /* If ktr2_diag is already bound and healthy, keep the host link alive.
     * ConfigFS attributes cannot be safely rewritten while a gadget is live. */
    snprintf(path, sizeof(path), "%s/UDC", base);
    char existing_bound[USB_UDC_NAME_MAX];
    int existing_len = read_text(path, existing_bound, sizeof(existing_bound));
    if (existing_len >= 0) {
        existing_bound[strcspn(existing_bound, "\r\n")] = 0;
        if (existing_bound[0]) {
            char existing_udc[PATH_MAX];
            if (snprintf(existing_udc, sizeof(existing_udc), "%s/%s", USB_UDC_ROOT,
                         existing_bound) < (int)sizeof(existing_udc) &&
                access(existing_udc, F_OK) == 0) {
                snprintf(selected_udc, sizeof(selected_udc), "%s", existing_bound);
                snprintf(selected_udc_path, sizeof(selected_udc_path), "%s", existing_udc);
                logmsg("USB ktr2_diag already bound: udc=%s; preserving host link", existing_bound);
                usb_snapshot("existing-bound");
                scan_devices();
                usb_log = open_acm_log();
                if (usb_log < 0) return usb_fail("open-existing-ttyGS0");
                return 0;
            }
        }
    } else if (errno != ENOENT) {
        return usb_fail("read-udc-before-mutation");
    }
    const struct { const char *name, *value; } fields[] = {
        /* 0x0102 is the Linux Foundation serial-gadget product. 0x0104 is
         * the multifunction/RNDIS product and makes Windows bind the ACM
         * interface to usbrndis6 instead of exposing a COM port. */
        {"idVendor", "0x1d6b"}, {"idProduct", "0x0102"},
        {"bcdDevice", "0x0001"}, {"bcdUSB", "0x0200"},
        {"strings/0x409/serialnumber", "KTR2-LINUX-DEVEL"},
        {"strings/0x409/manufacturer", "Linux development"},
        {"strings/0x409/product", "KT-R2 read-only boot diagnostics"},
        {"configs/c.1/strings/0x409/configuration", "ACM diagnostic output"},
        {"configs/c.1/MaxPower", "100"},
    };
    /* Bind only the ACM function; the serial-gadget product ID above avoids
     * Windows treating this diagnostic-only interface as RNDIS. */
    const char *dirs[] = {"strings/0x409", "configs/c.1/strings/0x409", "functions/acm.gs0"};
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        snprintf(path, sizeof(path), "%s/%s", base, dirs[i]);
        if (mkdir_tree(path, 0755)) return usb_fail(dirs[i]);
    }
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        snprintf(path, sizeof(path), "%s/%s", base, fields[i].name);
        if (write_text(path, fields[i].value)) return usb_fail(fields[i].name);
    }
    if (clear_stale_udc_binding(base)) return usb_fail("clear-stale-udc");
    snprintf(path, sizeof(path), "%s/UDC", base);
    char old_bound[USB_UDC_NAME_MAX];
    int bound_len = read_text(path, old_bound, sizeof(old_bound));
    if (bound_len >= 0) {
        old_bound[strcspn(old_bound, "\r\n")] = 0;
        if (old_bound[0]) {
            logmsg("USB unbinding existing gadget before ConfigFS mutation: udc=%s", old_bound);
            if (write_text(path, "\n")) return usb_fail("unbind-before-link-migration");
        }
    } else if (errno != ENOENT) {
        return usb_fail("read-udc-before-link-migration");
    }
    if (link_usb_function(base)) return usb_fail("link-acm.gs0");
    int role = usb_device_role();
    if (role <= 0) return usb_fail(role == 0 ? "role-not-device" : "role-unavailable");
    logmsg("USB function linked and role=device; target=%s/functions/acm.gs0; host enumeration is a separate stage", base);
    /* Bounded observation only: never force USB role, VBUS, or driver binding. */
    for (int attempt = 0; attempt < 50; attempt++) {
        if (select_udc() == 0) break;
        scan_devices();
        usleep(100000);
    }
    if (!selected_udc[0]) return usb_fail("find-udc");
    if (udc_claimed_by_other(selected_udc, base)) {
        errno = EBUSY;
        return usb_fail("selected-udc-owned-by-other");
    }
    usb_snapshot("before-bind");
    snprintf(path, sizeof(path), "%s/UDC", base);
    if (write_text(path, selected_udc)) return usb_fail("bind-udc");
    char bound[USB_UDC_NAME_MAX];
    if (read_text(path, bound, sizeof(bound)) < 0) return usb_fail("verify-udc-read");
    bound[strcspn(bound, "\r\n")] = 0;
    if (strcmp(bound, selected_udc)) {
        errno = EIO;
        logmsg("USB bind verification failed: requested=%s actual=%s", selected_udc, bound);
        return usb_fail("verify-udc");
    }
    if (usb_device_role() != 1) return usb_fail("role-changed-before-tty");
    logmsg("USB UDC bind complete: name=%s; role=device; host enumeration pending", selected_udc);
    scan_devices();
    usb_log = open_acm_log();
    if (usb_log < 0) return usb_fail("open-ttyGS0");
    logmsg("USB stage=kernel-bound tty=available host=not-yet-verified; no shell or storage export");
    usb_snapshot("kernel-bound");
    /* A host attach may happen after rootfs handoff. Capture the state now but
     * never turn missing host enumeration into a PID 1 failure. */
    for (int attempt = 0; attempt < 20; attempt++) {
        char speed[64];
        char speed_path[PATH_MAX];
        if (snprintf(speed_path, sizeof(speed_path), "%s/current_speed", selected_udc_path) >= (int)sizeof(speed_path))
            break;
        if (read_text(speed_path, speed, sizeof(speed)) >= 0) {
            speed[strcspn(speed, "\r\n")] = 0;
            if (strcmp(speed, "UNKNOWN") && strcmp(speed, "unknown") && speed[0]) {
                logmsg("USB stage=host-observation speed=%s; host-enumeration=observed", speed);
                break;
            }
        }
        usleep(100000);
    }
    usb_snapshot("host-observation");
    return 0;
}

static bool removable_partition(const char *device)
{
    if (strncmp(device, "/dev/", 5) || !safe_name(device + 5) || strchr(device + 5, '/')) return false;
    char sys[PATH_MAX], path[PATH_MAX], value[64], resolved[PATH_MAX];
    snprintf(sys, sizeof(sys), "/sys/class/block/%.240s", device + 5);
    snprintf(path, sizeof(path), "/sys/class/block/%.240s/partition", device + 5);
    if (read_text(path, value, sizeof(value)) <= 0) return false;
    if (!realpath(sys, resolved)) return false;
    char *end = strrchr(resolved, '/');
    if (!end) return false;
    *end = 0;
    if (snprintf(path, sizeof(path), "%s/removable", resolved) >= (int)sizeof(path)) return false;
    if (read_text(path, value, sizeof(value)) <= 0 || strcmp(value, "1\n")) return false;
    struct stat st;
    return lstat(device, &st) == 0 && S_ISBLK(st.st_mode);
}

static bool decimal_u64(const char *text, unsigned long long *value)
{
    if (!text || *text < '0' || *text > '9') return false;
    errno = 0;
    char *end;
    unsigned long long n = strtoull(text, &end, 10);
    if (errno || (*end && strcmp(end, "\n"))) return false;
    *value = n;
    return true;
}

/* This policy is generated ONLY for an explicitly selected internal-root build.
 * A normal stage-one overlay contains no policy and cannot mount internal UFS.
 * v1 matches exact start/size sectors from a captured GPT; v2 matches a unique
 * UFS PARTNAME=userdata partition with at least min_size_sectors (e.g. 16 GiB),
 * allowing the same initramfs to boot safely on both 6+128 and 8+256 Q10 units
 * while still requiring UFS controller, PARTNAME=userdata, and rootfs marker.
 */
static bool internal_policy_v2(const char *text, unsigned long long *min_size)
{
    const char *prefix = "ktr2-internal-root-v2\nname=userdata\nmin_size_sectors=";
    if (strncmp(text, prefix, strlen(prefix))) return false;
    if (!decimal_u64(text + strlen(prefix), min_size) || *min_size < 33554432ULL) return false;
    return true;
}

static bool internal_policy(const char *text, unsigned long long *start, unsigned long long *size)
{
    const char *prefix = "ktr2-internal-root-v1\nname=userdata\nstart_sectors=";
    if (strncmp(text, prefix, strlen(prefix))) return false;
    const char *a = text + strlen(prefix), *end = strchr(a, '\n');
    char number[32];
    if (!end || (size_t)(end - a) >= sizeof(number)) return false;
    memcpy(number, a, (size_t)(end - a)); number[end - a] = 0;
    if (!decimal_u64(number, start) || !*start) return false;
    const char *suffix = "\nsize_sectors=";
    if (strncmp(end, suffix, strlen(suffix))) return false;
    if (!decimal_u64(end + strlen(suffix), size) || !*size) return false;
    return true;
}

static bool internal_partition_matches_policy(const char *device, const char *policy_path)
{
    if (strncmp(device, "/dev/sd", 7) || !safe_name(device + 5) || strchr(device + 5, '/')) return false;
    char policy[256], path[PATH_MAX], resolved[PATH_MAX], text[2048];
    unsigned long long expected_start = 0, expected_size = 0, min_size = 0, value = 0;
    if (read_text(policy_path, policy, sizeof(policy)) <= 0) return false;
    bool exact = internal_policy(policy, &expected_start, &expected_size);
    bool flexible = !exact && internal_policy_v2(policy, &min_size);
    if (!exact && !flexible) return false;
    snprintf(path, sizeof(path), "/sys/class/block/%.240s", device + 5);
    const char *ufs = "/sys/devices/platform/soc/112b0000.ufshci/";
    if (!realpath(path, resolved) || strncmp(resolved, ufs, strlen(ufs))) return false;
    snprintf(path, sizeof(path), "/sys/class/block/%.240s/uevent", device + 5);
    if (read_text(path, text, sizeof(text)) <= 0 ||
        !strstr(text, "\nPARTNAME=userdata\n") || !strstr(text, "\nDEVTYPE=partition\n")) return false;
    snprintf(path, sizeof(path), "/sys/class/block/%.240s/start", device + 5);
    if (read_text(path, text, sizeof(text)) <= 0 || !decimal_u64(text, &value) || !value) return false;
    if (exact && value != expected_start) return false;
    snprintf(path, sizeof(path), "/sys/class/block/%.240s/size", device + 5);
    if (read_text(path, text, sizeof(text)) <= 0 || !decimal_u64(text, &value)) return false;
    if (exact ? (value != expected_size) : (value < min_size)) return false;
    snprintf(path, sizeof(path), "/sys/class/block/%.240s/dev", device + 5);
    unsigned int maj, min;
    if (read_text(path, text, sizeof(text)) <= 0 || !parse_dev_number(text, &maj, &min)) return false;
    struct stat st;
    return lstat(device, &st) == 0 && S_ISBLK(st.st_mode) && st.st_rdev == makedev(maj, min);
}

static bool internal_userdata_partition(const char *device)
{
    return internal_partition_matches_policy(device, INTERNAL_POLICY);
}

static void rootfs_bootlog_reap(void)
{
    if (rootfs_bootlog_child <= 0) return;
    int status;
    pid_t result = waitpid(rootfs_bootlog_child, &status, WNOHANG);
    if (result == rootfs_bootlog_child) {
        rootfs_bootlog_child = 0;
        if (rootfs_bootlog >= 0) { close(rootfs_bootlog); rootfs_bootlog = -1; }
        rootfs_bootlog_stopped = true;
    }
}

static void rootfs_bootlog_record(const char *message)
{
    if (getpid() != 1 || rootfs_bootlog_stopped) return;
    rootfs_bootlog_reap();
    char line[2048];
    int n = snprintf(line, sizeof(line), "%s\n", message);
    if (n < 0) return;
    size_t length = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1;
    if (rootfs_bootlog < 0) {
        if (length < sizeof(rootfs_bootlog_prefix) - rootfs_bootlog_prefix_used) {
            memcpy(rootfs_bootlog_prefix + rootfs_bootlog_prefix_used, line, length);
            rootfs_bootlog_prefix_used += length;
        }
        return;
    }
    if (rootfs_bootlog_bytes + length > ROOTFS_BOOTLOG_LIMIT) {
        rootfs_bootlog_stopped = true;
        close(rootfs_bootlog); rootfs_bootlog = -1;
        return;
    }
    /* Each line fits PIPE_BUF. EAGAIN drops one record without blocking PID 1. */
    ssize_t written = write(rootfs_bootlog, line, length);
    if (written == (ssize_t)length) rootfs_bootlog_bytes += length;
    else if (errno != EAGAIN && errno != EINTR) {
        rootfs_bootlog_stopped = true;
        close(rootfs_bootlog); rootfs_bootlog = -1;
    }
}

static bool bootlog_uuid(const char *value)
{
    if (strlen(value) != 36) return false;
    for (size_t i = 0; i < 36; i++) {
        bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? value[i] != '-' : !strchr("0123456789abcdef", value[i])) return false;
    }
    return true;
}

static bool bootlog_root_marker(const char *root)
{
    char marker[128];
    int rootfd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (rootfd < 0) return false;
    int etcfd = openat(rootfd, "etc", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    close(rootfd);
    if (etcfd < 0) return false;
    int fd = openat(etcfd, "ktr2-linux-rootfs", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    close(etcfd);
    if (fd < 0) return false;
    struct stat st;
    ssize_t n = fstat(fd, &st) || !S_ISREG(st.st_mode) ? -1 : read(fd, marker, sizeof(marker));
    close(fd);
    return n == (ssize_t)strlen(ROOT_MARKER) && !memcmp(marker, ROOT_MARKER, (size_t)n);
}

static bool bootlog_write_all(int fd, const char *data, size_t length)
{
    size_t done = 0;
    while (done < length) {
        ssize_t n = write(fd, data + done, length - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        done += (size_t)n;
    }
    return fdatasync(fd) == 0;
}

static void rootfs_bootlog_worker(const char *device, int input)
{
    /* Storage I/O and journal replay live only in this child and private mount
     * namespace. A blocked mount/write cannot stop PID 1 or module supervision. */
    const char *root = "/run/ktr2/bootlog-root";
    if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) ||
        !internal_partition_matches_policy(device, ROOTFS_BOOTLOG_POLICY) ||
        mkdir_tree(root, 0700) ||
        mount(device, root, "ext4", MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC, "noload")) _exit(120);
    if (!bootlog_root_marker(root) || umount(root)) _exit(121);
    if (mount(device, root, "ext4", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) ||
        !bootlog_root_marker(root)) _exit(122);
    int rootfd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (rootfd < 0) _exit(123);
    if (mkdirat(rootfd, ".ktr2-bootlogs", 0700) && errno != EEXIST) _exit(123);
    int dirfd = openat(rootfd, ".ktr2-bootlogs", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    char boot_id[64], name[192];
    if (dirfd < 0 || read_text("/proc/sys/kernel/random/boot_id", boot_id, sizeof(boot_id)) <= 0) _exit(123);
    trim_line(boot_id);
    if (!bootlog_uuid(boot_id)) _exit(123);
    snprintf(name, sizeof(name), "%s-%s.log", KTR2_BUILD_ID, boot_id);
    int fd = openat(dirfd, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0 || fsync(rootfd) || fsync(dirfd)) _exit(123);
    char header[256];
    int n = snprintf(header, sizeof(header), "KTR2-ROOTFS-BOOTLOG-V1 build=%s boot_id=%s\n", KTR2_BUILD_ID, boot_id);
    if (n < 0 || n >= (int)sizeof(header) || !bootlog_write_all(fd, header, (size_t)n) ||
        !bootlog_write_all(fd, rootfs_bootlog_prefix, rootfs_bootlog_prefix_used)) _exit(124);
    int flags = fcntl(input, F_GETFL);
    if (flags < 0 || fcntl(input, F_SETFL, flags & ~O_NONBLOCK)) _exit(124);
    char data[4096];
    size_t total = ROOTFS_BOOTLOG_HEADER_RESERVE + rootfs_bootlog_prefix_used;
    for (;;) {
        ssize_t bytes = read(input, data, sizeof(data));
        if (bytes < 0 && errno == EINTR) continue;
        if (bytes <= 0) break;
        size_t remaining = total < ROOTFS_BOOTLOG_LIMIT ? ROOTFS_BOOTLOG_LIMIT - total : 0;
        if (!remaining) break;
        size_t accepted = (size_t)bytes < remaining ? (size_t)bytes : remaining;
        if (!bootlog_write_all(fd, data, accepted)) _exit(124);
        total += accepted;
        if (accepted != (size_t)bytes) break;
    }
    close(fd); close(input); close(dirfd); close(rootfd);
    _exit(0);
}

static void setup_rootfs_bootlog(void)
{
    if (getpid() != 1 || rootfs_bootlog_enabled || rootfs_bootlog_stopped) return;
    char policy[256];
    unsigned long long start, size;
    if (read_text(ROOTFS_BOOTLOG_POLICY, policy, sizeof(policy)) <= 0) return;
    unsigned long long min_size = 0;
    bool valid_v1 = internal_policy(policy, &start, &size) &&
        start >= 0x100000000ULL / 512 && size >= 33554432ULL;
    bool valid_v2 = !valid_v1 && internal_policy_v2(policy, &min_size);
    if (!valid_v1 && !valid_v2) return;
    DIR *dir = opendir("/sys/class/block");
    if (!dir) return;
    struct dirent *entry;
    char device[PATH_MAX] = "";
    bool ambiguous = false;
    while ((entry = readdir(dir))) {
        if (!safe_name(entry->d_name) || strchr(entry->d_name, '/') || strncmp(entry->d_name, "sd", 2)) continue;
        char candidate[PATH_MAX];
        snprintf(candidate, sizeof(candidate), "/dev/%.240s", entry->d_name);
        if (!internal_partition_matches_policy(candidate, ROOTFS_BOOTLOG_POLICY)) continue;
        if (device[0]) { ambiguous = true; break; }
        snprintf(device, sizeof(device), "%s", candidate);
    }
    closedir(dir);
    if (!device[0] || ambiguous) return;
    int pipes[2];
    if (pipe2(pipes, O_CLOEXEC | O_NONBLOCK)) return;
    signal(SIGPIPE, SIG_IGN);
    pid_t child = fork();
    if (child < 0) { close(pipes[0]); close(pipes[1]); return; }
    if (!child) { close(pipes[1]); rootfs_bootlog_worker(device, pipes[0]); _exit(125); }
    close(pipes[0]);
    rootfs_bootlog_child = child;
    rootfs_bootlog = pipes[1];
    rootfs_bootlog_enabled = true;
    rootfs_bootlog_bytes = ROOTFS_BOOTLOG_HEADER_RESERVE + rootfs_bootlog_prefix_used;
    logmsg("rootfs bootlog child=%ld; PID1 pipe nonblocking; file capped at 1 MiB; hardware persistence unverified", (long)child);
}

static bool resolve_root_device(const char *request, char *device, size_t capacity)
{
    if (strcmp(request, "internal-userdata")) {
        if (!removable_partition(request) || strlen(request) >= capacity) return false;
        snprintf(device, capacity, "%s", request);
        return true;
    }
    DIR *dir = opendir("/sys/class/block");
    if (!dir) return false;
    struct dirent *entry;
    bool found = false, ambiguous = false;
    while ((entry = readdir(dir))) {
        char candidate[PATH_MAX];
        if (strncmp(entry->d_name, "sd", 2) || !safe_name(entry->d_name)) continue;
        snprintf(candidate, sizeof(candidate), "/dev/%s", entry->d_name);
        if (!internal_userdata_partition(candidate)) continue;
        if (found || strlen(candidate) >= capacity) { ambiguous = true; break; }
        snprintf(device, capacity, "%s", candidate);
        found = true;
    }
    closedir(dir);
    return found && !ambiguous;
}

static int handoff_root(const char *device, bool internal)
{
    if (!(internal ? internal_userdata_partition(device) : removable_partition(device))) {
        logmsg("root rejected: device does not match selected storage policy"); return -1;
    }
    /* noload prevents ext4 journal replay: discovery must not write any disk. */
    if (mount_fs(device, "/newroot", "ext4", MS_RDONLY | MS_NOATIME, "noload")) return -1;
    char marker[128];
    if (read_text("/newroot/etc/ktr2-linux-rootfs", marker, sizeof(marker)) < 0 || strcmp(marker, ROOT_MARKER)) {
        logmsg("rootfs marker missing or invalid");
        umount("/newroot");
        return -1;
    }
    /* /config is included in the handoff so the ConfigFS gadget and its UDC
     * binding survive chroot. Leaving it on the old initramfs makes ttyGS0
     * appear briefly and then removes the gadget control tree from Linux. */
    const char *dirs[] = {"dev", "proc", "sys", "run", "config"};
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        char target[64];
        struct stat st;
        snprintf(target, sizeof(target), "/newroot/%s", dirs[i]);
        if (lstat(target, &st) || !S_ISDIR(st.st_mode)) {
            logmsg("rootfs lacks mountpoint: %s", target); umount("/newroot"); return -1;
        }
    }
    if (access("/newroot/sbin/init", X_OK)) { logmsg("rootfs init not executable"); umount("/newroot"); return -1; }
    logmsg("handoff: %s read-only -> /sbin/init; rootfs must start its own device manager", device);
    /* Rootfs may own ttyGS0 for an explicitly provisioned, authenticated login.
     * CLOEXEC closes remaining diagnostics; never keep a second USB log writer.
     * ConfigFS is moved with /dev,/sys so the bound gadget remains controllable
     * after chroot instead of becoming an orphaned kernel gadget. */
    if (usb_log >= 0) { close(usb_log); usb_log = -1; }
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        char source[32], target[64];
        snprintf(source, sizeof(source), "/%s", dirs[i]);
        snprintf(target, sizeof(target), "/newroot/%s", dirs[i]);
        /* MS_MOVE of ConfigFS is not reliable across the Android initramfs to
         * rootfs switch: the mount can survive while its control view becomes
         * empty. Keep the original mount and bind the same superblock into the
         * new root so /config/usb_gadget remains the live control tree. */
        unsigned long flags = !strcmp(dirs[i], "config") ? (MS_BIND | MS_REC) : MS_MOVE;
        if (mount(source, target, NULL, flags, NULL)) {
            logmsg("mount handoff failed: dir=%s flags=%lu errno=%d", dirs[i], flags, errno);
            return -1;
        }
        if (!strcmp(dirs[i], "config"))
            logmsg("configfs handoff: bind-preserved source=%s target=%s", source, target);
    }
    if (chdir("/newroot") || mount(".", "/", NULL, MS_MOVE, NULL) || chroot(".") || chdir("/")) {
        logmsg("root handoff failed: %s", strerror(errno)); return -1;
    }
    if (!configfs_ready("/config")) {
        logmsg("configfs view missing after root switch; attempting recovery mount");
        if (mount_fs("configfs", "/config", "configfs", 0, NULL) || !configfs_ready("/config")) {
            logmsg("configfs recovery failed: errno=%d", errno);
            return -1;
        }
    }
    logmsg("configfs handoff verified: usb_gadget=%s", access("/config/usb_gadget", F_OK) == 0 ? "present" : "absent");
    /* Deliberately retain the old ramfs in this development version; no recursive deletion. */
    char *const argv[] = {"/sbin/init", NULL};
    char *const envp[] = {"PATH=/usr/sbin:/usr/bin:/sbin:/bin", "HOME=/root", "TERM=linux", NULL};
    execve(argv[0], argv, envp);
    logmsg("exec init failed: %s", strerror(errno));
    return -1;
}

static int self_test(void)
{
    const char *good[] = {"null", "input/event2", "block/sdc35", "lib/modules/clk-mt6878.ko"};
    const char *bad[] = {"", "/dev/null", "../x", "a/../b", "a//b", "a/", "a/./b", "a;rm", "a b"};
    for (size_t i = 0; i < sizeof(good)/sizeof(good[0]); i++) if (!safe_name(good[i])) return 1;
    for (size_t i = 0; i < sizeof(bad)/sizeof(bad[0]); i++) if (safe_name(bad[i])) return 1;
    if (!module_path("lib/modules/test.ko") || module_path("etc/test.ko") || module_path("lib/modules/../test.ko")) return 1;
    char result[64];
    if (option("root=/dev/ram ktr2.root=/dev/mmcblk1p1", "ktr2.root", result, sizeof(result)) != 1 ||
        strcmp(result, "/dev/mmcblk1p1")) return 1;
    if (option("xktr2.root=x", "ktr2.root", result, sizeof(result)) != 0) return 1;
    if (option("ktr2.root=x ktr2.root=y", "ktr2.root", result, sizeof(result)) != -1) return 1;
    puts("KTR2_INIT_SELFTEST_OK (no mounts, modules, gadget, or disk writes)");
    return 0;
}

static int check_runtime(void)
{
    struct utsname u;
    if (uname(&u)) return 1;
    printf("KTR2_RUNTIME_CHECK uid=%ld pid=%ld arch=%s kernel=%s\n", (long)getuid(), (long)getpid(), u.machine, u.release);
    const char *paths[] = {"/proc/cmdline", "/sys/dev/block", "/sys/dev/char", "/sys/class/udc/11201000.usb0", "/dev/dri/card0", "/dev/mali0"};
    for (size_t i = 0; i < sizeof(paths)/sizeof(paths[0]); i++)
        printf("%s: %s\n", paths[i], access(paths[i], F_OK) == 0 ? "present" : "absent");
    puts("READ_ONLY_CHECK_COMPLETE; this is not proof of independent Linux boot");
    return 0;
}

static bool frequent_snapshot(unsigned int tick)
{
    /* The last capture ended before the old 30-second second snapshot. */
    return tick < 6 || tick % 6 == 0;
}

static void idle(const char *reason)
{
    if (rootfs_bootlog_enabled)
        logmsg("diagnostic hold: %s; no automatic reboot; opt-in Linux rootfs file logging enabled", reason);
    else
        logmsg("diagnostic hold: %s; no automatic reboot and no disk write", reason);
    unsigned int ticks = 0;
    for (;;) {
        rootfs_bootlog_reap();
        scan_devices();
        if (usb_log < 0) usb_log = open("/dev/ttyGS0", O_WRONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
        logmsg("alive; build=%s stage=%s tick=%u mono_ms=%lld", KTR2_BUILD_ID, reason, ticks, monotonic_ms());
        if (usb_failure_stage[0])
            logmsg("USB retained failure: stage=%s errno=%d build=%s mono_ms=%lld",
                   usb_failure_stage, usb_failure_errno, KTR2_BUILD_ID, monotonic_ms());
        if (frequent_snapshot(ticks)) {
            usb_snapshot("hold");
            passive_snapshot("hold");
        }
        if (ticks % 6 == 0) board_snapshot("hold");
        ticks++;
        sleep(5);
    }
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--self-test")) return self_test();
    if (argc == 2 && !strcmp(argv[1], "--check-runtime")) return check_runtime();
    if (argc != 1 || getpid() != 1) {
        fputs("Boot actions require PID 1. Use --self-test or --check-runtime for read-only checks.\n", stderr);
        return 2;
    }
    umask(022);
    /* Start kmsg on initramfs BEFORE proc/sys/dev/run mounts. An open fd remains
     * valid when tmpfs later covers /dev. Never guess a dynamic pmsg major.
     */
    klog = open_log_node("kmsg", 1, 11);
    logmsg("independent Linux init reached; build=%s pid=%ld; stage=entry; stock kernel retained; mono_ms=%lld",
           KTR2_BUILD_ID, (long)getpid(), monotonic_ms());
    /* Early errors never exit PID 1 (which would panic). */
    if (mount_fs("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL)) idle("proc-mount-failure");
    char boot_id[64];
    if (read_text("/proc/sys/kernel/random/boot_id", boot_id, sizeof(boot_id)) > 0) {
        boot_id[strcspn(boot_id, "\r\n")] = 0;
        logmsg("boot identity: build=%s boot_id=%s mono_ms=%lld", KTR2_BUILD_ID, boot_id, monotonic_ms());
    }
    if (mount_fs("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL)) idle("sysfs-mount-failure");
    setup_pmsg();
    if (mount_fs("tmpfs", "/dev", "tmpfs", MS_NOSUID, "mode=0755,size=64m")) idle("dev-mount-failure");
    setup_pmsg();
    if (mount_fs("tmpfs", "/dev/shm", "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777,size=512m")) idle("shm-mount-failure");
    if (mount_fs("tmpfs", "/run", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755,size=512m")) idle("run-mount-failure");
    if (mkdir_tree("/run/ktr2", 0700) == 0)
        filelog = open("/run/ktr2/boot.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (node("console", S_IFCHR, 5, 1) || node("null", S_IFCHR, 1, 3) ||
        node("zero", S_IFCHR, 1, 5) || node("full", S_IFCHR, 1, 7) ||
        node("random", S_IFCHR, 1, 8) || node("urandom", S_IFCHR, 1, 9) ||
        node("tty", S_IFCHR, 5, 0) || node("kmsg", S_IFCHR, 1, 11))
        idle("basic-device-node-failure");
    chmod("/dev/null", 0666); chmod("/dev/zero", 0666); chmod("/dev/random", 0666); chmod("/dev/urandom", 0666);
    if (mount_fs("devpts", "/dev/pts", "devpts", MS_NOSUID | MS_NOEXEC, "newinstance,ptmxmode=0666,mode=0620")) idle("devpts-failure");
    if (symlink("pts/ptmx", "/dev/ptmx") || symlink("/proc/self/fd", "/dev/fd")) idle("dev-links-failed");
    logmsg("early mounts and device nodes complete; build=%s", KTR2_BUILD_ID);
    char cmdline[8192], root[256] = "", usb[8] = "", modules[16] = "";
    int cmdline_bytes = read_text("/proc/cmdline", cmdline, sizeof(cmdline));
    if (cmdline_bytes < 0) idle("missing-cmdline");
    if (cmdline_bytes >= (int)sizeof(cmdline) - 1) idle("truncated-cmdline");
    /* Preserve exactly what PID 1 received, not just the intended image
     * header. Chunk the bounded text to avoid logmsg's per-line truncation. */
    logmsg("runtime cmdline bytes=%d build=%s", cmdline_bytes, KTR2_BUILD_ID);
    for (int offset = 0; offset < cmdline_bytes; offset += 1024)
        logmsg("runtime cmdline offset=%d text=%.*s", offset, 1024, cmdline + offset);
    int mode = boot_options(cmdline, root, sizeof(root), usb, sizeof(usb), modules, sizeof(modules));
    logmsg("parsed options: mode=%s modules=%s usbdiag=%s root=%s",
           mode < 0 ? "rejected" : mode == 1 ? "stage1" : "explicit",
           modules[0] ? modules : "<absent>", usb[0] ? usb : "<absent>", root[0] ? root : "<absent>");
    if (mode < 0) {
        logmsg("boot options rejected: require unique nonempty options and explicit ktr2.modules=bringup; no automatic fallback");
        idle("invalid-or-incomplete-options");
    }
    char usb_first_value[128];
    int usb_first_bytes = read_text(USB_FIRST_POLICY, usb_first_value, sizeof(usb_first_value));
    bool usb_first = usb_first_bytes >= 0 && !strcmp(usb_first_value, USB_FIRST_VALUE);
    if ((usb_first_bytes >= 0 && !usb_first) || (usb_first_bytes < 0 && errno != ENOENT))
        idle("usb-first-policy-invalid");
    if (!usb_first && prepare_conninfra_firmware()) idle("conninfra-firmware-not-ready");
    passive_snapshot("before-modules");
    bool stage1 = mode == 1;
    if (stage1) {
        /*
         * Stage 1 deliberately changes only init_boot: keep the stock boot
         * command line and stop after an observable USB diagnostic hold.
         * This proves the replacement PID 1 and vendor module path before any
         * rootfs handoff or mainline kernel/DTB change is attempted.
         */
        logmsg("stage1: init_boot-only diagnostic mode");
        /* A transport probe must not trap PID 1 before ACM diagnostics. Stop
         * on the first failure so dependent drivers are never loaded after a
         * timed-out supplier; then report the state of the completed prefix. */
        bool stage1_modules = load_module_plan(MODULE_PLAN, true, true, false) == 0;
        scan_devices();
        board_snapshot("modules-returned");
        passive_snapshot("modules-returned");
        capability_snapshot("modules-returned");
        bool stage1_usb = usb_diagnostics() == 0;
        /* Type-C negotiation is asynchronous. Retry only readiness failures
         * before a UDC bind, never a failed handoff or descriptor mutation. */
        for (int attempt = 0; !stage1_usb && attempt < 20; attempt++) {
            if (strcmp(usb_failure_stage, "role-not-device") &&
                strcmp(usb_failure_stage, "role-unavailable") &&
                strcmp(usb_failure_stage, "find-udc")) break;
            sleep(1);
            if (usb_device_role() != 1) continue;
            logmsg("stage1: USB device role became ready; retry=%d", attempt + 1);
            stage1_usb = usb_diagnostics() == 0;
        }
        if (stage1_usb) {
            usb_failure_stage[0] = 0;
            usb_failure_errno = 0;
        } else logmsg("stage1: USB diagnostics not available");
        idle(!stage1_modules ? "stage1-module-failure" :
             !stage1_usb ? "stage1-usb-failure" : "stage1-await-host");
    }
    /* Keep essential transport/storage failures separate from experimental
     * coprocessor failures: the latter must not suppress the Ubuntu console. */
    bool modules_ok = false, optional_ok = true, loader_allowed = false;
    bool optional_phase_started = false;
    write_state_text("/run/ktr2/scp-wifi.state", "scp=not-started\n");
    if (usb_first) {
        logmsg("USB-first cold boot: essential transport before optional display/Wi-Fi");
        modules_ok = load_module_plan(TRANSPORT_PLAN, false, false, false) == 0;
        scan_devices();
        if (!strcmp(usb, "1") && usb_diagnostics()) logmsg("early USB diagnostics not available");
        if (!modules_ok) idle("transport-modules-not-ready");
        if (display_probe_hold(DISPLAY_HOLD_POLICY, DISPLAY_MASTER)) {
            logmsg("display hold failed: errno=%d; skipping optional modules and loader", errno);
            optional_ok = false;
        }
        if (optional_ok && prepare_conninfra_firmware()) {
            logmsg("conninfra firmware preparation failed: errno=%d; skipping optional modules and loader", errno);
            optional_ok = false;
        }
        if (optional_ok) {
            loader_allowed = true;
            optional_phase_started = true;
            /* A vendor probe can remain in uninterruptible sleep after its
             * init function times out. Its failure is isolated: the display,
             * USB and conninfra paths must still reach their own phases. */
            optional_ok = load_module_plan(OPTIONAL_PLAN, false, true, true) == 0;
            if (!optional_ok)
                logmsg("optional module phase incomplete; continuing conninfra/Wi-Fi independently");
        }
        if (!optional_ok && loader_allowed)
            logmsg("optional module phase recorded failures; SCP is non-critical to Linux handoff");
    } else {
        if (!strcmp(modules, "bringup")) modules_ok = load_module_plan(MODULE_PLAN, true, false, false) == 0;
        else logmsg("modules not loaded: ktr2.modules=bringup is required for board testing");
    }
    scan_devices();
    passive_snapshot("modules-returned");
    capability_snapshot("modules-returned");
    if (!usb_first && !strcmp(usb, "1") && usb_diagnostics()) logmsg("USB diagnostics not available");
    if (!modules_ok) idle("modules-not-ready");
    if (!optional_ok && optional_phase_started)
        write_state_text("/run/ktr2/scp-wifi.state", "scp=optional-probe-failed wifi=still-attempted\n");
    int conninfra_rc = -1;
    /* The conninfra loader is deliberately independent of the SCP module's
     * init return. On this board scp.ko can wait for firmware forever while
     * conninfra and the WLAN driver remain usable through their own path. */
    if (loader_allowed) {
        conninfra_rc = conninfra_coldboot();
        if (conninfra_rc) {
            /* conninfra_loader and the WMT/WLAN module init are separate
             * failure domains. A loader timeout/failure must not suppress the
             * post-loader: the latter can still create the transport needed
             * by the rootfs recovery path. */
            logmsg("conninfra initialization failed rc=%d; Wi-Fi post-loader remains enabled", conninfra_rc);
            write_state_text("/run/ktr2/scp-wifi.state", "scp=loader-failed wifi=post-loader-pending\n");
        } else {
            write_state_text("/run/ktr2/scp-wifi.state", "scp=ready wifi=post-loader-pending\n");
        }
    }
    if (loader_allowed && access(WIFI_POSTLOADER_PLAN, F_OK) == 0) {
        logmsg("Wi-Fi post-loader phase: attempting WMT/WLAN after conninfra result rc=%d", conninfra_rc);
        bool post_wifi_ok = load_module_plan(WIFI_POSTLOADER_PLAN, false, true, true) == 0;
        scan_devices();
        passive_snapshot("wifi-postloader-returned");
        capability_snapshot("wifi-postloader-returned");
        const char *scp_state = conninfra_rc ? "loader-failed" : "ready";
        char state[160];
        if (!post_wifi_ok) {
            logmsg("Wi-Fi post-loader phase incomplete; keeping rootfs Wi-Fi recovery enabled");
            snprintf(state, sizeof(state), "scp=%s wifi=modules-partial interface=unverified\n", scp_state);
        } else {
            snprintf(state, sizeof(state), "scp=%s wifi=modules-loaded interface=unverified\n", scp_state);
        }
        write_state_text("/run/ktr2/scp-wifi.state", state);
    } else if (loader_allowed) {
        logmsg("Wi-Fi post-loader plan missing; rootfs will retry independently");
        write_state_text("/run/ktr2/scp-wifi.state",
                   conninfra_rc ? "scp=loader-failed wifi=still-attempted\n"
                                 : "scp=ready wifi=still-attempted\n");
    }
    if (!root[0]) idle("rootfs-not-selected");
    char root_device[PATH_MAX] = "";
    bool root_found = false;
    for (int i = 0; i < 30; i++) {
        scan_devices();
        if (resolve_root_device(root, root_device, sizeof(root_device))) { root_found = true; break; }
        sleep(1);
    }
    if (!root_found) idle("root-device-policy-not-satisfied");
    handoff_root(root_device, !strcmp(root, "internal-userdata"));
    idle("rootfs-handoff-failed");
    return 0;
}
