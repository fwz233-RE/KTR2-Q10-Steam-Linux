/* SPDX-License-Identifier: GPL-2.0-or-later
 * KT-R2 mainline Linux handoff init. No Android modules, flashing, formatting,
 * reboot, network shell, or automatic disk writes.
 *
 * This variant is for the built-in-driver MT6878 kernel artifact. It must not
 * be combined with the Android vendor-module bootstrap, whose module ABI is
 * tied to the stock 6.1 kernel.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define ROOT_MARKER "ktr2-linux-rootfs-v1\n"
static int klog = -1;

static void logmsg(const char *fmt, ...)
{
    char message[2048];
    va_list args;
    va_start(args, fmt);
    int length = vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);
    if (length < 0) return;
    dprintf(STDERR_FILENO, "ktr2-mainline-init: %s\n", message);
    if (klog >= 0) dprintf(klog, "<6>ktr2-mainline-init: %s\n", message);
}

static bool safe_component(const char *value)
{
    if (!value || !*value || strlen(value) > 240) return false;
    for (const char *p = value; *p; p++)
        if (!(isalnum((unsigned char)*p) || strchr("_.:-", *p))) return false;
    return true;
}

static bool safe_device(const char *value)
{
    return value && !strncmp(value, "/dev/", 5) && safe_component(value + 5);
}

static int read_text(const char *path, char *buffer, size_t capacity)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t length = read(fd, buffer, capacity - 1);
    close(fd);
    if (length < 0) return -1;
    buffer[length] = 0;
    return (int)length;
}

static int mkdir_tree(const char *path, mode_t mode)
{
    char copy[PATH_MAX];
    if (!path || snprintf(copy, sizeof(copy), "%s", path) >= (int)sizeof(copy)) return -1;
    for (char *p = copy + 1;; p++) {
        if (*p == '/' || !*p) {
            char saved = *p;
            *p = 0;
            if (*copy && mkdir(copy, mode) < 0 && errno != EEXIST) return -1;
            struct stat st;
            if (*copy && (lstat(copy, &st) < 0 || !S_ISDIR(st.st_mode))) return -1;
            *p = saved;
            if (!saved) break;
        }
    }
    return 0;
}

static int mount_or_existing(const char *source, const char *target,
                             const char *type, unsigned long flags,
                             const char *options)
{
    if (mkdir_tree(target, 0755) < 0) return -1;
    if (mount(source, target, type, flags, options) == 0 || errno == EBUSY) return 0;
    logmsg("mount %s (%s) failed: %s", target, type, strerror(errno));
    return -1;
}

static int option(const char *cmdline, const char *key, char *value, size_t capacity)
{
    size_t key_length = strlen(key);
    int found = 0;
    for (const char *cursor = cmdline; *cursor;) {
        cursor += strspn(cursor, " \t\n");
        if (!*cursor) break;
        size_t length = strcspn(cursor, " \t\n");
        if (length > key_length && !strncmp(cursor, key, key_length) && cursor[key_length] == '=') {
            if (found || length - key_length - 1 >= capacity) return -1;
            memcpy(value, cursor + key_length + 1, length - key_length - 1);
            value[length - key_length - 1] = 0;
            found = 1;
        }
        cursor += length;
    }
    return found;
}

static bool removable_partition(const char *device)
{
    if (!safe_device(device)) return false;
    const char *name = device + 5;
    char path[PATH_MAX], value[64], resolved[PATH_MAX];
    snprintf(path, sizeof(path), "/sys/class/block/%s/partition", name);
    if (read_text(path, value, sizeof(value)) <= 0 || strcmp(value, "1\n")) return false;
    snprintf(path, sizeof(path), "/sys/class/block/%s", name);
    if (!realpath(path, resolved)) return false;
    char *parent = strrchr(resolved, '/');
    if (!parent) return false;
    *parent = 0;
    if (snprintf(path, sizeof(path), "%s/removable", resolved) >= (int)sizeof(path)) return false;
    if (read_text(path, value, sizeof(value)) <= 0 || strcmp(value, "1\n")) return false;
    struct stat st;
    return lstat(device, &st) == 0 && S_ISBLK(st.st_mode);
}

static void idle(const char *reason)
{
    logmsg("diagnostic hold: %s; no disk write or automatic reboot", reason);
    for (;;) sleep(5);
}

static int handoff(const char *device)
{
    if (!removable_partition(device)) {
        logmsg("root rejected: mainline development mode requires a removable partition");
        return -1;
    }
    if (mount_or_existing(device, "/newroot", "ext4", MS_RDONLY | MS_NOATIME, "noload")) return -1;
    char marker[128];
    if (read_text("/newroot/etc/ktr2-linux-rootfs", marker, sizeof(marker)) < 0 || strcmp(marker, ROOT_MARKER)) {
        logmsg("rootfs marker missing or invalid");
        umount("/newroot");
        return -1;
    }
    const char *mounts[] = {"dev", "proc", "sys", "run"};
    for (size_t i = 0; i < sizeof(mounts) / sizeof(mounts[0]); i++) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "/newroot/%s", mounts[i]);
        struct stat st;
        if (lstat(path, &st) < 0 || !S_ISDIR(st.st_mode)) {
            logmsg("rootfs lacks mountpoint: %s", path);
            umount("/newroot");
            return -1;
        }
    }
    if (access("/newroot/sbin/init", X_OK)) {
        logmsg("rootfs init is not executable");
        umount("/newroot");
        return -1;
    }
    for (size_t i = 0; i < sizeof(mounts) / sizeof(mounts[0]); i++) {
        char source[PATH_MAX], target[PATH_MAX];
        snprintf(source, sizeof(source), "/%s", mounts[i]);
        snprintf(target, sizeof(target), "/newroot/%s", mounts[i]);
        if (mount(source, target, NULL, MS_MOVE, NULL)) {
            logmsg("mount move failed for %s: %s", mounts[i], strerror(errno));
            return -1;
        }
    }
    if (chdir("/newroot") || mount(".", "/", NULL, MS_MOVE, NULL) || chroot(".") || chdir("/")) {
        logmsg("root handoff failed: %s", strerror(errno));
        return -1;
    }
    logmsg("handoff complete: %s read-only -> /sbin/init", device);
    char *const argv[] = {"/sbin/init", NULL};
    char *const envp[] = {"PATH=/usr/sbin:/usr/bin:/sbin:/bin", "HOME=/root", "TERM=linux", NULL};
    execve(argv[0], argv, envp);
    logmsg("exec /sbin/init failed: %s", strerror(errno));
    return -1;
}

static int self_test(void)
{
    const char *good[] = {"/dev/mmcblk1p1", "/dev/sda1", "/dev/nvme0n1p1"};
    const char *bad[] = {"", "/dev/", "/dev/../x", "/dev/a/b", "/tmp/x", "/dev/a b"};
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) if (!safe_device(good[i])) return 1;
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) if (safe_device(bad[i])) return 1;
    char value[64];
    if (option("root=/dev/mmcblk1p1 rootwait", "root", value, sizeof(value)) != 1 || strcmp(value, "/dev/mmcblk1p1")) return 1;
    if (option("xroot=/dev/sda1", "root", value, sizeof(value)) != 0) return 1;
    if (option("root=x root=y", "root", value, sizeof(value)) != -1) return 1;
    puts("KTR2_MAINLINE_INIT_SELFTEST_OK (no mounts, modules, or disk writes)");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--self-test")) return self_test();
    if (argc != 1 || getpid() != 1) {
        fputs("Boot actions require PID 1. Use --self-test for a read-only check.\n", stderr);
        return 2;
    }
    umask(022);
    if (mount_or_existing("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) ||
        mount_or_existing("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) ||
        mount_or_existing("devtmpfs", "/dev", "devtmpfs", MS_NOSUID, "mode=0755") ||
        mount_or_existing("tmpfs", "/run", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755")) idle("early-mount-failure");
    klog = open("/dev/kmsg", O_WRONLY | O_CLOEXEC | O_NONBLOCK);
    logmsg("mainline Linux init reached; built-in-driver mode; no Android vendor modules");
    char cmdline[8192], root[256] = "";
    if (read_text("/proc/cmdline", cmdline, sizeof(cmdline)) < 0 || option(cmdline, "root", root, sizeof(root)) < 0 || !safe_device(root))
        idle("missing-or-invalid-root");
    for (int seconds = 0; seconds < 60 && access(root, F_OK); seconds++) sleep(1);
    if (access(root, F_OK)) idle("root-device-timeout");
    if (handoff(root)) idle("rootfs-handoff-failed");
    idle("exec-init-failed");
    return 0;
}
