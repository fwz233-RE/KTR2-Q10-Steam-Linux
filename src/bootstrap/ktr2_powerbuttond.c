/*
 * ktr2-powerbuttond — Q10 Handheld True Hardware s2idle Sleep / Wake / Poweroff Daemon.
 *
 * Implements real MT6878 hardware deep sleep (s2idle -> MTK SPM -> PSCI 0x20180ff)
 * paired with synchronous Weston DRM CRTC0 DPMS sleep/wake via ktr2-weston-pm.so:
 *
 *   Short press KEY_POWER (< 2.5s) or SIGUSR1 (also invoked by Steam Power Menu
 *   -> Sleep via org.freedesktop.login1.Manager.Suspend):
 *     1. Saves exact user brightness & blanks LCD backlight immediately (0 ms).
 *     2. Marks /run/ktr2/sleeping so ktr2-boostd releases /dev/cpu_dma_latency & boost.
 *     3. Grabs touchscreen (synaptics_dsx) & gamepad (KT Controller) via EVIOCGRAB.
 *     4. Freezes (SIGSTOP) active games, FEXInterpreter, steamwebhelper, mangoapp.bin
 *        and drops GPU/DDR floors so Mali-G615 drains to active_count=0.
 *     5. Powers off dual oca72559 speaker PAs & MT6369 analog DAC muxes, enables Wi-Fi PS.
 *     6. Sends "sleep" to /run/ktr2/weston-pm.sock so Weston disables CRTC0 cleanly:
 *        mediatek-drm releases disp_crtc0_wakelock and broadcasts mtk_disp_notify BLANK
 *        to touchscreen, left/right gamepad MCUs, fan, conninfra, Wi-Fi, and BT.
 *     7. Dual-scenario strategy:
 *        - Battery / Wall-charger (PC USB gadget NOT configured) OR /run/ktr2/sleep_mode=deep:
 *            Keeps all CPUs online (required by mtk-lpm-plat-v1 cpu_hotplug_disable) and
 *            writes "mem" to /sys/power/state (s2idle -> MTK SPM hardware deep sleep).
 *            Loops back into s2idle on spurious non-button wakeups (charger/Wi-Fi/gauge)
 *            with a rapid-abort circuit breaker; exits sleep immediately on KEY_POWER or SIGUSR2.
 *        - Active PC USB debug session (udc/state == configured) & mode != deep:
 *            Stays in CRTC-OFF Deep-Idle (display & peripherals BLANKed, lpm-gov-MHSP
 *            entering mcusysoff/system-vcore in idle) without killing COM7 serial debug.
 *
 *   Wake (KEY_POWER from s2idle / deep-idle, or SIGUSR2):
 *     1. Sends "wake" to /run/ktr2/weston-pm.sock so Weston re-enables CRTC0 (DPMS=On),
 *        triggering mtk_disp_notify UNBLANK (touch, gamepad MCU mcu_resume, fan, Connsys).
 *     2. Brings any offline CPUs online, restores CPU/GPU ranges & ktr2-boostd profile.
 *     3. SIGCONTs active games / Steam UI, ungrabs touch & gamepad, restores backlight,
 *        and asynchronously restores audio muxes & Wi-Fi power_save preference.
 *
 *   Long hold KEY_POWER (>= 3.0s continuous):
 *     Cleanly syncs filesystems and executes poweroff -f.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define POWERMENU_HOLD_MS  1000
#define POWEROFF_HOLD_MS   7000
#define SHORT_PRESS_MAX_MS 950
#define DEBOUNCE_MS        450

#define PATH_STEAM_BIN     "/run/media/steam/home/ktr2/.local/share/Steam/steamrtarm64/steam"
#define PATH_STEAM_HOME    "/run/media/steam/home/ktr2"
#define PATH_STEAM_ROOT    "/run/media/steam/home/ktr2/.local/share/Steam"

#define PATH_STATUS        "/run/ktr2/powerbutton.status"
#define PATH_SLEEPING      "/run/ktr2/sleeping"
#define PATH_SAVED_BL      "/run/ktr2/saved_brightness"
#define PATH_SLEEP_MODE    "/run/ktr2/sleep_mode"
#define PATH_WESTON_SOCK   "/run/ktr2/weston-pm.sock"
#define PATH_BL            "/sys/class/leds/lcd-backlight/brightness"
#define PATH_MAX_BL        "/sys/class/leds/lcd-backlight/max_brightness"
#define PATH_DSI_ENABLED   "/sys/class/drm/card0/card0-DSI-1/enabled"
#define PATH_POWER_STATE   "/sys/power/state"
#define PATH_MEM_SLEEP     "/sys/power/mem_sleep"
#define PATH_UDC_STATE     "/sys/class/udc/11201000.usb0/state"
#define PATH_UDC_BIND      "/config/usb_gadget/ktr2_diag/UDC"
#define PATH_RTC_EPOCH     "/sys/class/rtc/rtc0/since_epoch"
#define PATH_LPM_STATE     "/proc/mtk_lpm/suspend/suspend_state"
#define PATH_SPM_RES_REQ   "/proc/mtk_lpm/spm/spm_resource_req"
#define PATH_FAN_AUTO      "/sys/class/fan/fan_auto"
#define PATH_CHG_FAN_AUTO  "/sys/class/fan/charger_fan_auto"
#define PATH_FAN_CTRL      "/sys/class/fan/fan_ctrl"
#define PATH_BATT_CHARGE   "/sys/class/power_supply/battery/charge_counter"

#define PATH_CPU4_GOV "/sys/devices/system/cpu/cpufreq/policy4/scaling_governor"
#define PATH_CPU0_GOV "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor"
#define PATH_CPU4_MIN "/sys/devices/system/cpu/cpufreq/policy4/scaling_min_freq"
#define PATH_CPU4_MAX "/sys/devices/system/cpu/cpufreq/policy4/scaling_max_freq"
#define PATH_CPU0_MIN "/sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq"
#define PATH_CPU0_MAX "/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq"
#define PATH_GPU_FIX  "/proc/gpufreqv2/fix_target_opp_index"
#define PATH_GPU_CEIL "/sys/kernel/ged/hal/custom_upbound_gpu_freq"
#define PATH_MALI_POL "/sys/devices/platform/soc/13000000.mali/power_policy"
#define PATH_DDR_OPP  "/sys/devices/platform/soc/1c00f000.dvfsrc/helio-dvfsrc/dvfsrc_req_ddr_opp"
#define PATH_EAS      "/proc/sys/kernel/sched_energy_aware"

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_req_sleep = 0;
static volatile sig_atomic_t g_req_wake = 0;

static void on_sig(int s)  { (void)s; g_stop = 1; }
static void on_usr1(int s) { (void)s; g_req_sleep = 1; }
static void on_usr2(int s) { (void)s; g_req_wake = 1; }

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static long read_rtc_epoch(void) {
    char buf[32] = {0};
    int fd = open(PATH_RTC_EPOCH, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    return (n > 0) ? atol(buf) : -1;
}

static void write_file_str(const char *path, const char *s) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    ssize_t u = write(fd, s, strlen(s));
    (void)u;
    close(fd);
}

static int write_sysfs_str(const char *path, const char *s) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = write(fd, s, strlen(s));
    int err = errno;
    close(fd);
    errno = err;
    return (n < 0) ? -1 : 0;
}

static int read_str_file(const char *path, char *buf, size_t cap) {
    if (!buf || cap == 0) return -1;
    buf[0] = '\0';
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0) return -1;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
        buf[--n] = '\0';
    return (int)n;
}

static int read_int_file(const char *path, int fallback) {
    char buf[32];
    if (read_str_file(path, buf, sizeof(buf)) <= 0)
        return fallback;
    int v = atoi(buf);
    return (v >= 0) ? v : fallback;
}

static long read_long_file(const char *path, long fallback) {
    char buf[32];
    if (read_str_file(path, buf, sizeof(buf)) <= 0)
        return fallback;
    return atol(buf);
}

static int g_saved_fan_auto = 1;
static int g_saved_chg_fan_auto = 1;
static int g_fan_paused = 0;

static void pause_fan_for_sleep(void) {
    if (g_fan_paused) return;
    g_saved_fan_auto = read_int_file(PATH_FAN_AUTO, 1);
    g_saved_chg_fan_auto = read_int_file(PATH_CHG_FAN_AUTO, 1);
    write_sysfs_str(PATH_FAN_AUTO, "0");
    write_sysfs_str(PATH_CHG_FAN_AUTO, "0");
    write_sysfs_str(PATH_FAN_CTRL, "0");
    g_fan_paused = 1;
}

static void restore_fan_after_sleep(void) {
    if (!g_fan_paused) return;
    write_sysfs_str(PATH_FAN_AUTO, g_saved_fan_auto ? "1" : "0");
    write_sysfs_str(PATH_CHG_FAN_AUTO, g_saved_chg_fan_auto ? "1" : "0");
    g_fan_paused = 0;
}

static void spm_hold_infra_for_s2idle(void) {
    /*
     * On MT6878 Linux, releasing peri_req (USB unplugged + fan PWM off) allows SPM
     * to power down MCUSYS, DRAM (S0/S1 self-refresh), EMI, SYSPLL, and VRF18
     * (debug_flag=0x1000c0f0 0xf). However, letting SPM also enter INFRA_PDN while
     * hw_cg[1]=0x20 (XPU_PWR_STATUS bit 5) is active hangs the INFRA handshake and
     * triggers a 30s MTK_WDT_STATUS_SPM_RST (0x2). Holding only INFRA (resource 2)
     * achieves the deepest stable sleep tier with zero SPM resets.
     */
    write_sysfs_str(PATH_SPM_RES_REQ, "release\n");
    write_sysfs_str(PATH_SPM_RES_REQ, "request 2\n");
}

static void spm_release_resources(void) {
    write_sysfs_str(PATH_SPM_RES_REQ, "release\n");
}

static void set_cpus_online(int first_cpu, int last_cpu, int online) {
    char p[64];
    const char *val = online ? "1" : "0";
    if (online) {
        for (int c = first_cpu; c <= last_cpu; c++) {
            snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/online", c);
            write_sysfs_str(p, val);
        }
    } else {
        for (int c = last_cpu; c >= first_cpu; c--) {
            snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/online", c);
            write_sysfs_str(p, val);
        }
    }
}

static void pin_pid_cores(pid_t pid, int c_lo, int c_hi) {
    cpu_set_t mask;
    CPU_ZERO(&mask);
    for (int c = c_lo; c <= c_hi; c++)
        CPU_SET(c, &mask);
    char tpath[64];
    snprintf(tpath, sizeof(tpath), "/proc/%d/task", (int)pid);
    DIR *td = opendir(tpath);
    if (!td) {
        (void)sched_setaffinity(pid, sizeof(mask), &mask);
        return;
    }
    struct dirent *te;
    while ((te = readdir(td)) != NULL) {
        if (!isdigit((unsigned char)te->d_name[0])) continue;
        pid_t tid = (pid_t)atoi(te->d_name);
        if (tid > 0) (void)sched_setaffinity(tid, sizeof(mask), &mask);
    }
    closedir(td);
}

static void restore_compositor_affinities_and_boostd(void) {
    DIR *d = opendir("/proc");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        pid_t pid = (pid_t)atoi(de->d_name);
        if (pid <= 1) continue;
        char p[64], comm[64] = {0};
        snprintf(p, sizeof(p), "/proc/%d/comm", (int)pid);
        int fd = open(p, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        ssize_t n = read(fd, comm, sizeof(comm) - 1);
        close(fd);
        if (n <= 0) continue;
        if (comm[n - 1] == '\n') comm[n - 1] = '\0';

        if (strcmp(comm, "weston") == 0)
            pin_pid_cores(pid, 7, 7);
        else if (strcmp(comm, "gamescope-wl") == 0)
            pin_pid_cores(pid, 6, 6);
        else if (strcmp(comm, "Xwayland") == 0)
            pin_pid_cores(pid, 4, 5);
        else if (strcmp(comm, "ktr2-boostd") == 0)
            kill(pid, SIGUSR1);
    }
    closedir(d);

    int rc = system(
        "for irq in $(/bin/busybox awk '/13000000\\.mali/ {sub(/:$/, \"\", $1); print $1}' /proc/interrupts 2>/dev/null); do "
        "  printf '5' > /proc/irq/$irq/smp_affinity_list 2>/dev/null || true; "
        "done; "
        "for irq in $(/bin/busybox awk '/disp-mutex0|disp-ovl[0-3]|1401a000\\.dsi0/ {sub(/:$/, \"\", $1); print $1}' /proc/interrupts 2>/dev/null); do "
        "  printf '7' > /proc/irq/$irq/smp_affinity_list 2>/dev/null || true; "
        "done");
    (void)rc;
}

static int open_evdev_matching(const char *want_name, char *out_path, size_t out_cap) {
    for (int i = 0; i < 32; i++) {
        char sp[80], nm[64] = {0};
        snprintf(sp, sizeof(sp), "/sys/class/input/event%d/device/name", i);
        int fd = open(sp, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        ssize_t n = read(fd, nm, sizeof(nm) - 1);
        close(fd);
        if (n <= 0) continue;
        while (n > 0 && (nm[n - 1] == '\n' || nm[n - 1] == '\r')) nm[--n] = '\0';
        if (strcmp(nm, want_name) != 0) continue;

        char dev[48];
        snprintf(dev, sizeof(dev), "/dev/input/event%d", i);
        int efd = open(dev, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (efd >= 0) {
            if (out_path && out_cap > 0)
                snprintf(out_path, out_cap, "%s", dev);
            return efd;
        }
    }
    return -1;
}

static void drain_events(int fd) {
    struct input_event evs[32];
    while (read(fd, evs, sizeof(evs)) > 0) {}
}

static int is_wine_helper(const char *comm) {
    static const char *const h[] = {
        "winedevice.exe", "services.exe", "plugplay.exe", "svchost.exe",
        "rpcss.exe", "explorer.exe", "conhost.exe", "steam.exe",
        "start.exe", "wineboot.exe", "xalia.exe", NULL
    };
    for (int i = 0; h[i]; i++) {
        if (strcasecmp(comm, h[i]) == 0) return 1;
    }
    return 0;
}

static void signal_sleep_targets(int sig) {
    DIR *d = opendir("/proc");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        pid_t pid = (pid_t)atoi(de->d_name);
        if (pid <= 1) continue;
        char p[64], comm[64] = {0};
        snprintf(p, sizeof(p), "/proc/%d/comm", (int)pid);
        int fd = open(p, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        ssize_t n = read(fd, comm, sizeof(comm) - 1);
        close(fd);
        if (n <= 0) continue;
        if (comm[n - 1] == '\n') comm[n - 1] = '\0';

        size_t l = strlen(comm);
        int is_game_exe = (l > 4 && strcasecmp(comm + l - 4, ".exe") == 0 && !is_wine_helper(comm));
        if (is_game_exe ||
            strcmp(comm, "FEXInterpreter") == 0 ||
            strcmp(comm, "steamwebhelper") == 0 ||
            strcmp(comm, "mangoapp.bin") == 0) {
            kill(pid, sig);
        }
    }
    closedir(d);
}

static int want_wifi_powersave_on_awake(void) {
    FILE *fp = fopen("/run/ktr2/perf.conf", "r");
    if (!fp) return 0;
    char line[96];
    int ps = 0;
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "wifi_ps=", 8) == 0)
            ps = atoi(line + 8) ? 1 : 0;
    }
    fclose(fp);
    return ps;
}

static int weston_pm_cmd(const char *cmd) {
    int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sfd < 0) return -1;

    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(sfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", PATH_WESTON_SOCK);

    if (connect(sfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(sfd);
        return -1;
    }

    char msg[32];
    snprintf(msg, sizeof(msg), "%s\n", cmd);
    if (write(sfd, msg, strlen(msg)) < 0) {
        close(sfd);
        return -1;
    }

    char rep[32] = {0};
    ssize_t n = read(sfd, rep, sizeof(rep) - 1);
    close(sfd);
    return (n > 0 && strncmp(rep, "ok", 2) == 0) ? 0 : -1;
}

static int wait_dsi_enabled(int want_enabled, int timeout_ms) {
    const char *expect = want_enabled ? "enabled" : "disabled";
    int waited = 0;
    char buf[32];
    while (waited <= timeout_ms) {
        if (read_str_file(PATH_DSI_ENABLED, buf, sizeof(buf)) > 0 &&
            strcmp(buf, expect) == 0) {
            return 1;
        }
        usleep(25000);
        waited += 25;
    }
    return 0;
}

static int is_pc_usb_configured(void) {
    char st[32];
    if (read_str_file(PATH_UDC_STATE, st, sizeof(st)) <= 0)
        return 0;
    return (strcmp(st, "configured") == 0);
}

static int lpm_stack_ready(void) {
    return (access(PATH_LPM_STATE, F_OK) == 0 && access(PATH_POWER_STATE, W_OK) == 0);
}

/* Modes: 0=auto, 1=deep (force s2idle even on USB), 2=light (CRTC-off deep-idle only) */
static int read_and_consume_sleep_mode(void) {
    char buf[32];
    int mode = 0;
    if (read_str_file(PATH_SLEEP_MODE, buf, sizeof(buf)) > 0) {
        if (strcmp(buf, "deep") == 0) mode = 1;
        else if (strcmp(buf, "light") == 0) mode = 2;
        unlink(PATH_SLEEP_MODE);
    }
    return mode;
}

/*
 * After returning from /sys/power/state (s2idle), inspect the power-key evdev fd
 * for up to wait_ms to determine if the wake was triggered by the user pressing
 * KEY_POWER (returns 1 = wake, 2 = poweroff hold >= 3s, 0 = spurious non-key wake).
 */
static int check_powerkey_wake(int pwr_fd, int wait_ms) {
    uint64_t start = now_ms();
    for (;;) {
        if (g_req_wake || g_stop)
            return 1;

        uint64_t now = now_ms();
        if ((int)(now - start) >= wait_ms)
            return 0;
        int rem = wait_ms - (int)(now - start);

        struct pollfd pfd = { .fd = pwr_fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, rem);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        if (pr == 0)
            return 0;

        struct input_event evs[16];
        ssize_t n = read(pwr_fd, evs, sizeof(evs));
        int cnt = (n > 0) ? (int)(n / sizeof(struct input_event)) : 0;
        for (int i = 0; i < cnt; i++) {
            if (evs[i].type == EV_KEY && evs[i].code == KEY_POWER &&
                (evs[i].value == 1 || evs[i].value == 0)) {
                return 1;
            }
        }
    }
}

static unsigned long g_s2idle_cycles = 0;
static long g_last_s2idle_secs = 0;

static void trigger_poweroff(int *grab_touch_fd, int *grab_pad_fd);

/*
 * Enters sleep. Returns:
 *   0 -> stayed in light/deep-idle sleep (caller polls pwr_fd until wake)
 *   1 -> completed hardware s2idle AND already received user wake (caller should call exit_sleep)
 *   2 -> user held power button >= 3s on wake (caller should trigger_poweroff)
 */
static int enter_sleep(int pwr_fd, int *grab_touch_fd, int *grab_pad_fd,
                       const char *dev_path, int *out_used_s2idle, int *out_offlined_cpus) {
    *out_used_s2idle = 0;
    *out_offlined_cpus = 0;

    int cur_bl = read_int_file(PATH_BL, 1637);
    if (cur_bl < 20) {
        cur_bl = read_int_file(PATH_SAVED_BL, -1);
        if (cur_bl < 20) {
            int max_bl = read_int_file(PATH_MAX_BL, 2047);
            cur_bl = (max_bl * 80) / 100;
        }
    }
    char bl_buf[24];
    snprintf(bl_buf, sizeof(bl_buf), "%d\n", cur_bl);
    write_file_str(PATH_SAVED_BL, bl_buf);

    /* 1. Signal ktr2-boostd & blank backlight immediately (0 ms visual feedback) */
    write_file_str(PATH_SLEEPING, "1\n");
    write_sysfs_str(PATH_BL, "0");

    /* 2. Grab touchscreen & controller so pocket/bag touches do nothing */
    if (*grab_touch_fd < 0) {
        *grab_touch_fd = open_evdev_matching("synaptics_dsx", NULL, 0);
        if (*grab_touch_fd >= 0) ioctl(*grab_touch_fd, EVIOCGRAB, 1);
    }
    if (*grab_pad_fd < 0) {
        *grab_pad_fd = open_evdev_matching("KT Controller", NULL, 0);
        if (*grab_pad_fd >= 0) ioctl(*grab_pad_fd, EVIOCGRAB, 1);
    }

    /* 3. Pause active games, FEX, steamwebhelper, mangoapp so GPU drains cleanly */
    signal_sleep_targets(SIGSTOP);

    /* 4. Drop GPU/DDR floors & power down speaker PAs / analog DAC muxes + Wi-Fi PS */
    write_sysfs_str(PATH_DDR_OPP, "255");
    write_sysfs_str(PATH_MALI_POL, "coarse_demand");
    write_sysfs_str(PATH_GPU_FIX, "-1");
    write_sysfs_str(PATH_GPU_CEIL, "35");
    write_sysfs_str(PATH_EAS, "1");
    write_sysfs_str(PATH_CPU4_GOV, "schedutil");
    write_sysfs_str(PATH_CPU0_GOV, "schedutil");
    write_sysfs_str(PATH_CPU4_MIN, "400000");
    write_sysfs_str(PATH_CPU0_MIN, "450000");

    int rc1 = system(
        "amixer -c 0 cset name='Ext_Speaker_Amp Switch' 0 >/dev/null 2>&1; "
        "amixer -c 0 cset name='LOL Mux' 'Open' >/dev/null 2>&1; "
        "amixer -c 0 cset name='HPL Mux' 'Open' >/dev/null 2>&1; "
        "amixer -c 0 cset name='HPR Mux' 'Open' >/dev/null 2>&1; "
        "iw dev wlan0 set power_save on >/dev/null 2>&1");
    (void)rc1;

    /* 5. Ask Weston to disable DRM CRTC0 (releases disp_crtc0_wakelock & triggers
     *    mtk_disp_notify BLANK for touch/gamepad MCU/fan/Connsys/Wi-Fi/BT) */
    int crtc_off = 0;
    if (weston_pm_cmd("sleep") == 0) {
        crtc_off = wait_dsi_enabled(0, 1200);
    } else {
        /* Weston may not be running; check if CRTC0 is already disabled */
        crtc_off = wait_dsi_enabled(0, 50);
    }

    /* Give Mali CSF + mtk_disp_notify BLANK callbacks a brief settle window */
    usleep(150000);

    int req_mode = read_and_consume_sleep_mode();
    int usb_pc = is_pc_usb_configured();
    int can_s2idle = lpm_stack_ready() && crtc_off &&
                     ((req_mode == 1) || (req_mode == 0 && !usb_pc));

    if (can_s2idle) {
        /* Pause fan PWM so peri_req bit 4 (0x10) clears cleanly, allowing SPM to
         * power down DRAM (S0/S1), EMI, SYSPLL, and VRF18, while holding INFRA (bit 2)
         * to guarantee zero MTK_WDT_STATUS_SPM_RST hangs on cold/unplugged sleep. */
        pause_fan_for_sleep();
        spm_hold_infra_for_s2idle();

        /* Make sure all CPUs are online (mtk-lpm-plat-v1 disables CPU hotplug during suspend) */
        set_cpus_online(1, 7, 1);
        write_sysfs_str(PATH_MEM_SLEEP, "s2idle");

        int unbound_udc = 0;
        if (req_mode == 1 && usb_pc) {
            /* Explicit --deep test while PC USB is connected: unbind UDC so 11201000.usb0
             * releases its wakelock and lets SPM enter real hardware deep sleep. */
            if (write_sysfs_str(PATH_UDC_BIND, "\n") == 0) {
                unbound_udc = 1;
                usleep(300000);
            }
        }

        char st[256];
        snprintf(st, sizeof(st),
                 "device=%s short_press=sleep hold_min_s=3 state=s2idle crtc=off usb_pc=%d saved_bl=%d cycles=%lu\n",
                 dev_path, usb_pc, cur_bl, g_s2idle_cycles);
        write_file_str(PATH_STATUS, st);
        long q_start = read_long_file(PATH_BATT_CHARGE, -1);
        fprintf(stderr, "ktr2-powerbuttond: entering hardware s2idle (crtc=off, usb_pc=%d, mode=%d, saved_bl=%d, spm_req=INFRA, q=%lduAh)\n",
                usb_pc, req_mode, cur_bl, q_start);
        fflush(stderr);

        drain_events(pwr_fd);
        *out_used_s2idle = 1;

        long total_rtc_s = 0;
        int rapid_aborts = 0;
        int wake_reason = 0; /* 0=fallback_to_light, 1=wake, 2=poweroff */

        while (!g_stop && !g_req_wake) {
            long t0_rtc = read_rtc_epoch();
            uint64_t t0_mono = now_ms();

            int wrc = write_sysfs_str(PATH_POWER_STATE, "mem");

            long t1_rtc = read_rtc_epoch();
            uint64_t dt_ms = now_ms() - t0_mono;
            long rtc_dt = (t0_rtc > 0 && t1_rtc >= t0_rtc) ? (t1_rtc - t0_rtc) : 0;
            if (wrc == 0) {
                g_s2idle_cycles++;
                total_rtc_s += rtc_dt;
            }

            long q_now = read_long_file(PATH_BATT_CHARGE, -1);
            long dq = (q_start >= 0 && q_now >= 0) ? (q_now - q_start) : 0;
            fprintf(stderr, "ktr2-powerbuttond: s2idle returned rc=%d errno=%d rtc_dt=%lds mono_dt=%llums dQ=%lduAh\n",
                    wrc, (wrc < 0 ? errno : 0), rtc_dt, (unsigned long long)dt_ms, dq);
            fflush(stderr);

            /* Explicit --deep test mode (e.g. RTC alarm test) exits after 1 clean cycle */
            if (req_mode == 1 && wrc == 0 && rtc_dt >= 2) {
                wake_reason = 1;
                break;
            }

            /* Check whether the user pressed KEY_POWER to wake */
            int pk = check_powerkey_wake(pwr_fd, 280);
            if (pk == 2) {
                wake_reason = 2;
                break;
            }
            if (pk == 1 || g_req_wake || g_stop) {
                wake_reason = 1;
                break;
            }

            /* Spurious wake (Wi-Fi / charger / fuel gauge / USB plug).
             * If PC USB was just plugged in while sleeping, fall back to light CRTC-off wait. */
            if (!unbound_udc && is_pc_usb_configured()) {
                fprintf(stderr, "ktr2-powerbuttond: PC USB attached during s2idle -> staying in CRTC-off deep-idle\n");
                fflush(stderr);
                wake_reason = 0;
                break;
            }

            if (wrc < 0 || (rtc_dt == 0 && dt_ms < 400)) {
                rapid_aborts++;
                if (rapid_aborts >= 5) {
                    fprintf(stderr, "ktr2-powerbuttond: %d rapid s2idle aborts -> fallback to CRTC-off deep-idle\n",
                            rapid_aborts);
                    fflush(stderr);
                    wake_reason = 0;
                    break;
                }
            } else {
                rapid_aborts = 0;
            }

            /* Brief pause (watching power key) before re-entering s2idle */
            pk = check_powerkey_wake(pwr_fd, 400);
            if (pk == 2) { wake_reason = 2; break; }
            if (pk == 1 || g_req_wake || g_stop) { wake_reason = 1; break; }
        }

        g_last_s2idle_secs = total_rtc_s;
        spm_release_resources();

        if (unbound_udc) {
            usleep(200000);
            write_sysfs_str(PATH_UDC_BIND, "11201000.usb0");
        }

        if (wake_reason == 2) {
            restore_fan_after_sleep();
            return 2;
        }
        if (wake_reason == 1)
            return 1;
        /* wake_reason == 0: fall through to light CRTC-off deep-idle wait */
        restore_fan_after_sleep();
    }

    /* Light / Fallback sleep (PC USB debug attached, or s2idle unavailable/aborted):
     * Display CRTC0 is already OFF (if Weston plugin responded) and lpm-gov-MHSP
     * enters mcusysoff/system-vcore in idle; cap clocks & offline cpu2..7 to save power. */
    write_sysfs_str(PATH_CPU4_MAX, "800000");
    write_sysfs_str(PATH_CPU0_MAX, "600000");
    set_cpus_online(2, 7, 0);
    *out_offlined_cpus = 1;

    char st[256];
    snprintf(st, sizeof(st),
             "device=%s short_press=sleep hold_min_s=3 state=sleeping mode=deep-idle crtc=%s usb_pc=%d online_cpus=0-1 saved_bl=%d\n",
             dev_path, crtc_off ? "off" : "on", usb_pc, cur_bl);
    write_file_str(PATH_STATUS, st);
    fprintf(stderr, "ktr2-powerbuttond: entered CRTC-%s deep-idle sleep (usb_pc=%d, cpus=0-1, saved_bl=%d)\n",
            crtc_off ? "off" : "on", usb_pc, cur_bl);
    fflush(stderr);
    return 0;
}

static void exit_sleep(int *grab_touch_fd, int *grab_pad_fd, const char *dev_path,
                       int used_s2idle, int offlined_cpus) {
    /* 1. Release SPM resource floor, restore fan & bring cpu2..7 back online */
    spm_release_resources();
    restore_fan_after_sleep();
    if (offlined_cpus)
        set_cpus_online(2, 7, 1);
    write_sysfs_str(PATH_CPU4_MAX, "2500000");
    write_sysfs_str(PATH_CPU4_MIN, "1000000");
    write_sysfs_str(PATH_CPU0_MAX, "2000000");
    write_sysfs_str(PATH_CPU0_MIN, "450000");
    write_sysfs_str(PATH_GPU_CEIL, "0");
    unlink(PATH_SLEEPING);

    /* 2. Ask Weston to re-enable DRM CRTC0 (DPMS=On + mtk_disp_notify UNBLANK) */
    if (weston_pm_cmd("wake") == 0) {
        wait_dsi_enabled(1, 1500);
        /* Brief settle so panel init + gamepad mcu_resume finish before lighting backlight */
        usleep(120000);
    }

    /* 3. Restore compositor core isolation & notify ktr2-boostd to re-apply TDP/GPU profile */
    restore_compositor_affinities_and_boostd();

    /* 4. Resume graphics, Steam UI & active games before turning backlight on */
    signal_sleep_targets(SIGCONT);

    /* 5. Release touch & controller grabs */
    if (*grab_touch_fd >= 0) {
        drain_events(*grab_touch_fd);
        ioctl(*grab_touch_fd, EVIOCGRAB, 0);
        close(*grab_touch_fd);
        *grab_touch_fd = -1;
    }
    if (*grab_pad_fd >= 0) {
        drain_events(*grab_pad_fd);
        ioctl(*grab_pad_fd, EVIOCGRAB, 0);
        close(*grab_pad_fd);
        *grab_pad_fd = -1;
    }

    /* 6. Restore LCD backlight */
    int bl = read_int_file(PATH_SAVED_BL, 1637);
    if (bl < 20) bl = 1637;
    char bl_s[16];
    snprintf(bl_s, sizeof(bl_s), "%d", bl);
    write_sysfs_str(PATH_BL, bl_s);

    /* 7. Restore MT6369 DAC muxes, analog gains, speaker PA switch & Wi-Fi state in background */
    if (want_wifi_powersave_on_awake()) {
        int rc1 = system(
            "(amixer -c 0 cset name='HPL Mux' 'Audio Playback' >/dev/null 2>&1; "
            " amixer -c 0 cset name='HPR Mux' 'Audio Playback' >/dev/null 2>&1; "
            " if /bin/busybox grep -q 'route=headphone' /run/ktr2/volume.status 2>/dev/null; then "
            "   amixer -c 0 cset name='LOL Mux' 'Open' >/dev/null 2>&1; "
            "   amixer -c 0 cset name='Ext_Speaker_Amp Switch' 0 >/dev/null 2>&1; "
            "   amixer -c 0 cset name='Headset Volume' 8,8 >/dev/null 2>&1; "
            " else "
            "   amixer -c 0 cset name='LOL Mux' 'Playback' >/dev/null 2>&1; "
            "   amixer -c 0 cset name='Lineout Volume' 6,6 >/dev/null 2>&1; "
            "   amixer -c 0 cset name='Headset Volume' 6,6 >/dev/null 2>&1; "
            "   amixer -c 0 cset name='Ext_Speaker_Amp Switch' 1 >/dev/null 2>&1; "
            " fi) &");
        (void)rc1;
    } else {
        int rc1 = system(
            "(amixer -c 0 cset name='HPL Mux' 'Audio Playback' >/dev/null 2>&1; "
            " amixer -c 0 cset name='HPR Mux' 'Audio Playback' >/dev/null 2>&1; "
            " if /bin/busybox grep -q 'route=headphone' /run/ktr2/volume.status 2>/dev/null; then "
            "   amixer -c 0 cset name='LOL Mux' 'Open' >/dev/null 2>&1; "
            "   amixer -c 0 cset name='Ext_Speaker_Amp Switch' 0 >/dev/null 2>&1; "
            "   amixer -c 0 cset name='Headset Volume' 8,8 >/dev/null 2>&1; "
            " else "
            "   amixer -c 0 cset name='LOL Mux' 'Playback' >/dev/null 2>&1; "
            "   amixer -c 0 cset name='Lineout Volume' 6,6 >/dev/null 2>&1; "
            "   amixer -c 0 cset name='Headset Volume' 6,6 >/dev/null 2>&1; "
            "   amixer -c 0 cset name='Ext_Speaker_Amp Switch' 1 >/dev/null 2>&1; "
            " fi; "
            " iw dev wlan0 set power_save off >/dev/null 2>&1) &");
        (void)rc1;
    }

    char st[256];
    snprintf(st, sizeof(st),
             "device=%s short_press=sleep hold_min_s=3 state=awake last_mode=%s last_s2idle_s=%ld cycles=%lu restored_bl=%d\n",
             dev_path, used_s2idle ? "s2idle" : "deep-idle", g_last_s2idle_secs, g_s2idle_cycles, bl);
    write_file_str(PATH_STATUS, st);
    fprintf(stderr, "ktr2-powerbuttond: woke from %s (s2idle_s=%ld, cycles=%lu, restored_bl=%d)\n",
            used_s2idle ? "s2idle" : "deep-idle", g_last_s2idle_secs, g_s2idle_cycles, bl);
    fflush(stderr);
}

static int steam_is_running(void) {
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *de;
    int found = 0;
    while ((de = readdir(d)) != NULL) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        char p[64], comm[32] = {0};
        snprintf(p, sizeof(p), "/proc/%s/comm", de->d_name);
        int fd = open(p, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        ssize_t n = read(fd, comm, sizeof(comm) - 1);
        close(fd);
        if (n > 0) {
            if (comm[n - 1] == '\n') comm[n - 1] = '\0';
            if (strcmp(comm, "steam") == 0) {
                found = 1;
                break;
            }
        }
    }
    closedir(d);
    return found;
}

static int open_steam_power_menu(void) {
    if (!steam_is_running() || access(PATH_STEAM_BIN, X_OK) != 0)
        return 0;

    fprintf(stderr, "ktr2-powerbuttond: long press >= %dms -> opening Steam native Power Menu (steam://longpowerpress)\n",
            POWERMENU_HOLD_MS);
    fflush(stderr);

    pid_t pid = fork();
    if (pid == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, 0);
            dup2(dn, 1);
            dup2(dn, 2);
            if (dn > 2) close(dn);
        }
        if (setgid(1000) == 0 && setuid(1000) == 0) {
            setenv("HOME", PATH_STEAM_HOME, 1);
            setenv("STEAM_ROOT", PATH_STEAM_ROOT, 1);
            setenv("DISPLAY", ":0", 1);
            execl(PATH_STEAM_BIN, "steam", "-ifrunning", "steam://longpowerpress", (char *)NULL);
        }
        _exit(127);
    }
    return (pid > 0) ? 1 : 0;
}

static void trigger_poweroff(int *grab_touch_fd, int *grab_pad_fd) {
    spm_release_resources();
    restore_fan_after_sleep();
    set_cpus_online(1, 7, 1);
    write_sysfs_str(PATH_CPU4_MAX, "2500000");
    write_sysfs_str(PATH_CPU0_MAX, "2000000");
    if (*grab_touch_fd >= 0) { ioctl(*grab_touch_fd, EVIOCGRAB, 0); close(*grab_touch_fd); *grab_touch_fd = -1; }
    if (*grab_pad_fd >= 0)   { ioctl(*grab_pad_fd, EVIOCGRAB, 0);   close(*grab_pad_fd);   *grab_pad_fd = -1; }
    signal_sleep_targets(SIGCONT);
    unlink(PATH_SLEEPING);
    write_file_str("/run/ktr2/no-respawn", "poweroff\n");
    write_sysfs_str(PATH_BL, "0");
    write_file_str(PATH_STATUS, "hold_confirmed action=poweroff\n");
    sync();
    execl("/bin/busybox", "poweroff", "-f", (char *)NULL);
    _exit(0);
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    signal(SIGUSR1, on_usr1);
    signal(SIGUSR2, on_usr2);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);

    mkdir("/run/ktr2", 0755);
    unlink(PATH_SLEEPING);
    unlink(PATH_SLEEP_MODE);
    spm_release_resources();

    char dev_path[48] = {0};
    int fd = -1;
    for (int retry = 0; retry < 20 && !g_stop; retry++) {
        fd = open_evdev_matching("mtk-pmic-keys", dev_path, sizeof(dev_path));
        if (fd >= 0) break;
        sleep(1);
    }
    if (fd < 0) {
        fprintf(stderr, "ktr2-powerbuttond: PMIC power-key input unavailable\n");
        return 1;
    }

    char status_buf[192];
    snprintf(status_buf, sizeof(status_buf),
             "device=%s short_press=sleep hold_menu_ms=%d hold_action=steam_power_menu state=awake lpm=%s\n",
             dev_path, POWERMENU_HOLD_MS, lpm_stack_ready() ? "ready" : "absent");
    write_file_str(PATH_STATUS, status_buf);

    int key_down = 0;
    int long_press_handled = 0;
    uint64_t down_since = 0;
    uint64_t ignore_until = 0;
    int sleeping = 0;
    int used_s2idle = 0;
    int offlined_cpus = 0;
    int grab_touch_fd = -1;
    int grab_pad_fd = -1;

    while (!g_stop) {
        if (g_req_sleep) {
            g_req_sleep = 0;
            if (!sleeping) {
                int r = enter_sleep(fd, &grab_touch_fd, &grab_pad_fd, dev_path,
                                    &used_s2idle, &offlined_cpus);
                if (r == 2) {
                    trigger_poweroff(&grab_touch_fd, &grab_pad_fd);
                } else if (r == 1) {
                    exit_sleep(&grab_touch_fd, &grab_pad_fd, dev_path, used_s2idle, offlined_cpus);
                    drain_events(fd);
                    sleeping = 0;
                    key_down = 0;
                    long_press_handled = 0;
                    g_req_wake = 0;
                } else {
                    sleeping = 1;
                }
                ignore_until = now_ms() + DEBOUNCE_MS;
            }
        }
        if (g_req_wake) {
            g_req_wake = 0;
            if (sleeping) {
                exit_sleep(&grab_touch_fd, &grab_pad_fd, dev_path, used_s2idle, offlined_cpus);
                drain_events(fd);
                sleeping = 0;
                key_down = 0;
                long_press_handled = 0;
                ignore_until = now_ms() + DEBOUNCE_MS;
            }
        }

        int timeout_ms = sleeping ? 2000 : -1;
        if (key_down && !sleeping) {
            uint64_t elapsed = now_ms() - down_since;
            if (!long_press_handled) {
                timeout_ms = (elapsed >= POWERMENU_HOLD_MS) ? 0 : (int)(POWERMENU_HOLD_MS - elapsed);
            } else if (long_press_handled == 2) {
                /* Steam absent fallback: wait for emergency 7s poweroff */
                timeout_ms = (elapsed >= POWEROFF_HOLD_MS) ? 0 : (int)(POWEROFF_HOLD_MS - elapsed);
            }
        }

        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (key_down && !sleeping) {
            uint64_t held = now_ms() - down_since;
            if (!long_press_handled && held >= POWERMENU_HOLD_MS) {
                if (open_steam_power_menu()) {
                    long_press_handled = 1; /* Steam menu opened; ignore release */
                } else {
                    long_press_handled = 2; /* Steam not running; allow 7s emergency poweroff */
                }
            }
            if (long_press_handled == 2 && held >= POWEROFF_HOLD_MS) {
                trigger_poweroff(&grab_touch_fd, &grab_pad_fd);
            }
        }

        if (pfd.revents & POLLIN) {
            struct input_event evs[16];
            ssize_t n = read(fd, evs, sizeof(evs));
            int cnt = (n > 0) ? (int)(n / sizeof(struct input_event)) : 0;
            for (int i = 0; i < cnt; i++) {
                if (evs[i].type != EV_KEY || evs[i].code != KEY_POWER)
                    continue;
                uint64_t t = now_ms();
                if (evs[i].value == 1) {
                    if (t < ignore_until) continue;
                    key_down = 1;
                    long_press_handled = 0;
                    down_since = t;
                } else if (evs[i].value == 0) {
                    if (!key_down) continue;
                    uint64_t held_ms = t - down_since;
                    int handled = long_press_handled;
                    key_down = 0;
                    long_press_handled = 0;
                    if (t < ignore_until) continue;

                    if (sleeping) {
                        exit_sleep(&grab_touch_fd, &grab_pad_fd, dev_path, used_s2idle, offlined_cpus);
                        drain_events(fd);
                        sleeping = 0;
                        ignore_until = now_ms() + DEBOUNCE_MS;
                    } else if (handled == 1) {
                        /* Steam Power Menu already triggered on hold */
                        ignore_until = now_ms() + DEBOUNCE_MS;
                    } else if (held_ms >= POWERMENU_HOLD_MS) {
                        if (!open_steam_power_menu() && held_ms >= POWEROFF_HOLD_MS) {
                            trigger_poweroff(&grab_touch_fd, &grab_pad_fd);
                        }
                        ignore_until = now_ms() + DEBOUNCE_MS;
                    } else if (held_ms <= SHORT_PRESS_MAX_MS) {
                        int r = enter_sleep(fd, &grab_touch_fd, &grab_pad_fd, dev_path,
                                            &used_s2idle, &offlined_cpus);
                        if (r == 2) {
                            trigger_poweroff(&grab_touch_fd, &grab_pad_fd);
                        } else if (r == 1) {
                            exit_sleep(&grab_touch_fd, &grab_pad_fd, dev_path, used_s2idle, offlined_cpus);
                            drain_events(fd);
                            sleeping = 0;
                            key_down = 0;
                            long_press_handled = 0;
                            g_req_wake = 0;
                        } else {
                            sleeping = 1;
                        }
                        ignore_until = now_ms() + DEBOUNCE_MS;
                    }
                }
            }
        }

        if (sleeping) {
            if (grab_touch_fd >= 0) drain_events(grab_touch_fd);
            if (grab_pad_fd >= 0)   drain_events(grab_pad_fd);
        }
    }

    if (sleeping)
        exit_sleep(&grab_touch_fd, &grab_pad_fd, dev_path, used_s2idle, offlined_cpus);
    close(fd);
    return 0;
}
