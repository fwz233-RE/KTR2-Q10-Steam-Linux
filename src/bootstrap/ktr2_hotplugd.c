#define _GNU_SOURCE
/*
 * ktr2-hotplugd — Minimal NETLINK_KOBJECT_UEVENT hotplug daemon for Q10.
 *
 * Q10's stock Android GKI kernel (6.1.25) has no devtmpfs and the rootfs does
 * not run systemd-udevd. Static coldplug (mdev -s + ktr2-input-seat) only
 * creates /dev nodes that exist at boot, so dynamically created /dev/uinput
 * devices (such as Steam Input's "Microsoft X-Box 360 pad 0/1" virtual
 * gamepads), Bluetooth controllers, and USB-C controllers/hidraw devices never
 * get /dev/input/eventN, /dev/hidrawN, or /run/udev/data/c<maj>:<min> tags.
 *
 * This daemon listens passively on NETLINK_KOBJECT_UEVENT (0% idle CPU, <1ms
 * latency) and performs an initial coldplug pass on startup:
 *   - Creates/updates /dev/input/eventN and /dev/hidrawN with proper mode/owner
 *     (0660 root:1000 for gamepads, virtual pads, keyboards, mice, hidraw;
 *      0600 root:root for internal touch/power/volume/jack nodes).
 *   - Atomically writes /run/udev/data/c<maj>:<min> and /run/udev/tags/seat/
 *     BEFORE exposing the /dev node so libudev / SDL / Proton winebus.so
 *     always see complete ID_INPUT_JOYSTICK / ID_VENDOR_ID / ID_MODEL_ID tags.
 *   - Removes stale /dev and /run/udev entries on kernel remove events.
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static volatile sig_atomic_t g_running = 1;
static void on_sig(int s) { (void)s; g_running = 0; }

static bool read_sysfs_line(const char *path, char *buf, size_t cap) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
        buf[--n] = '\0';
    return true;
}

/* Test bit `bit` in a Linux sysfs capabilities hex bitmap (space-separated
 * 64-bit/32-bit words, highest word first).
 */
static bool sysfs_bitmask_test(const char *hex_words, unsigned int bit) {
    if (!hex_words || !*hex_words) return false;
    unsigned long words[32];
    int nwords = 0;
    const char *p = hex_words;
    while (*p && nwords < 32) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        char *end = NULL;
        unsigned long v = strtoul(p, &end, 16);
        if (end == p) break;
        words[nwords++] = v;
        p = end;
    }
    if (nwords == 0) return false;
    const unsigned int bits_per_word = (unsigned int)(sizeof(unsigned long) * 8);
    unsigned int widx_from_lsb = bit / bits_per_word;
    if ((int)widx_from_lsb >= nwords) return false;
    unsigned long w = words[nwords - 1 - (int)widx_from_lsb];
    return (w & (1UL << (bit % bits_per_word))) != 0;
}

static bool is_internal_root_only_input(const char *name) {
    return strcmp(name, "synaptics_dsx") == 0 ||
           strcmp(name, "gpio-keys") == 0 ||
           strcmp(name, "mtk-pmic-keys") == 0 ||
           strcmp(name, "mt6878-mt6369 Headset Jack") == 0;
}

static bool name_contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

static void ensure_dirs(void) {
    mkdir("/dev/input", 0755);
    mkdir("/run/udev", 0755);
    mkdir("/run/udev/data", 0755);
    mkdir("/run/udev/tags", 0755);
    mkdir("/run/udev/tags/seat", 0755);
}

static void write_udev_db(unsigned int maj, unsigned int mino,
                          bool is_input, bool is_joy, bool is_key, bool is_kbd,
                          bool is_mouse, const char *vid, const char *pid,
                          const char *bus_str) {
    ensure_dirs();
    char tmp[128], db[128], tag[128];
    snprintf(db, sizeof(db), "/run/udev/data/c%u:%u", maj, mino);
    snprintf(tmp, sizeof(tmp), "/run/udev/data/.c%u:%u.tmp", maj, mino);
    snprintf(tag, sizeof(tag), "/run/udev/tags/seat/c%u:%u", maj, mino);

    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) {
        char out[512];
        int len = 0;
        len += snprintf(out + len, sizeof(out) - (size_t)len, "I:1\n");
        if (is_input)
            len += snprintf(out + len, sizeof(out) - (size_t)len, "E:ID_INPUT=1\n");
        if (is_joy)
            len += snprintf(out + len, sizeof(out) - (size_t)len, "E:ID_INPUT_JOYSTICK=1\n");
        if (is_key)
            len += snprintf(out + len, sizeof(out) - (size_t)len, "E:ID_INPUT_KEY=1\n");
        if (is_kbd)
            len += snprintf(out + len, sizeof(out) - (size_t)len, "E:ID_INPUT_KEYBOARD=1\n");
        if (is_mouse)
            len += snprintf(out + len, sizeof(out) - (size_t)len, "E:ID_INPUT_MOUSE=1\n");
        if (vid && *vid)
            len += snprintf(out + len, sizeof(out) - (size_t)len, "E:ID_VENDOR_ID=%s\n", vid);
        if (pid && *pid)
            len += snprintf(out + len, sizeof(out) - (size_t)len, "E:ID_MODEL_ID=%s\n", pid);
        if (bus_str && *bus_str)
            len += snprintf(out + len, sizeof(out) - (size_t)len, "E:ID_BUS=%s\n", bus_str);
        len += snprintf(out + len, sizeof(out) - (size_t)len,
                        "E:ID_SEAT=seat0\nG:seat\nQ:seat\nV:1\n");
        if (len > 0) {
            ssize_t u = write(fd, out, (size_t)len);
            (void)u;
        }
        close(fd);
        chmod(tmp, 0644);
        rename(tmp, db);
    }

    int tfd = open(tag, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (tfd >= 0) {
        close(tfd);
        chmod(tag, 0644);
    }
}

static void remove_udev_db(unsigned int maj, unsigned int mino) {
    char db[128], tag[128];
    snprintf(db, sizeof(db), "/run/udev/data/c%u:%u", maj, mino);
    snprintf(tag, sizeof(tag), "/run/udev/tags/seat/c%u:%u", maj, mino);
    unlink(db);
    unlink(tag);
}

static void ensure_char_node(const char *path, unsigned int maj, unsigned int mino,
                             bool grant_uid1000) {
    dev_t want = makedev(maj, mino);
    struct stat st;
    bool need_mknod = true;
    if (lstat(path, &st) == 0) {
        if (S_ISCHR(st.st_mode) && st.st_rdev == want) {
            need_mknod = false;
        } else {
            unlink(path);
        }
    }
    mode_t mode = grant_uid1000 ? 0660 : 0600;
    gid_t gid = grant_uid1000 ? 1000 : 0;
    if (need_mknod) {
        if (mknod(path, S_IFCHR | mode, want) != 0 && errno != EEXIST) {
            fprintf(stderr, "ktr2-hotplugd: mknod %s (%u:%u) failed: %s\n",
                    path, maj, mino, strerror(errno));
            return;
        }
    }
    if (chown(path, 0, gid) != 0) {}
    chmod(path, mode);
}

static void handle_input_event_add(const char *evname, unsigned int maj, unsigned int mino) {
    char sysdir[128], path[160];
    snprintf(sysdir, sizeof(sysdir), "/sys/class/input/%s", evname);

    char name[128] = {0};
    snprintf(path, sizeof(path), "%s/device/name", sysdir);
    read_sysfs_line(path, name, sizeof(name));

    char devpath[96];
    snprintf(devpath, sizeof(devpath), "/dev/input/%s", evname);

    /* Never touch synaptics_dsx udev tags (excluded from Weston seat0 intentionally) */
    if (strcmp(name, "synaptics_dsx") == 0) {
        ensure_char_node(devpath, maj, mino, false);
        return;
    }

    if (is_internal_root_only_input(name)) {
        bool is_key = (strcmp(name, "gpio-keys") == 0 || strcmp(name, "mtk-pmic-keys") == 0);
        if (is_key)
            write_udev_db(maj, mino, true, false, true, false, false, NULL, NULL, NULL);
        ensure_char_node(devpath, maj, mino, false);
        return;
    }

    char vid[16] = {0}, pid[16] = {0}, bustype[16] = {0};
    snprintf(path, sizeof(path), "%s/device/id/vendor", sysdir);
    read_sysfs_line(path, vid, sizeof(vid));
    snprintf(path, sizeof(path), "%s/device/id/product", sysdir);
    read_sysfs_line(path, pid, sizeof(pid));
    snprintf(path, sizeof(path), "%s/device/id/bustype", sysdir);
    read_sysfs_line(path, bustype, sizeof(bustype));

    const char *bus_str = NULL;
    if (strcmp(bustype, "0003") == 0) bus_str = "usb";
    else if (strcmp(bustype, "0005") == 0) bus_str = "bluetooth";

    char cap_key[512] = {0}, cap_rel[128] = {0};
    snprintf(path, sizeof(path), "%s/device/capabilities/key", sysdir);
    read_sysfs_line(path, cap_key, sizeof(cap_key));
    snprintf(path, sizeof(path), "%s/device/capabilities/rel", sysdir);
    read_sysfs_line(path, cap_rel, sizeof(cap_rel));

    /* BTN_JOYSTICK=0x120 (288), BTN_GAMEPAD/BTN_SOUTH=0x130 (304), BTN_LEFT=0x110 (272) */
    bool is_joy = sysfs_bitmask_test(cap_key, 0x130) ||
                  sysfs_bitmask_test(cap_key, 0x120) ||
                  name_contains_ci(name, "controller") ||
                  name_contains_ci(name, "gamepad") ||
                  name_contains_ci(name, "x-box") ||
                  name_contains_ci(name, "xbox") ||
                  name_contains_ci(name, "hotkey pad") ||
                  name_contains_ci(name, "joystick");
    bool is_mouse = !is_joy &&
                    sysfs_bitmask_test(cap_key, 0x110) &&
                    sysfs_bitmask_test(cap_rel, 0) &&
                    sysfs_bitmask_test(cap_rel, 1);
    /* KEY_Q=16, KEY_A=30, KEY_Z=44, KEY_ENTER=28 */
    bool is_kbd = !is_joy &&
                  sysfs_bitmask_test(cap_key, 16) &&
                  sysfs_bitmask_test(cap_key, 30) &&
                  sysfs_bitmask_test(cap_key, 28);
    bool is_key = is_kbd;

    /* Write udev metadata BEFORE mknod so inotify watchers (SDL / winebus) see it immediately. */
    write_udev_db(maj, mino, true, is_joy, is_key, is_kbd, is_mouse,
                  vid[0] ? vid : NULL, pid[0] ? pid : NULL, bus_str);
    ensure_char_node(devpath, maj, mino, true);
    fprintf(stderr, "ktr2-hotplugd: added %s (%u:%u) name=[%s] joy=%d kbd=%d mouse=%d vid=%s pid=%s\n",
            devpath, maj, mino, name, is_joy, is_kbd, is_mouse, vid, pid);
}

static void handle_hidraw_add(const char *hname, unsigned int maj, unsigned int mino) {
    char devpath[96];
    snprintf(devpath, sizeof(devpath), "/dev/%s", hname);
    write_udev_db(maj, mino, false, false, false, false, false, NULL, NULL, NULL);
    ensure_char_node(devpath, maj, mino, true);
    fprintf(stderr, "ktr2-hotplugd: added %s (%u:%u)\n", devpath, maj, mino);
}

static void handle_remove(const char *subsys, const char *name, unsigned int maj, unsigned int mino) {
    char syspath[128], devpath[96];
    if (strcmp(subsys, "input") == 0) {
        snprintf(syspath, sizeof(syspath), "/sys/class/input/%s", name);
        snprintf(devpath, sizeof(devpath), "/dev/input/%s", name);
    } else if (strcmp(subsys, "hidraw") == 0) {
        snprintf(syspath, sizeof(syspath), "/sys/class/hidraw/%s", name);
        snprintf(devpath, sizeof(devpath), "/dev/%s", name);
    } else {
        return;
    }
    if (access(syspath, F_OK) == 0)
        return; /* Re-added before remove was processed */
    unlink(devpath);
    if (maj > 0)
        remove_udev_db(maj, mino);
    fprintf(stderr, "ktr2-hotplugd: removed %s (%u:%u)\n", devpath, maj, mino);
}

static void coldplug_scan(void) {
    DIR *d = opendir("/sys/class/input");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strncmp(de->d_name, "event", 5) != 0 || !isdigit((unsigned char)de->d_name[5]))
                continue;
            char dp[300], devtxt[32] = {0};
            snprintf(dp, sizeof(dp), "/sys/class/input/%s/dev", de->d_name);
            unsigned int maj = 0, mino = 0;
            if (read_sysfs_line(dp, devtxt, sizeof(devtxt)) &&
                sscanf(devtxt, "%u:%u", &maj, &mino) == 2) {
                handle_input_event_add(de->d_name, maj, mino);
            }
        }
        closedir(d);
    }

    d = opendir("/sys/class/hidraw");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strncmp(de->d_name, "hidraw", 6) != 0 || !isdigit((unsigned char)de->d_name[6]))
                continue;
            char dp[300], devtxt[32] = {0};
            snprintf(dp, sizeof(dp), "/sys/class/hidraw/%s/dev", de->d_name);
            unsigned int maj = 0, mino = 0;
            if (read_sysfs_line(dp, devtxt, sizeof(devtxt)) &&
                sscanf(devtxt, "%u:%u", &maj, &mino) == 2) {
                handle_hidraw_add(de->d_name, maj, mino);
            }
        }
        closedir(d);
    }
}

int main(void) {
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);
    setlinebuf(stderr);

    ensure_dirs();

    int sock = socket(PF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    if (sock < 0) {
        fprintf(stderr, "ktr2-hotplugd: netlink socket failed: %s\n", strerror(errno));
        return 1;
    }

    int rcvbuf = 256 * 1024;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUFFORCE, &rcvbuf, sizeof(rcvbuf));

    struct sockaddr_nl addr;
    memset(&addr, 0, sizeof(addr));
    addr.nl_family = AF_NETLINK;
    addr.nl_pid = (uint32_t)getpid();
    addr.nl_groups = 1; /* Kernel uevents */

    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "ktr2-hotplugd: netlink bind failed: %s\n", strerror(errno));
        close(sock);
        return 1;
    }

    /* Bind netlink BEFORE coldplug so no add/remove event is lost in between. */
    coldplug_scan();
    fprintf(stderr, "ktr2-hotplugd: ready (listening on NETLINK_KOBJECT_UEVENT)\n");

    char buf[4096];
    while (g_running) {
        ssize_t len = recv(sock, buf, sizeof(buf) - 1, 0);
        if (len < 0) {
            if (errno == EINTR) continue;
            break;
        }
        buf[len] = '\0';

        const char *action = NULL;
        const char *subsys = NULL;
        const char *devname = NULL;
        unsigned int maj = 0, mino = 0;

        for (ssize_t i = 0; i < len; ) {
            const char *line = buf + i;
            size_t slen = strlen(line);
            if (strncmp(line, "ACTION=", 7) == 0) action = line + 7;
            else if (strncmp(line, "SUBSYSTEM=", 10) == 0) subsys = line + 10;
            else if (strncmp(line, "DEVNAME=", 8) == 0) devname = line + 8;
            else if (strncmp(line, "MAJOR=", 6) == 0) maj = (unsigned int)strtoul(line + 6, NULL, 10);
            else if (strncmp(line, "MINOR=", 6) == 0) mino = (unsigned int)strtoul(line + 6, NULL, 10);
            i += (ssize_t)slen + 1;
        }

        if (!action || !subsys || !devname) continue;

        if (strcmp(subsys, "input") == 0) {
            const char *base = strrchr(devname, '/');
            base = base ? (base + 1) : devname;
            if (strncmp(base, "event", 5) != 0 || !isdigit((unsigned char)base[5]))
                continue;
            if ((strcmp(action, "add") == 0 || strcmp(action, "change") == 0) && maj > 0) {
                handle_input_event_add(base, maj, mino);
            } else if (strcmp(action, "remove") == 0) {
                handle_remove("input", base, maj, mino);
            }
        } else if (strcmp(subsys, "hidraw") == 0) {
            const char *base = strrchr(devname, '/');
            base = base ? (base + 1) : devname;
            if (strncmp(base, "hidraw", 6) != 0 || !isdigit((unsigned char)base[6]))
                continue;
            if ((strcmp(action, "add") == 0 || strcmp(action, "change") == 0) && maj > 0) {
                handle_hidraw_add(base, maj, mino);
            } else if (strcmp(action, "remove") == 0) {
                handle_remove("hidraw", base, maj, mino);
            }
        }
    }

    close(sock);
    return 0;
}
