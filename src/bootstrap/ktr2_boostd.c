/*
 * ktr2-boostd — TouchBoost, GamepadBoost, Auto Game-Mode & SteamOS TDP/GPU Daemon
 * for Q10 (MT6878 / Dimensity 7300 + Mali-G615 MC2).
 *
 * 1. In Steam UI (no game running): passively monitors /dev/input/event* via
 *    poll(). On any touch/gamepad input, raises clocks within the user's
 *    configured TDP / GPU ceiling for 4s, then restores low-power idle floors
 *    so Mali-G615 power-gates to PowerCount=0 (~2.6 W standby).
 * 2. While any game is running (detected via Steam reaper SteamLaunch AppId=...
 *    or running Windows/Linux game executables):
 *      - Applies the user's SteamOS Quick Access TDP Limit (3W-10W), Manual GPU
 *        Clock (300-1050 MHz), Performance Profile, and CPU Boost settings from
 *        /run/ktr2/perf.conf (reloaded live on SIGUSR1 in < 5 ms).
 *      - Pins game threads to the 4x Cortex-A78 big cores (4-7) at nice -4.
 *      - Offloads background steamwebhelper and Wine daemon helpers to the 4x
 *        Cortex-A55 little cores (0-3) at nice 0.
 *      - Restores steamwebhelper big-core layout and drops back to low-power
 *        idle 4s after exiting back to Steam UI.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_DEVS 24
#define BOOST_HOLD_MS 8000
#define GAME_SCAN_INTERVAL_MS 1500
#define OVERLAY_SCAN_INTERVAL_MS 250
#define RESCAN_INTERVAL_MS 10000

#define PATH_CPU4_GOV "/sys/devices/system/cpu/cpufreq/policy4/scaling_governor"
#define PATH_CPU0_GOV "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor"
#define PATH_CPU4_MIN "/sys/devices/system/cpu/cpufreq/policy4/scaling_min_freq"
#define PATH_CPU4_MAX "/sys/devices/system/cpu/cpufreq/policy4/scaling_max_freq"
#define PATH_CPU0_MIN "/sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq"
#define PATH_CPU0_MAX "/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq"
#define PATH_GPU_FIX  "/proc/gpufreqv2/fix_target_opp_index"
#define PATH_GPU_FLOOR "/sys/kernel/ged/hal/custom_boost_gpu_freq"
#define PATH_GPU_CEIL  "/sys/kernel/ged/hal/custom_upbound_gpu_freq"
#define PATH_GPU_WIN   "/sys/kernel/ged/hal/loading_window_size"
#define PATH_MALI_POWER_POLICY "/sys/devices/platform/soc/13000000.mali/power_policy"
#define PATH_DDR_OPP "/sys/devices/platform/soc/1c00f000.dvfsrc/helio-dvfsrc/dvfsrc_req_ddr_opp"
#define PATH_CPU_DMA_LATENCY "/dev/cpu_dma_latency"
#define PATH_SCHED_EAS "/proc/sys/kernel/sched_energy_aware"
#define PATH_GAME_ACTIVE "/run/ktr2/game.active"
#define PATH_UI_ACTIVE "/run/ktr2/ui.active"
#define PATH_SLEEPING "/run/ktr2/sleeping"
#define PATH_PERF_CONF "/run/ktr2/perf.conf"

#define IDLE_CPU4_MIN "1000000"
#define IDLE_CPU0_MIN "450000"
#define IDLE_GPU_FLOOR "35"

/* Q10 Mali-G615 MC2 OPP table (index 0..34, in MHz) */
static const int k_gpu_opp_mhz[35] = {
    1047, 1024, 1001, 978, 956, 933, 910, 888, 865, 842,
    820,  797,  775,  753, 731, 709, 686, 664, 642, 620,
    598,  575,  553,  531, 508, 485, 462, 439, 416, 393,
    370,  349,  328,  307, 286
};

struct user_perf_cfg {
    int tdp_watts;       /* 3..10 (10 = uncapped) */
    int gpu_manual;      /* 0 = auto, 1 = manual */
    int gpu_mhz;         /* 286..1050 */
    int cpu_boost;       /* 0 or 1 */
    char profile[24];    /* power-saver / balanced / performance */
    char cpu_gov[24];    /* powersave / schedutil / performance */
};

static struct user_perf_cfg g_cfg = {
    .tdp_watts = 10,
    .gpu_manual = 0,
    .gpu_mhz = 1050,
    .cpu_boost = 1,
    .profile = "performance",
    .cpu_gov = "schedutil"
};

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_reload_cfg = 0;
static int g_dma_lat_fd = -1;

static void on_sig(int s) { (void)s; g_stop = 1; }
static void on_usr1(int s) { (void)s; g_reload_cfg = 1; }

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void write_sysfs(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    ssize_t len = (ssize_t)strlen(val);
    (void)write(fd, val, (size_t)len);
    close(fd);
}

static void write_sysfs_int(const char *path, int val) {
    char buf[24];
    snprintf(buf, sizeof(buf), "%d", val);
    write_sysfs(path, buf);
}

static int mhz_to_closest_opp(int mhz) {
    int best_idx = 0;
    int best_diff = 999999;
    for (int i = 0; i < 35; i++) {
        int d = abs(k_gpu_opp_mhz[i] - mhz);
        if (d < best_diff) {
            best_diff = d;
            best_idx = i;
        }
    }
    return best_idx;
}

static void load_user_perf_cfg(void) {
    FILE *fp = fopen(PATH_PERF_CONF, "r");
    if (!fp)
        return;
    char line[128];
    while (fgets(line, sizeof(line), fp)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = line, *v = eq + 1;
        size_t l = strlen(v);
        while (l > 0 && (v[l - 1] == '\n' || v[l - 1] == '\r')) v[--l] = '\0';
        if (strcmp(k, "tdp_watts") == 0) {
            int w = atoi(v);
            if (w >= 3 && w <= 10) g_cfg.tdp_watts = w;
        } else if (strcmp(k, "gpu_level") == 0) {
            g_cfg.gpu_manual = (strcmp(v, "manual") == 0) ? 1 : 0;
        } else if (strcmp(k, "gpu_mhz") == 0) {
            int m = atoi(v);
            if (m >= 286 && m <= 1050) g_cfg.gpu_mhz = m;
        } else if (strcmp(k, "cpu_boost") == 0) {
            g_cfg.cpu_boost = atoi(v) ? 1 : 0;
        } else if (strcmp(k, "perf_profile") == 0) {
            snprintf(g_cfg.profile, sizeof(g_cfg.profile), "%s", v);
        } else if (strcmp(k, "cpu_gov") == 0) {
            snprintf(g_cfg.cpu_gov, sizeof(g_cfg.cpu_gov), "%s", v);
        }
    }
    fclose(fp);
}

static void compute_tdp_caps(int *a78_max_khz, int *a55_max_khz, int *gpu_ceil_opp, int *full_ddr, int *full_perf_gov) {
    int w = g_cfg.tdp_watts;
    if (strcmp(g_cfg.profile, "power-saver") == 0 && w > 5)
        w = 5;
    else if (strcmp(g_cfg.profile, "balanced") == 0 && w > 7)
        w = 7;

    switch (w) {
        case 3:  *a78_max_khz = 1100000; *a55_max_khz = 1200000; *gpu_ceil_opp = 28; *full_ddr = 0; *full_perf_gov = 0; break;
        case 4:  *a78_max_khz = 1400000; *a55_max_khz = 1500000; *gpu_ceil_opp = 22; *full_ddr = 0; *full_perf_gov = 0; break;
        case 5:  *a78_max_khz = 1700000; *a55_max_khz = 1700000; *gpu_ceil_opp = 15; *full_ddr = 0; *full_perf_gov = 0; break;
        case 6:  *a78_max_khz = 2000000; *a55_max_khz = 1900000; *gpu_ceil_opp = 10; *full_ddr = 0; *full_perf_gov = 0; break;
        case 7:  *a78_max_khz = 2200000; *a55_max_khz = 2000000; *gpu_ceil_opp = 6;  *full_ddr = 1; *full_perf_gov = 0; break;
        case 8:  *a78_max_khz = 2400000; *a55_max_khz = 2000000; *gpu_ceil_opp = 3;  *full_ddr = 1; *full_perf_gov = 1; break;
        default: *a78_max_khz = 2500000; *a55_max_khz = 2000000; *gpu_ceil_opp = 0;  *full_ddr = 1; *full_perf_gov = 1; break;
    }
    if (!g_cfg.cpu_boost && *a78_max_khz > 1800000)
        *a78_max_khz = 1800000;
}

static void set_flag_file(const char *path, int active) {
    if (active) {
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) {
            (void)write(fd, "1\n", 2);
            close(fd);
        }
    } else {
        unlink(path);
    }
}

static void set_game_active_flag(int active) {
    set_flag_file(PATH_GAME_ACTIVE, active);
}

static void set_ui_active_flag(int active) {
    set_flag_file(PATH_UI_ACTIVE, active);
}

/* Lightweight dlopen-based X11 :0 focus reader so ktr2-boostd detects when
 * the user opens Steam Main Menu (S4) or Quick Access Menu (S3) over a running
 * game and immediately promotes steamwebhelper back to A78 big cores 4-7. */
typedef void *(*x11_open_fn)(const char *);
typedef int (*x11_close_fn)(void *);
typedef unsigned long (*x11_root_fn)(void *);
typedef unsigned long (*x11_intern_fn)(void *, const char *, int);
typedef int (*x11_getprop_fn)(void *, unsigned long, unsigned long, long, long,
                              int, unsigned long, unsigned long *, int *,
                              unsigned long *, unsigned long *, unsigned char **);
typedef int (*x11_free_fn)(void *);
typedef int (*x11_ioerr_cb)(void *);
typedef x11_ioerr_cb (*x11_setioerr_fn)(x11_ioerr_cb);
typedef int (*x11_err_cb)(void *, void *);
typedef x11_err_cb (*x11_seterr_fn)(x11_err_cb);

static void *g_x11_lib = NULL;
static int g_x11_init_tried = 0;
static x11_open_fn pXOpenDisplay = NULL;
static x11_close_fn pXCloseDisplay = NULL;
static x11_root_fn pXDefaultRootWindow = NULL;
static x11_intern_fn pXInternAtom = NULL;
static x11_getprop_fn pXGetWindowProperty = NULL;
static x11_free_fn pXFree = NULL;
static x11_setioerr_fn pXSetIOErrorHandler = NULL;
static x11_seterr_fn pXSetErrorHandler = NULL;

static void *g_x11_dpy = NULL;
static unsigned long g_x11_root = 0;
static unsigned long g_x11_atom_focused = 0;
static ino_t g_x11_sock_ino = 0;
static sigjmp_buf g_x11_jmp;
static volatile sig_atomic_t g_x11_in_call = 0;

static int x11_io_error_handler(void *dpy) {
    (void)dpy;
    g_x11_dpy = NULL;
    g_x11_atom_focused = 0;
    if (g_x11_in_call)
        siglongjmp(g_x11_jmp, 1);
    return 0;
}

static int x11_error_handler(void *dpy, void *ev) {
    (void)dpy;
    (void)ev;
    return 0;
}

static void x11_disconnect(void) {
    if (g_x11_dpy && pXCloseDisplay) {
        g_x11_in_call = 1;
        if (sigsetjmp(g_x11_jmp, 1) == 0)
            pXCloseDisplay(g_x11_dpy);
        g_x11_in_call = 0;
    }
    g_x11_dpy = NULL;
    g_x11_atom_focused = 0;
    g_x11_sock_ino = 0;
}

/* Returns 1 if Steam UI / overlay (AppID 769) is focused on :0,
 * 0 if a game is focused, or -1 if X11 :0 cannot be queried. */
static int query_steam_ui_focused(void) {
    struct stat st;
    if (stat("/tmp/.X11-unix/X0", &st) != 0) {
        if (g_x11_dpy)
            x11_disconnect();
        return -1;
    }
    if (g_x11_dpy && st.st_ino != g_x11_sock_ino) {
        x11_disconnect();
    }

    if (!g_x11_init_tried) {
        g_x11_init_tried = 1;
        g_x11_lib = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
        if (g_x11_lib) {
            pXOpenDisplay = (x11_open_fn)dlsym(g_x11_lib, "XOpenDisplay");
            pXCloseDisplay = (x11_close_fn)dlsym(g_x11_lib, "XCloseDisplay");
            pXDefaultRootWindow = (x11_root_fn)dlsym(g_x11_lib, "XDefaultRootWindow");
            pXInternAtom = (x11_intern_fn)dlsym(g_x11_lib, "XInternAtom");
            pXGetWindowProperty = (x11_getprop_fn)dlsym(g_x11_lib, "XGetWindowProperty");
            pXFree = (x11_free_fn)dlsym(g_x11_lib, "XFree");
            pXSetIOErrorHandler = (x11_setioerr_fn)dlsym(g_x11_lib, "XSetIOErrorHandler");
            pXSetErrorHandler = (x11_seterr_fn)dlsym(g_x11_lib, "XSetErrorHandler");
            if (pXSetIOErrorHandler) pXSetIOErrorHandler(x11_io_error_handler);
            if (pXSetErrorHandler) pXSetErrorHandler(x11_error_handler);
        }
    }
    if (!pXOpenDisplay || !pXDefaultRootWindow || !pXInternAtom || !pXGetWindowProperty || !pXFree)
        return -1;

    if (!g_x11_dpy) {
        if (seteuid(1000) == 0) {
            g_x11_dpy = pXOpenDisplay(":0");
            (void)seteuid(0);
        }
        if (!g_x11_dpy)
            return -1;
        g_x11_sock_ino = st.st_ino;
        g_x11_root = pXDefaultRootWindow(g_x11_dpy);
        g_x11_atom_focused = 0;
    }

    int result = -1;
    g_x11_in_call = 1;
    if (sigsetjmp(g_x11_jmp, 1) == 0) {
        if (!g_x11_atom_focused)
            g_x11_atom_focused = pXInternAtom(g_x11_dpy, "GAMESCOPE_FOCUSED_APP", 1);
        if (g_x11_atom_focused) {
            unsigned long actual_type = 0, nitems = 0, bytes_after = 0;
            int actual_fmt = 0;
            unsigned char *prop = NULL;
            if (pXGetWindowProperty(g_x11_dpy, g_x11_root, g_x11_atom_focused,
                                    0, 4, 0, 0, &actual_type, &actual_fmt,
                                    &nitems, &bytes_after, &prop) == 0 && prop) {
                if (actual_fmt == 32 && nitems > 0) {
                    unsigned long appid = *(unsigned long *)prop;
                    result = (appid == 769UL || appid == 0UL) ? 1 : 0;
                }
                pXFree(prop);
            }
        }
    } else {
        result = -1;
    }
    g_x11_in_call = 0;
    return result;
}

static void apply_boost(int active) {
    int a78_max = 2500000, a55_max = 2000000, gpu_ceil = 0, full_ddr = 1, full_perf_gov = 1;
    compute_tdp_caps(&a78_max, &a55_max, &gpu_ceil, &full_ddr, &full_perf_gov);

    if (active) {
        write_sysfs_int(PATH_CPU4_MAX, a78_max);
        write_sysfs_int(PATH_CPU0_MAX, a55_max);
        write_sysfs(PATH_CPU4_MIN, (a78_max < 1000000) ? "400000" : IDLE_CPU4_MIN);
        write_sysfs(PATH_CPU0_MIN, IDLE_CPU0_MIN);

        if (full_perf_gov) {
            write_sysfs(PATH_CPU4_GOV, "performance");
            write_sysfs(PATH_CPU0_GOV, "performance");
            write_sysfs(PATH_SCHED_EAS, "0");
        } else {
            write_sysfs(PATH_CPU4_GOV, "schedutil");
            write_sysfs(PATH_CPU0_GOV, "schedutil");
            write_sysfs(PATH_SCHED_EAS, (g_cfg.tdp_watts <= 5) ? "1" : "0");
        }

        if (g_cfg.gpu_manual) {
            int opp = mhz_to_closest_opp(g_cfg.gpu_mhz);
            write_sysfs_int(PATH_GPU_CEIL, opp);
            write_sysfs_int(PATH_GPU_FLOOR, opp);
            write_sysfs_int(PATH_GPU_FIX, opp);
            write_sysfs(PATH_MALI_POWER_POLICY, "always_on");
        } else if (gpu_ceil == 0) {
            write_sysfs(PATH_GPU_CEIL, "0");
            write_sysfs(PATH_GPU_FIX, "0");
            write_sysfs(PATH_MALI_POWER_POLICY, "always_on");
        } else {
            write_sysfs(PATH_GPU_FIX, "-1");
            write_sysfs_int(PATH_GPU_CEIL, gpu_ceil);
            write_sysfs(PATH_GPU_FLOOR, IDLE_GPU_FLOOR);
            write_sysfs(PATH_MALI_POWER_POLICY, "coarse_demand");
        }

        write_sysfs(PATH_DDR_OPP, full_ddr ? "0" : "255");

        if (full_ddr) {
            if (g_dma_lat_fd < 0) {
                int fd = open(PATH_CPU_DMA_LATENCY, O_RDWR | O_CLOEXEC);
                if (fd >= 0) {
                    int32_t lat_us = 50;
                    if (write(fd, &lat_us, sizeof(lat_us)) == (ssize_t)sizeof(lat_us))
                        g_dma_lat_fd = fd;
                    else
                        close(fd);
                }
            }
        } else if (g_dma_lat_fd >= 0) {
            close(g_dma_lat_fd);
            g_dma_lat_fd = -1;
        }
    } else {
        if (g_dma_lat_fd >= 0) {
            close(g_dma_lat_fd);
            g_dma_lat_fd = -1;
        }
        write_sysfs(PATH_DDR_OPP, "255");
        write_sysfs(PATH_MALI_POWER_POLICY, "coarse_demand");
        write_sysfs(PATH_GPU_FIX, "-1");
        write_sysfs_int(PATH_GPU_CEIL, g_cfg.gpu_manual ? mhz_to_closest_opp(g_cfg.gpu_mhz) : gpu_ceil);
        write_sysfs(PATH_GPU_FLOOR, IDLE_GPU_FLOOR);
        write_sysfs(PATH_SCHED_EAS, "1");
        write_sysfs(PATH_CPU4_GOV, "schedutil");
        write_sysfs(PATH_CPU0_GOV, "schedutil");
        write_sysfs_int(PATH_CPU4_MAX, a78_max);
        write_sysfs_int(PATH_CPU0_MAX, a55_max);
        write_sysfs(PATH_CPU4_MIN, IDLE_CPU4_MIN);
        write_sysfs(PATH_CPU0_MIN, IDLE_CPU0_MIN);
    }
}

static int read_small_file(const char *path, char *buf, size_t cap, int nul_to_space) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n <= 0)
        return -1;
    if (nul_to_space) {
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == '\0')
                buf[i] = ' ';
        }
    }
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
        buf[--n] = '\0';
    return (int)n;
}

static int is_wine_helper_exe(const char *comm) {
    static const char *const helpers[] = {
        "winedevice.exe", "services.exe", "plugplay.exe", "svchost.exe",
        "rpcss.exe", "explorer.exe", "conhost.exe", "tabtip.exe",
        "steam.exe", "start.exe", "wineboot.exe", "rundll32.exe",
        "notepad.exe", "winecfg.exe", "mscorsvw.exe", "crashhandler.ex",
        "xalia.exe",
        NULL
    };
    for (int i = 0; helpers[i]; i++) {
        if (strcasecmp(comm, helpers[i]) == 0)
            return 1;
    }
    return 0;
}

static int is_launcher_helper_comm(const char *comm) {
    static const char *const helpers[] = {
        "sh", "bash", "dash", "busybox", "python", "python3",
        "reaper", "steam", "steamwebhelper", "wineserver",
        "wine", "wine64", "proton", "proton-direct",
        "pw-audio-namesp", "steam-launch-wr", "gamescope-wl",
        "Xwayland", "mangoapp", "mangoapp.bin", "weston",
        "ktr2-steamos-ma",
        NULL
    };
    for (int i = 0; helpers[i]; i++) {
        if (strcmp(comm, helpers[i]) == 0)
            return 1;
    }
    return 0;
}

static int ends_with_ci(const char *s, const char *suffix) {
    size_t ls = strlen(s), lsu = strlen(suffix);
    if (ls < lsu)
        return 0;
    return strcasecmp(s + ls - lsu, suffix) == 0;
}

static void pin_process_range(pid_t pid, int c_lo, int c_hi, int want_nice, int set_nice) {
    cpu_set_t want;
    CPU_ZERO(&want);
    for (int c = c_lo; c <= c_hi; c++)
        CPU_SET(c, &want);

    char tpath[64];
    snprintf(tpath, sizeof(tpath), "/proc/%d/task", (int)pid);
    DIR *td = opendir(tpath);
    if (!td)
        return;

    struct dirent *te;
    while ((te = readdir(td)) != NULL) {
        if (!isdigit((unsigned char)te->d_name[0]))
            continue;
        pid_t tid = (pid_t)atoi(te->d_name);
        if (tid <= 0)
            continue;
        cpu_set_t cur;
        CPU_ZERO(&cur);
        if (sched_getaffinity(tid, sizeof(cur), &cur) != 0 || !CPU_EQUAL(&cur, &want))
            (void)sched_setaffinity(tid, sizeof(want), &want);
        if (set_nice) {
            errno = 0;
            int cur_nice = getpriority(PRIO_PROCESS, (id_t)tid);
            if (errno == 0 && cur_nice != want_nice)
                (void)setpriority(PRIO_PROCESS, (id_t)tid, want_nice);
        }
    }
    closedir(td);
}

static void adjust_steamwebhelper_for_mode(int game_mode) {
    DIR *d = opendir("/proc");
    if (!d)
        return;
    struct dirent *ent;
    char path[96], comm[64], cmdline[512];

    while ((ent = readdir(d)) != NULL) {
        if (!isdigit((unsigned char)ent->d_name[0]))
            continue;
        pid_t pid = (pid_t)atoi(ent->d_name);
        if (pid <= 1)
            continue;
        snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
        if (read_small_file(path, comm, sizeof(comm), 0) <= 0)
            continue;
        if (strcmp(comm, "steamwebhelper") != 0)
            continue;

        if (game_mode) {
            pin_process_range(pid, 0, 3, 0, 1);
            continue;
        }

        snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)pid);
        if (read_small_file(path, cmdline, sizeof(cmdline), 1) > 0 &&
            (strstr(cmdline, "network.mojom") != NULL ||
             strstr(cmdline, "audio.mojom") != NULL ||
             strstr(cmdline, "storage.mojom") != NULL)) {
            pin_process_range(pid, 0, 3, 0, 1);
            continue;
        }

        int is_renderer = 0, is_gpu = 0;
        snprintf(path, sizeof(path), "/proc/%d/task", (int)pid);
        DIR *td = opendir(path);
        if (td) {
            struct dirent *te;
            while ((te = readdir(td)) != NULL) {
                if (!isdigit((unsigned char)te->d_name[0]))
                    continue;
                char tcpath[128], tcomm[64];
                snprintf(tcpath, sizeof(tcpath), "/proc/%d/task/%s/comm", (int)pid, te->d_name);
                if (read_small_file(tcpath, tcomm, sizeof(tcomm), 0) <= 0)
                    continue;
                if (strcmp(tcomm, "Compositor") == 0)
                    is_renderer = 1;
                else if (strncmp(tcomm, "VizCompositorTh", 15) == 0)
                    is_gpu = 1;
            }
            closedir(td);
        }
        /* Spread Steam UI (Renderer, GPU, Browser/GL Composer) across all 4 A78
         * big cores 4-7 so multi-threaded raster/V8/GL never saturates a single
         * core; weston (RT 12) and gamescope-wl (RT 10) preempt immediately. */
        if (is_renderer || is_gpu)
            pin_process_range(pid, 4, 7, -6, 1);
        else
            pin_process_range(pid, 4, 7, -4, 1);
    }
    closedir(d);
}

static int scan_active_games(int ui_focused) {
    DIR *d = opendir("/proc");
    if (!d)
        return 0;

    int game_active = 0;
    struct dirent *ent;
    char path[96];
    char comm[64];
    char cmdline[512];

    while ((ent = readdir(d)) != NULL) {
        if (!isdigit((unsigned char)ent->d_name[0]))
            continue;
        pid_t pid = (pid_t)atoi(ent->d_name);
        if (pid <= 1)
            continue;

        snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
        if (read_small_file(path, comm, sizeof(comm), 0) <= 0)
            continue;

        if (strcmp(comm, "reaper") == 0) {
            snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)pid);
            if (read_small_file(path, cmdline, sizeof(cmdline), 1) > 0) {
                char *aid = strstr(cmdline, "AppId=");
                if (aid && strstr(cmdline, "SteamLaunch") != NULL) {
                    unsigned long appid = strtoul(aid + 6, NULL, 10);
                    if (appid != 0 && appid != 769)
                        game_active = 1;
                }
            }
            continue;
        }

        if (ends_with_ci(comm, ".exe")) {
            if (!is_wine_helper_exe(comm)) {
                game_active = 1;
                pin_process_range(pid, 4, 7, -4, 1);
            } else {
                pin_process_range(pid, 0, 3, 0, 0);
            }
            continue;
        }

        if (strcmp(comm, "FEXInterpreter") == 0) {
            game_active = 1;
            pin_process_range(pid, 4, 7, -4, 1);
            continue;
        }

        if (!is_launcher_helper_comm(comm)) {
            snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)pid);
            if (read_small_file(path, cmdline, sizeof(cmdline), 1) > 0 &&
                strstr(cmdline, "/steamapps/common/") != NULL &&
                strstr(cmdline, "/Proton") == NULL) {
                game_active = 1;
                pin_process_range(pid, 4, 7, -4, 1);
            }
        }
    }

    closedir(d);
    if (game_active)
        adjust_steamwebhelper_for_mode(ui_focused ? 0 : 1);
    return game_active;
}

struct dev_entry {
    int fd;
    char name[32];
};

static int open_input_devs(struct dev_entry *devs, int max_devs) {
    int count = 0;
    DIR *d = opendir("/dev/input");
    if (!d)
        return 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && count < max_devs) {
        if (strncmp(ent->d_name, "event", 5) != 0)
            continue;
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        devs[count].fd = fd;
        snprintf(devs[count].name, sizeof(devs[count].name), "%s", ent->d_name);
        count++;
    }
    closedir(d);
    return count;
}

static void close_input_devs(struct dev_entry *devs, int count) {
    for (int i = 0; i < count; i++) {
        if (devs[i].fd >= 0) {
            close(devs[i].fd);
            devs[i].fd = -1;
        }
    }
}

int main(void) {
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    signal(SIGUSR1, on_usr1);
    signal(SIGPIPE, SIG_IGN);

    load_user_perf_cfg();
    set_game_active_flag(0);
    set_ui_active_flag(0);
    write_sysfs(PATH_GPU_WIN, "2");
    apply_boost(0);

    struct dev_entry devs[MAX_DEVS];
    for (int i = 0; i < MAX_DEVS; i++)
        devs[i].fd = -1;
    int ndevs = open_input_devs(devs, MAX_DEVS);
    fprintf(stderr, "ktr2-boostd: monitoring %d input devices (tdp=%dW, gpu=%s@%dMHz)\n",
            ndevs, g_cfg.tdp_watts, g_cfg.gpu_manual ? "manual" : "auto", g_cfg.gpu_mhz);
    fflush(stderr);

    int boosted = 0;
    int game_active = 0;
    int ui_focused = 0;
    uint64_t boost_until = 0;
    uint64_t last_rescan = now_ms();
    uint64_t last_game_scan = 0;
    uint64_t last_overlay_scan = 0;
    struct input_event evs[32];

    while (!g_stop) {
        uint64_t t = now_ms();
        int sys_sleeping = (access(PATH_SLEEPING, F_OK) == 0);

        if (g_reload_cfg) {
            g_reload_cfg = 0;
            load_user_perf_cfg();
            if (!sys_sleeping) {
                apply_boost(boosted);
            }
            fprintf(stderr, "ktr2-boostd: reloaded perf.conf (tdp=%dW, gpu=%s@%dMHz, profile=%s, boost=%d)\n",
                    g_cfg.tdp_watts, g_cfg.gpu_manual ? "manual" : "auto",
                    g_cfg.gpu_mhz, g_cfg.profile, g_cfg.cpu_boost);
            fflush(stderr);
        }

        if (!sys_sleeping && game_active && (t - last_overlay_scan) >= OVERLAY_SCAN_INTERVAL_MS) {
            int focused = query_steam_ui_focused();
            last_overlay_scan = t;
            if (focused >= 0 && focused != ui_focused) {
                ui_focused = focused;
                set_ui_active_flag(ui_focused);
                adjust_steamwebhelper_for_mode(ui_focused ? 0 : 1);
                fprintf(stderr, "ktr2-boostd: in-game overlay %s -> steamwebhelper on %s\n",
                        ui_focused ? "focused" : "closed",
                        ui_focused ? "A78 4-7" : "A55 0-3");
                fflush(stderr);
            }
        }

        if (!sys_sleeping && (t - last_game_scan) >= GAME_SCAN_INTERVAL_MS) {
            int prev_game = game_active;
            int focused = query_steam_ui_focused();
            if (focused >= 0)
                ui_focused = focused;
            game_active = scan_active_games(ui_focused);
            last_game_scan = t;
            last_overlay_scan = t;
            if (game_active && !prev_game) {
                set_game_active_flag(1);
                set_ui_active_flag(ui_focused);
                fprintf(stderr, "ktr2-boostd: game active -> applying active TDP/GPU profile + A78 4-7 (ui_focused=%d)\n", ui_focused);
                fflush(stderr);
            } else if (!game_active && prev_game) {
                set_game_active_flag(0);
                set_ui_active_flag(0);
                ui_focused = 0;
                adjust_steamwebhelper_for_mode(0);
                fprintf(stderr, "ktr2-boostd: game exited -> restored UI big cores & %dms idle decay\n", BOOST_HOLD_MS);
                fflush(stderr);
                boost_until = t + BOOST_HOLD_MS;
            }
        }

        int want_boost = (!sys_sleeping) && (game_active || (t < boost_until));
        if (want_boost && !boosted) {
            apply_boost(1);
            boosted = 1;
        } else if (!want_boost && boosted) {
            if (!sys_sleeping)
                apply_boost(0);
            else if (g_dma_lat_fd >= 0) {
                close(g_dma_lat_fd);
                g_dma_lat_fd = -1;
            }
            boosted = 0;
        }

        struct pollfd pfds[MAX_DEVS];
        for (int i = 0; i < ndevs; i++) {
            pfds[i].fd = devs[i].fd;
            pfds[i].events = POLLIN;
            pfds[i].revents = 0;
        }

        int timeout_ms = game_active ? OVERLAY_SCAN_INTERVAL_MS : GAME_SCAN_INTERVAL_MS;
        if (boosted && !game_active && t < boost_until) {
            uint64_t rem = boost_until - t;
            if ((int)rem < timeout_ms)
                timeout_ms = (rem > 500) ? 500 : (int)rem;
        }

        int rc = (ndevs > 0) ? poll(pfds, (nfds_t)ndevs, timeout_ms) : (usleep(500000), 0);
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        int got_input = 0;
        int need_rescan = 0;
        for (int i = 0; i < ndevs; i++) {
            if (pfds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                need_rescan = 1;
                continue;
            }
            if (!(pfds[i].revents & POLLIN))
                continue;
            for (;;) {
                ssize_t n = read(devs[i].fd, evs, sizeof(evs));
                if (n <= 0) {
                    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                        need_rescan = 1;
                    break;
                }
                size_t cnt = (size_t)n / sizeof(struct input_event);
                for (size_t k = 0; k < cnt; k++) {
                    if (evs[k].type == EV_KEY || evs[k].type == EV_ABS || evs[k].type == EV_REL)
                        got_input = 1;
                }
            }
        }

        t = now_ms();
        if (access(PATH_SLEEPING, F_OK) == 0) {
            if (g_dma_lat_fd >= 0) {
                close(g_dma_lat_fd);
                g_dma_lat_fd = -1;
            }
            boosted = 0;
            boost_until = 0;
        } else if (got_input) {
            if (!boosted) {
                apply_boost(1);
                boosted = 1;
            }
            boost_until = t + BOOST_HOLD_MS;
            if (game_active && (t - last_overlay_scan) >= 80) {
                int focused = query_steam_ui_focused();
                last_overlay_scan = t;
                if (focused >= 0 && focused != ui_focused) {
                    ui_focused = focused;
                    set_ui_active_flag(ui_focused);
                    adjust_steamwebhelper_for_mode(ui_focused ? 0 : 1);
                }
            }
        } else if (boosted && !game_active && t >= boost_until) {
            apply_boost(0);
            boosted = 0;
        }

        if (need_rescan || (!boosted && (t - last_rescan) >= RESCAN_INTERVAL_MS)) {
            close_input_devs(devs, ndevs);
            ndevs = open_input_devs(devs, MAX_DEVS);
            last_rescan = t;
        }
    }

    x11_disconnect();
    set_game_active_flag(0);
    set_ui_active_flag(0);
    apply_boost(0);
    close_input_devs(devs, ndevs);
    return 0;
}
