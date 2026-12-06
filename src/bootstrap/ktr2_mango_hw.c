/*
 * ktr2_mango_hw.c — LD_PRELOAD virtual sysfs telemetry bridge for MangoApp on Q10
 * (MediaTek MT6878 / Dimensity 7300 + ARM Mali-G615 MC2).
 *
 * Debian arm64 MangoHud / mangoapp v0.7.1 only reads amdgpu/i915/msm DRM sysfs,
 * x86/AMD hwmon (k10temp/coretemp), powercap RAPL, and /sys/class/power_supply/BAT*.
 * Q10's Android 14 GKI 6.1 kernel exposes real hardware telemetry via:
 *   - GPU load & clock: /proc/mtk_mali/gpu_utilization, /sys/kernel/ged/hal/*
 *   - GPU OPP power:    /proc/gpufreqv2/gpu_working_opp_table, gpufreq_status
 *   - GPU memory:       /proc/mtk_mali/gpu_memory (4 KiB pages)
 *   - DDR clock:        /sys/devices/platform/soc/1c00f000.dvfsrc/helio-dvfsrc/dvfsrc_dump
 *   - GPU/CPU temps:    /sys/class/thermal/thermal_zone* (gpu, cpu-big-core*, soc_max)
 *   - Battery / power:  /sys/class/power_supply/battery/*
 *   - Fan PWM:          /sys/class/fan/fan_ctrl
 *
 * This lightweight library mirrors live Q10 hardware telemetry into a private
 * tmpfs tree ($XDG_RUNTIME_DIR/mango-sysfs) refreshed every 500 ms and redirects
 * only mangoapp.bin's lookups under /sys/class/{drm,hwmon,powercap,power_supply}.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

static __thread int g_in_hook = 0;

static char g_root[PATH_MAX];
static int g_initialized = 0;
static pthread_mutex_t g_init_mu = PTHREAD_MUTEX_INITIALIZER;

/* Real libc pointers */
static int (*real_open)(const char *, int, ...) = NULL;
static int (*real_open64)(const char *, int, ...) = NULL;
static int (*real_openat)(int, const char *, int, ...) = NULL;
static int (*real_openat64)(int, const char *, int, ...) = NULL;
static FILE *(*real_fopen)(const char *, const char *) = NULL;
static FILE *(*real_fopen64)(const char *, const char *) = NULL;
static DIR *(*real_opendir)(const char *) = NULL;
static int (*real_stat)(const char *, struct stat *) = NULL;
static int (*real_stat64)(const char *, struct stat64 *) = NULL;
static int (*real_lstat)(const char *, struct stat *) = NULL;
static int (*real_lstat64)(const char *, struct stat64 *) = NULL;
static int (*real_fstatat)(int, const char *, struct stat *, int) = NULL;
static int (*real_fstatat64)(int, const char *, struct stat64 *, int) = NULL;
static int (*real_access)(const char *, int) = NULL;
static ssize_t (*real_readlink)(const char *, char *, size_t) = NULL;
static char *(*real_realpath)(const char *, char *) = NULL;
typedef void (*ktr2_glproc_t)(void);
typedef int (*ktr2_query_renderer_int_fn)(int attribute, unsigned int *value);
typedef void (*ktr2_glfwSwapBuffers_fn)(void *window);
typedef void (*ktr2_glClear_fn)(unsigned int mask);
typedef void (*ktr2_glDrawElements_fn)(unsigned int mode, int count, unsigned int type, const void *indices);
typedef void (*ktr2_glDrawElementsBaseVertex_fn)(unsigned int mode, int count, unsigned int type, const void *indices, int basevertex);
static ktr2_glproc_t (*real_glfwGetProcAddress)(const char *) = NULL;
static ktr2_glproc_t (*real_glXGetProcAddress)(const unsigned char *) = NULL;
static ktr2_glproc_t (*real_glXGetProcAddressARB)(const unsigned char *) = NULL;
static ktr2_query_renderer_int_fn real_query_renderer_int = NULL;
static ktr2_glfwSwapBuffers_fn real_glfwSwapBuffers = NULL;
static ktr2_glClear_fn real_glClear = NULL;
static ktr2_glDrawElements_fn real_glDrawElements = NULL;
static ktr2_glDrawElementsBaseVertex_fn real_glDrawElementsBaseVertex = NULL;

/* Idle-suppress & pacing state for mangoapp.bin */
static volatile int g_mango_cfg_hidden = 0;
static volatile int g_mango_idle_sleeping = 0;
static int g_mango_hidden_frames = 0;
static int g_mango_frame_draws = 0;
static uint64_t g_mango_last_swap_ms = 0;
static time_t g_mango_cfg_mtime = 0;
static off_t g_mango_cfg_size = -1;
static uint64_t g_mango_cfg_check_ms = 0;

/* Cached hardware discovery */
static int g_gpu_tz = -1;
static int g_cpu_tzs[16];
static int g_cpu_tz_count = 0;
static int g_soc_max_tz = -1;
static long long g_last_valid_gpu_temp = 40000;
static unsigned int g_opp_freq_khz[64];
static unsigned int g_opp_power_mw[64];
static int g_opp_count = 0;
static uint64_t g_vram_total_bytes = 4ULL * 1024ULL * 1024ULL * 1024ULL;

/* CPU stat & RAPL energy accumulator */
static uint64_t g_prev_idle[8];
static uint64_t g_prev_total[8];
static int g_prev_cpu_valid = 0;
static uint64_t g_energy_uj = 0;
static uint64_t g_last_sample_ms = 0;

static void resolve_reals(void) {
    if (!real_open)      real_open      = dlsym(RTLD_NEXT, "open");
    if (!real_open64)    real_open64    = dlsym(RTLD_NEXT, "open64");
    if (!real_openat)    real_openat    = dlsym(RTLD_NEXT, "openat");
    if (!real_openat64)  real_openat64  = dlsym(RTLD_NEXT, "openat64");
    if (!real_fopen)     real_fopen     = dlsym(RTLD_NEXT, "fopen");
    if (!real_fopen64)   real_fopen64   = dlsym(RTLD_NEXT, "fopen64");
    if (!real_opendir)   real_opendir   = dlsym(RTLD_NEXT, "opendir");
    if (!real_stat)      real_stat      = dlsym(RTLD_NEXT, "stat");
    if (!real_stat64)    real_stat64    = dlsym(RTLD_NEXT, "stat64");
    if (!real_lstat)     real_lstat     = dlsym(RTLD_NEXT, "lstat");
    if (!real_lstat64)   real_lstat64   = dlsym(RTLD_NEXT, "lstat64");
    if (!real_fstatat)   real_fstatat   = dlsym(RTLD_NEXT, "fstatat");
    if (!real_fstatat64) real_fstatat64 = dlsym(RTLD_NEXT, "fstatat64");
    if (!real_access)    real_access    = dlsym(RTLD_NEXT, "access");
    if (!real_readlink)  real_readlink  = dlsym(RTLD_NEXT, "readlink");
    if (!real_realpath)  real_realpath  = dlsym(RTLD_NEXT, "realpath");
    if (!real_glfwGetProcAddress)   real_glfwGetProcAddress   = dlsym(RTLD_NEXT, "glfwGetProcAddress");
    if (!real_glXGetProcAddress)    real_glXGetProcAddress    = dlsym(RTLD_NEXT, "glXGetProcAddress");
    if (!real_glXGetProcAddressARB) real_glXGetProcAddressARB = dlsym(RTLD_NEXT, "glXGetProcAddressARB");
    if (!real_glfwSwapBuffers)      real_glfwSwapBuffers      = dlsym(RTLD_NEXT, "glfwSwapBuffers");
    if (!real_glClear)              real_glClear              = dlsym(RTLD_NEXT, "glClear");
    if (!real_glDrawElements)       real_glDrawElements       = dlsym(RTLD_NEXT, "glDrawElements");
    if (!real_glDrawElementsBaseVertex) real_glDrawElementsBaseVertex = dlsym(RTLD_NEXT, "glDrawElementsBaseVertex");
}

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static int check_mango_config_hidden(void) {
    uint64_t now = mono_ms();
    if (g_mango_cfg_check_ms != 0 && (now - g_mango_cfg_check_ms) < 50)
        return g_mango_cfg_hidden;
    g_mango_cfg_check_ms = now;

    const char *cfg = getenv("MANGOHUD_CONFIGFILE");
    if (!cfg || !cfg[0]) {
        g_mango_cfg_hidden = 0;
        return 0;
    }
    struct stat st;
    if (!real_stat || real_stat(cfg, &st) != 0) {
        g_mango_cfg_hidden = 0;
        return 0;
    }
    if (st.st_mtime == g_mango_cfg_mtime && st.st_size == g_mango_cfg_size)
        return g_mango_cfg_hidden;

    g_mango_cfg_mtime = st.st_mtime;
    g_mango_cfg_size = st.st_size;

    char buf[8192];
    int fd = real_open ? real_open(cfg, O_RDONLY | O_CLOEXEC) : -1;
    if (fd < 0) {
        g_mango_cfg_hidden = 0;
        return 0;
    }
    if (st.st_size > (off_t)(sizeof(buf) - 1)) {
        (void)lseek(fd, st.st_size - (off_t)(sizeof(buf) - 1), SEEK_SET);
    }
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        g_mango_cfg_hidden = 0;
        return 0;
    }
    buf[n] = '\0';

    int hidden = 0;
    char *line = buf;
    while (line && *line) {
        char *next = strchr(line, '\n');
        if (next) *next++ = '\0';
        while (*line == ' ' || *line == '\t' || *line == '\r') line++;
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t' || line[len - 1] == '\r'))
            line[--len] = '\0';
        if (strcmp(line, "no_display") == 0 || strcmp(line, "no_display=1") == 0 ||
            strcmp(line, "preset=0") == 0) {
            hidden = 1;
        } else if (strcmp(line, "no_display=0") == 0 ||
                   (strncmp(line, "preset=", 7) == 0 && atoi(line + 7) > 0)) {
            hidden = 0;
        }
        line = next;
    }
    g_mango_cfg_hidden = hidden;
    return hidden;
}

static int read_text_file(const char *path, char *buf, size_t sz) {
    int fd = real_open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sz - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    return (int)n;
}

static int read_ll_file(const char *path, long long *out) {
    char buf[128];
    if (read_text_file(path, buf, sizeof(buf)) < 0) return -1;
    char *end = NULL;
    long long v = strtoll(buf, &end, 10);
    if (end == buf) return -1;
    *out = v;
    return 0;
}

static void mkdir_p(const char *path) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static void write_vfile_bin(const char *relpath, const void *data, size_t len) {
    char full[PATH_MAX];
    snprintf(full, sizeof(full), "%s/%s", g_root, relpath);
    int fd = real_open(full, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return;
    ssize_t wr = pwrite(fd, data, len, 0);
    if (wr >= 0) {
        if (ftruncate(fd, (off_t)len) != 0) { /* ignore */ }
    }
    close(fd);
}

static void write_vfile(const char *relpath, const char *content) {
    /* Write in-place (pwrite + ftruncate, NO rename!) so long-lived FILE* /
     * ifstream handles that MangoHud rewinds every 500ms keep reading live
     * updates from the same inode without ever seeing a 0-byte window. */
    write_vfile_bin(relpath, content, strlen(content));
}

static void discover_static_hw(void) {
    /* 1. Discover thermal zones for GPU and CPU */
    for (int i = 0; i < 80; i++) {
        char p[128], type[64];
        snprintf(p, sizeof(p), "/sys/class/thermal/thermal_zone%d/type", i);
        if (read_text_file(p, type, sizeof(type)) < 0) continue;
        char *nl = strpbrk(type, "\r\n");
        if (nl) *nl = '\0';
        if (strcmp(type, "gpu") == 0) {
            g_gpu_tz = i;
        } else if (strcmp(type, "soc_max") == 0) {
            g_soc_max_tz = i;
        } else if ((strncmp(type, "cpu-big-", 8) == 0 ||
                    strncmp(type, "cpu-little-", 11) == 0) &&
                   g_cpu_tz_count < 16) {
            g_cpu_tzs[g_cpu_tz_count++] = i;
        }
    }

    /* 2. Parse GPU OPP table for calibrated mW per OPP */
    char oppbuf[8192];
    if (read_text_file("/proc/gpufreqv2/gpu_working_opp_table", oppbuf, sizeof(oppbuf)) > 0) {
        char *line = oppbuf;
        while (line && *line && g_opp_count < 64) {
            char *next = strchr(line, '\n');
            if (next) *next++ = '\0';
            unsigned int idx = 0, freq = 0, volt = 0, vsram = 0, posdiv = 0, margin = 0, pwr = 0;
            if (sscanf(line, " [%u] freq: %u, volt: %u, vsram: %u, posdiv: %u, margin: %u, power: %u",
                       &idx, &freq, &volt, &vsram, &posdiv, &margin, &pwr) >= 7) {
                if (idx < 64) {
                    g_opp_freq_khz[idx] = freq;
                    g_opp_power_mw[idx] = pwr;
                    if ((int)idx + 1 > g_opp_count) g_opp_count = (int)idx + 1;
                }
            }
            line = next;
        }
    }

    /* 3. Set VRAM budget = half of total unified LPDDR5X RAM */
    char membuf[1024];
    if (read_text_file("/proc/meminfo", membuf, sizeof(membuf)) > 0) {
        unsigned long long kb = 0;
        if (sscanf(membuf, "MemTotal: %llu kB", &kb) == 1 && kb > 0) {
            g_vram_total_bytes = (kb * 1024ULL) / 2ULL;
        }
    }
}

static void create_skeleton(void) {
    char p[PATH_MAX], dst[PATH_MAX];
    const char *dirs[] = {
        "sys/devices/pci0000:00/0000:00:01.0/hwmon/hwmon0",
        "sys/class/drm/card0",
        "sys/class/hwmon/hwmon0",
        "sys/class/hwmon/hwmon1",
        "sys/class/hwmon/hwmon2",
        "sys/class/powercap/intel-rapl:0",
        "sys/class/power_supply/BAT0",
        NULL
    };
    for (int i = 0; dirs[i]; i++) {
        snprintf(p, sizeof(p), "%s/%s", g_root, dirs[i]);
        mkdir_p(p);
    }

    /* Symlink card0/device -> ../../../devices/pci0000:00/0000:00:01.0 so readlink gives valid PCI BDF */
    snprintf(p, sizeof(p), "%s/sys/class/drm/card0/device", g_root);
    unlink(p);
    if (symlink("../../../devices/pci0000:00/0000:00:01.0", p) != 0) {
        /* ignore */
    }

    /* Static PCI & sensor identity files */
    write_vfile("sys/devices/pci0000:00/0000:00:01.0/vendor", "0x1002\n");
    write_vfile("sys/devices/pci0000:00/0000:00:01.0/device", "0x163f\n");
    write_vfile("sys/devices/pci0000:00/0000:00:01.0/uevent",
                "DRIVER=amdgpu\nPCI_CLASS=30000\nPCI_ID=1002:163F\nPCI_SLOT_NAME=0000:00:01.0\n");

    snprintf(dst, sizeof(dst), "%llu\n", (unsigned long long)g_vram_total_bytes);
    write_vfile("sys/devices/pci0000:00/0000:00:01.0/mem_info_vram_total", dst);
    write_vfile("sys/devices/pci0000:00/0000:00:01.0/hwmon/hwmon0/name", "amdgpu\n");

    write_vfile("sys/class/hwmon/hwmon0/name", "amdgpu\n");
    write_vfile("sys/class/hwmon/hwmon1/name", "k10temp\n");
    write_vfile("sys/class/hwmon/hwmon1/temp1_label", "Tctl\n");
    write_vfile("sys/class/hwmon/hwmon1/power1_label", "Pcore\n");
    write_vfile("sys/class/hwmon/hwmon1/power2_label", "Psoc\n");
    write_vfile("sys/class/hwmon/hwmon1/power2_input", "160000\n");
    write_vfile("sys/class/hwmon/hwmon2/name", "steamdeck_hwmon\n");

    write_vfile("sys/class/powercap/intel-rapl:0/name", "package-0\n");
    write_vfile("sys/class/power_supply/BAT0/type", "Battery\n");
    write_vfile("sys/class/power_supply/BAT0/present", "1\n");
}

static unsigned int lookup_gpu_opp_mw(int opp_idx, unsigned int freq_khz) {
    if (opp_idx >= 0 && opp_idx < g_opp_count && g_opp_power_mw[opp_idx] > 0)
        return g_opp_power_mw[opp_idx];
    for (int i = 0; i < g_opp_count; i++) {
        if (g_opp_freq_khz[i] <= freq_khz && g_opp_power_mw[i] > 0)
            return g_opp_power_mw[i];
    }
    /* Fallback linear estimate if table unreadable */
    if (freq_khz == 0) return 0;
    return (unsigned int)(130.0 + ((double)freq_khz / 1047000.0) * 690.0);
}

static void refresh_all(void) {
    char buf[4096], out[128];
    uint64_t now_ms = mono_ms();
    uint64_t dt_ms = (g_last_sample_ms > 0 && now_ms > g_last_sample_ms) ? (now_ms - g_last_sample_ms) : 500;
    g_last_sample_ms = now_ms;

    /* 1. GPU utilization, power state, OPP, clock */
    int gpu_busy = 0;
    int mfg_pwr = 1;
    int opp_idx = -1;
    unsigned int gpu_freq_khz = 0;

    if (read_text_file("/proc/mtk_mali/gpu_utilization", buf, sizeof(buf)) > 0) {
        char *p;
        if ((p = strstr(buf, "ACTIVE=")) != NULL) gpu_busy = atoi(p + 7);
        if ((p = strstr(buf, "OPP_IDX=")) != NULL) opp_idx = atoi(p + 8);
        if ((p = strstr(buf, "MFG_PWR=")) != NULL) mfg_pwr = atoi(p + 8);
    }
    if (mfg_pwr && read_text_file("/sys/kernel/ged/hal/gpu_utilization", buf, sizeof(buf)) > 0) {
        int u = 0;
        if (sscanf(buf, "%d", &u) == 1 && u > gpu_busy) gpu_busy = u;
    }

    if (read_text_file("/sys/kernel/ged/hal/current_freqency", buf, sizeof(buf)) > 0) {
        int idx = 0;
        unsigned int khz = 0;
        if (sscanf(buf, "%d %u", &idx, &khz) == 2) {
            if (opp_idx < 0) opp_idx = idx;
            gpu_freq_khz = khz;
        }
    }
    if (gpu_freq_khz == 0 && opp_idx >= 0 && opp_idx < g_opp_count) {
        gpu_freq_khz = g_opp_freq_khz[opp_idx];
    }
    if (!mfg_pwr) {
        gpu_busy = 0;
        gpu_freq_khz = 0;
    }
    if (gpu_busy < 0) gpu_busy = 0;
    if (gpu_busy > 100) gpu_busy = 100;

    /* GPU power in microwatts (calibrated OPP mW * utilization + small active base) */
    unsigned long long gpu_power_uw = 0;
    if (mfg_pwr && gpu_freq_khz > 0) {
        unsigned int opp_mw = lookup_gpu_opp_mw(opp_idx, gpu_freq_khz);
        double est_mw = (double)opp_mw * (0.12 + 0.88 * ((double)gpu_busy / 100.0));
        gpu_power_uw = (unsigned long long)(est_mw * 1000.0);
    }

    /* GPU temperature (millidegrees C); MTK reports -274000 when GPU rail is gated */
    long long gpu_temp = 0;
    if (g_gpu_tz >= 0) {
        snprintf(out, sizeof(out), "/sys/class/thermal/thermal_zone%d/temp", g_gpu_tz);
        if (read_ll_file(out, &gpu_temp) == 0 && gpu_temp > 0 && gpu_temp < 130000) {
            g_last_valid_gpu_temp = gpu_temp;
        } else {
            gpu_temp = 0;
        }
    }
    if (gpu_temp <= 0 && g_soc_max_tz >= 0) {
        long long t = 0;
        snprintf(out, sizeof(out), "/sys/class/thermal/thermal_zone%d/temp", g_soc_max_tz);
        if (read_ll_file(out, &t) == 0 && t > 0 && t < 130000) {
            gpu_temp = t;
            g_last_valid_gpu_temp = t;
        }
    }
    if (gpu_temp <= 0) gpu_temp = g_last_valid_gpu_temp;

    /* GPU memory used (bytes from /proc/mtk_mali/gpu_memory first line: "mali0 <pages>") */
    unsigned long long vram_used = 0;
    if (read_text_file("/proc/mtk_mali/gpu_memory", buf, sizeof(buf)) > 0) {
        unsigned long long pages = 0;
        if (sscanf(buf, "mali0 %llu", &pages) == 1) {
            vram_used = pages * 4096ULL;
        }
    }

    /* LPDDR5X memory clock (Hz) from dvfsrc_dump ("DDR : 4212 Mbps" or "DDR\t: 4212") */
    unsigned long long ddr_hz = 0;
    if (read_text_file("/sys/devices/platform/soc/1c00f000.dvfsrc/helio-dvfsrc/dvfsrc_dump", buf, sizeof(buf)) > 0) {
        char *p = strstr(buf, "DDR");
        if (p) {
            p += 3;
            while (*p && !isdigit((unsigned char)*p) && *p != '\n') p++;
            unsigned int mbps = 0;
            if (isdigit((unsigned char)*p) && sscanf(p, "%u", &mbps) == 1 && mbps > 0) {
                ddr_hz = (unsigned long long)(mbps / 2) * 1000000ULL;
            }
        }
    }

    snprintf(out, sizeof(out), "%d\n", gpu_busy);
    write_vfile("sys/devices/pci0000:00/0000:00:01.0/gpu_busy_percent", out);

    snprintf(out, sizeof(out), "%llu\n", vram_used);
    write_vfile("sys/devices/pci0000:00/0000:00:01.0/mem_info_vram_used", out);
    write_vfile("sys/devices/pci0000:00/0000:00:01.0/mem_info_gtt_used", out);

    snprintf(out, sizeof(out), "%lld\n", gpu_temp);
    write_vfile("sys/devices/pci0000:00/0000:00:01.0/hwmon/hwmon0/temp1_input", out);
    write_vfile("sys/class/hwmon/hwmon0/temp1_input", out);

    snprintf(out, sizeof(out), "%llu\n", (unsigned long long)gpu_freq_khz * 1000ULL);
    write_vfile("sys/devices/pci0000:00/0000:00:01.0/hwmon/hwmon0/freq1_input", out);
    write_vfile("sys/class/hwmon/hwmon0/freq1_input", out);

    snprintf(out, sizeof(out), "%llu\n", ddr_hz);
    write_vfile("sys/devices/pci0000:00/0000:00:01.0/hwmon/hwmon0/freq2_input", out);
    write_vfile("sys/class/hwmon/hwmon0/freq2_input", out);

    snprintf(out, sizeof(out), "%llu\n", gpu_power_uw);
    write_vfile("sys/devices/pci0000:00/0000:00:01.0/hwmon/hwmon0/power1_average", out);
    write_vfile("sys/devices/pci0000:00/0000:00:01.0/hwmon/hwmon0/power1_input", out);
    write_vfile("sys/class/hwmon/hwmon0/power1_average", out);
    write_vfile("sys/class/hwmon/hwmon0/power1_input", out);

    /* 2. CPU temperature (max of CPU thermal zones, fallback to soc_max) */
    long long cpu_temp = 0;
    for (int i = 0; i < g_cpu_tz_count; i++) {
        long long t = 0;
        snprintf(out, sizeof(out), "/sys/class/thermal/thermal_zone%d/temp", g_cpu_tzs[i]);
        if (read_ll_file(out, &t) == 0 && t > cpu_temp) cpu_temp = t;
    }
    if (cpu_temp <= 0 && g_soc_max_tz >= 0) {
        snprintf(out, sizeof(out), "/sys/class/thermal/thermal_zone%d/temp", g_soc_max_tz);
        read_ll_file(out, &cpu_temp);
    }
    snprintf(out, sizeof(out), "%lld\n", cpu_temp);
    write_vfile("sys/class/hwmon/hwmon1/temp1_input", out);

    /* 3. Battery status, voltage, current, charge, power */
    char bat_status[64] = "Discharging";
    if (read_text_file("/sys/class/power_supply/battery/status", bat_status, sizeof(bat_status)) > 0) {
        char *nl = strpbrk(bat_status, "\r\n");
        if (nl) *nl = '\0';
    }
    long long cap = 0, cur_ua = 0, volt_uv = 0, chg_now = 0, chg_full = 2946000;
    read_ll_file("/sys/class/power_supply/battery/capacity", &cap);
    read_ll_file("/sys/class/power_supply/battery/current_now", &cur_ua);
    read_ll_file("/sys/class/power_supply/battery/voltage_now", &volt_uv);
    read_ll_file("/sys/class/power_supply/battery/charge_counter", &chg_now);
    read_ll_file("/sys/class/power_supply/battery/charge_full", &chg_full);

    long long abs_cur_ua = cur_ua < 0 ? -cur_ua : cur_ua;
    unsigned long long bat_power_uw = (unsigned long long)((double)abs_cur_ua * (double)volt_uv / 1000000.0);
    unsigned long long energy_now_uwh = (unsigned long long)((double)chg_now * 3.85);
    unsigned long long energy_full_uwh = (unsigned long long)((double)chg_full * 3.85);

    snprintf(out, sizeof(out), "%s\n", bat_status);
    write_vfile("sys/class/power_supply/BAT0/status", out);
    snprintf(out, sizeof(out), "%lld\n", cap);
    write_vfile("sys/class/power_supply/BAT0/capacity", out);
    snprintf(out, sizeof(out), "%lld\n", volt_uv);
    write_vfile("sys/class/power_supply/BAT0/voltage_now", out);
    snprintf(out, sizeof(out), "%lld\n", abs_cur_ua);
    write_vfile("sys/class/power_supply/BAT0/current_now", out);
    snprintf(out, sizeof(out), "%llu\n", bat_power_uw);
    write_vfile("sys/class/power_supply/BAT0/power_now", out);
    snprintf(out, sizeof(out), "%lld\n", chg_now);
    write_vfile("sys/class/power_supply/BAT0/charge_now", out);
    snprintf(out, sizeof(out), "%lld\n", chg_full);
    write_vfile("sys/class/power_supply/BAT0/charge_full", out);
    snprintf(out, sizeof(out), "%llu\n", energy_now_uwh);
    write_vfile("sys/class/power_supply/BAT0/energy_now", out);
    snprintf(out, sizeof(out), "%llu\n", energy_full_uwh);
    write_vfile("sys/class/power_supply/BAT0/energy_full", out);

    /* 4. CPU power (microwatts + RAPL energy_uj) from per-core freq & utilization */
    long long f_little_khz = 1000000, f_big_khz = 1500000;
    read_ll_file("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", &f_little_khz);
    read_ll_file("/sys/devices/system/cpu/cpu4/cpufreq/scaling_cur_freq", &f_big_khz);

    double core_util[8] = {0};
    int had_prev_cpu = g_prev_cpu_valid;
    if (read_text_file("/proc/stat", buf, sizeof(buf)) > 0) {
        char *line = buf;
        while (line && *line) {
            char *next = strchr(line, '\n');
            if (next) *next++ = '\0';
            int cid = -1;
            unsigned long long u=0, ni=0, sy=0, id=0, io=0, irq=0, sirq=0, st=0;
            if (strncmp(line, "cpu", 3) == 0 && isdigit((unsigned char)line[3])) {
                if (sscanf(line, "cpu%d %llu %llu %llu %llu %llu %llu %llu %llu",
                           &cid, &u, &ni, &sy, &id, &io, &irq, &sirq, &st) >= 5 &&
                    cid >= 0 && cid < 8) {
                    uint64_t idle = id + io;
                    uint64_t total = u + ni + sy + id + io + irq + sirq + st;
                    if (had_prev_cpu && total > g_prev_total[cid]) {
                        uint64_t d_tot = total - g_prev_total[cid];
                        uint64_t d_idl = (idle >= g_prev_idle[cid]) ? (idle - g_prev_idle[cid]) : 0;
                        double busy = (d_tot > d_idl) ? (double)(d_tot - d_idl) / (double)d_tot : 0.0;
                        if (busy < 0.0) busy = 0.0;
                        if (busy > 1.0) busy = 1.0;
                        core_util[cid] = busy;
                    }
                    g_prev_idle[cid] = idle;
                    g_prev_total[cid] = total;
                }
            }
            line = next;
        }
        g_prev_cpu_valid = 1;
    }

    /* Dimensity 7300 (TSMC 4nm) calibrated dynamic power model:
     *   4x A55 @ 2.0 GHz ~ 0.22W/core full load; 4x A78 @ 2.5 GHz ~ 1.15W/core full load */
    if (!had_prev_cpu) {
        for (int i = 0; i < 4; i++) core_util[i] = 0.12;
        for (int i = 4; i < 8; i++) core_util[i] = 0.18;
    }
    double fl = (double)f_little_khz / 2000000.0;
    double fb = (double)f_big_khz / 2500000.0;
    double fl_scale = fl * fl;       /* ~V^2 * f approximation */
    double fb_scale = fb * fb * fb * 0.55 + fb * 0.45;
    double soc_w = 0.16;             /* cluster leakage + DSU + fabric */
    double core_w = 0.0;
    for (int i = 0; i < 4; i++) core_w += 0.22 * fl_scale * core_util[i];
    for (int i = 4; i < 8; i++) core_w += 1.15 * fb_scale * core_util[i];
    double cpu_w = soc_w + core_w;

    /* Sanity cap against real battery discharge power when discharging */
    if (cur_ua < 0 && bat_power_uw > 400000ULL) {
        double max_cpu_w = ((double)bat_power_uw - (double)gpu_power_uw) / 1000000.0 - 0.35;
        if (max_cpu_w > 0.25 && cpu_w > max_cpu_w) cpu_w = max_cpu_w;
    }
    if (cpu_w < 0.21) cpu_w = 0.21;
    /* MangoHud k10temp requires BOTH Pcore (>0) and Psoc (>0) at init and sums them */
    unsigned long long psoc_uw = (unsigned long long)(soc_w * 1000000.0);
    if (psoc_uw < 50000ULL) psoc_uw = 50000ULL;
    unsigned long long pcore_uw = (unsigned long long)((cpu_w - soc_w) * 1000000.0);
    if (pcore_uw < 50000ULL) pcore_uw = 50000ULL;
    unsigned long long cpu_power_uw = pcore_uw + psoc_uw;

    /* Update RAPL cumulative microjoules + k10temp instant Pcore/Psoc microwatts */
    g_energy_uj += (uint64_t)((cpu_power_uw * dt_ms) / 1000ULL);
    snprintf(out, sizeof(out), "%llu\n", pcore_uw);
    write_vfile("sys/class/hwmon/hwmon1/power1_input", out);
    write_vfile("sys/class/hwmon/hwmon1/power1_average", out);
    snprintf(out, sizeof(out), "%llu\n", psoc_uw);
    write_vfile("sys/class/hwmon/hwmon1/power2_input", out);
    snprintf(out, sizeof(out), "%llu\n", (unsigned long long)g_energy_uj);
    write_vfile("sys/class/powercap/intel-rapl:0/energy_uj", out);

    /* 5. Write AMD gpu_metrics v2.2 binary table so MangoHud reads GPU/APU power
     * in milliwatts with floating-point precision (e.g. 0.8W instead of integer
     * truncation to 0.0W from power1_average). Offsets match Linux gpu_metrics_v2_2. */
    uint8_t gm[136];
    memset(gm, 0, sizeof(gm));
    uint16_t gm_size = (uint16_t)sizeof(gm);
    memcpy(gm + 0x00, &gm_size, 2);
    gm[0x02] = 2; /* format_revision = 2 */
    gm[0x03] = 2; /* content_revision = 2 */
    uint16_t t_gfx = (uint16_t)((gpu_temp > 0 ? gpu_temp : 0) / 10); /* centi-deg C */
    uint16_t t_soc = (uint16_t)((cpu_temp > 0 ? cpu_temp : 0) / 10);
    uint16_t t_core0 = t_soc;
    uint16_t inv16 = 0xffff;
    memcpy(gm + 0x04, &t_gfx, 2);
    memcpy(gm + 0x06, &t_soc, 2);
    memcpy(gm + 0x08, &t_core0, 2);
    for (int i = 1; i < 8; i++) memcpy(gm + 0x08 + i * 2, &inv16, 2);
    uint16_t gfx_act = (uint16_t)gpu_busy;
    memcpy(gm + 0x1c, &gfx_act, 2);
    uint16_t gfx_mw = (uint16_t)(gpu_power_uw / 1000ULL);
    uint16_t cpu_mw = (uint16_t)(cpu_power_uw / 1000ULL);
    uint16_t sock_mw = (uint16_t)(gfx_mw + cpu_mw);
    memcpy(gm + 0x28, &sock_mw, 2);
    memcpy(gm + 0x2a, &cpu_mw, 2);
    memcpy(gm + 0x2e, &gfx_mw, 2);
    uint16_t gfx_mhz = (uint16_t)(gpu_freq_khz / 1000U);
    uint16_t uclk_mhz = (uint16_t)(ddr_hz / 1000000ULL);
    memcpy(gm + 0x40, &gfx_mhz, 2);
    memcpy(gm + 0x44, &uclk_mhz, 2);
    memcpy(gm + 0x4c, &gfx_mhz, 2);
    memcpy(gm + 0x50, &uclk_mhz, 2);
    write_vfile_bin("sys/devices/pci0000:00/0000:00:01.0/gpu_metrics", gm, sizeof(gm));

    /* 6. Fan RPM estimate from /sys/class/fan/fan_ctrl (0..255) */
    long long fan_pwm = 0;
    read_ll_file("/sys/class/fan/fan_ctrl", &fan_pwm);
    long long fan_rpm = (fan_pwm <= 0) ? 0 : (1200 + fan_pwm * 20);
    snprintf(out, sizeof(out), "%lld\n", fan_rpm);
    write_vfile("sys/class/hwmon/hwmon2/fan1_input", out);
}

static void *refresh_thread(void *arg) {
    (void)arg;
    g_in_hook = 1; /* Never redirect real sysfs/proc reads from this thread */
    int was_sleeping = 0;
    for (;;) {
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 500000000L };
        nanosleep(&ts, NULL);
        if (g_mango_idle_sleeping) {
            was_sleeping = 1;
            continue;
        }
        if (was_sleeping) {
            was_sleeping = 0;
        }
        refresh_all();
    }
    return NULL;
}

static void ensure_init(void) {
    if (g_initialized) return;
    pthread_mutex_lock(&g_init_mu);
    if (!g_initialized) {
        g_in_hook = 1;
        resolve_reals();
        const char *rt = getenv("XDG_RUNTIME_DIR");
        if (rt && rt[0] == '/') {
            snprintf(g_root, sizeof(g_root), "%s/mango-sysfs", rt);
        } else {
            snprintf(g_root, sizeof(g_root), "/tmp/ktr2-mango-sysfs-%u", (unsigned)getuid());
        }
        discover_static_hw();
        create_skeleton();
        refresh_all();
        pthread_t tid;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_create(&tid, &attr, refresh_thread, NULL);
        pthread_attr_destroy(&attr);
        g_initialized = 1;
        g_in_hook = 0;
    }
    pthread_mutex_unlock(&g_init_mu);
}

__attribute__((constructor))
static void ktr2_mango_hw_ctor(void) {
    ensure_init();
}

static const char *map_path(const char *path, char *out, size_t out_sz) {
    if (!path || g_in_hook) return path;
    if (strncmp(path, "/sys/class/drm", 14) == 0 && (path[14] == '\0' || path[14] == '/')) {
        ensure_init();
        snprintf(out, out_sz, "%s%s", g_root, path);
        return out;
    }
    if (strncmp(path, "/sys/class/hwmon", 16) == 0 && (path[16] == '\0' || path[16] == '/')) {
        ensure_init();
        snprintf(out, out_sz, "%s%s", g_root, path);
        return out;
    }
    if (strncmp(path, "/sys/class/powercap", 19) == 0 && (path[19] == '\0' || path[19] == '/')) {
        ensure_init();
        snprintf(out, out_sz, "%s%s", g_root, path);
        return out;
    }
    if (strncmp(path, "/sys/class/power_supply", 23) == 0 && (path[23] == '\0' || path[23] == '/')) {
        ensure_init();
        snprintf(out, out_sz, "%s%s", g_root, path);
        return out;
    }
    if (strncmp(path, "/sys/devices/pci0000:00/0000:00:01.0", 36) == 0 && (path[36] == '\0' || path[36] == '/')) {
        ensure_init();
        snprintf(out, out_sz, "%s%s", g_root, path);
        return out;
    }
    return path;
}

int open(const char *pathname, int flags, ...) {
    resolve_reals();
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    char mapped[PATH_MAX];
    const char *p = map_path(pathname, mapped, sizeof(mapped));
    return real_open(p, flags, mode);
}

int open64(const char *pathname, int flags, ...) {
    resolve_reals();
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    char mapped[PATH_MAX];
    const char *p = map_path(pathname, mapped, sizeof(mapped));
    return (real_open64 ? real_open64 : real_open)(p, flags, mode);
}

int openat(int dirfd, const char *pathname, int flags, ...) {
    resolve_reals();
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    char mapped[PATH_MAX];
    const char *p = map_path(pathname, mapped, sizeof(mapped));
    return real_openat(dirfd, p, flags, mode);
}

int openat64(int dirfd, const char *pathname, int flags, ...) {
    resolve_reals();
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    char mapped[PATH_MAX];
    const char *p = map_path(pathname, mapped, sizeof(mapped));
    return (real_openat64 ? real_openat64 : real_openat)(dirfd, p, flags, mode);
}

FILE *fopen(const char *pathname, const char *mode) {
    resolve_reals();
    char mapped[PATH_MAX];
    const char *p = map_path(pathname, mapped, sizeof(mapped));
    return real_fopen(p, mode);
}

FILE *fopen64(const char *pathname, const char *mode) {
    resolve_reals();
    char mapped[PATH_MAX];
    const char *p = map_path(pathname, mapped, sizeof(mapped));
    return (real_fopen64 ? real_fopen64 : real_fopen)(p, mode);
}

DIR *opendir(const char *name) {
    resolve_reals();
    char mapped[PATH_MAX];
    const char *p = map_path(name, mapped, sizeof(mapped));
    return real_opendir(p);
}

int stat(const char *pathname, struct stat *statbuf) {
    resolve_reals();
    char mapped[PATH_MAX];
    const char *p = map_path(pathname, mapped, sizeof(mapped));
    return real_stat(p, statbuf);
}

int stat64(const char *pathname, struct stat64 *statbuf) {
    resolve_reals();
    char mapped[PATH_MAX];
    const char *p = map_path(pathname, mapped, sizeof(mapped));
    return real_stat64(p, statbuf);
}

int lstat(const char *pathname, struct stat *statbuf) {
    resolve_reals();
    char mapped[PATH_MAX];
    const char *p = map_path(pathname, mapped, sizeof(mapped));
    return real_lstat(p, statbuf);
}

int lstat64(const char *pathname, struct stat64 *statbuf) {
    resolve_reals();
    char mapped[PATH_MAX];
    const char *p = map_path(pathname, mapped, sizeof(mapped));
    return real_lstat64(p, statbuf);
}

int fstatat(int dirfd, const char *pathname, struct stat *statbuf, int flags) {
    resolve_reals();
    char mapped[PATH_MAX];
    const char *p = map_path(pathname, mapped, sizeof(mapped));
    return real_fstatat(dirfd, p, statbuf, flags);
}

int fstatat64(int dirfd, const char *pathname, struct stat64 *statbuf, int flags) {
    resolve_reals();
    char mapped[PATH_MAX];
    const char *p = map_path(pathname, mapped, sizeof(mapped));
    return real_fstatat64(dirfd, p, statbuf, flags);
}

int access(const char *pathname, int mode) {
    resolve_reals();
    char mapped[PATH_MAX];
    const char *p = map_path(pathname, mapped, sizeof(mapped));
    return real_access(p, mode);
}

ssize_t readlink(const char *pathname, char *buf, size_t bufsiz) {
    resolve_reals();
    char mapped[PATH_MAX];
    const char *p = map_path(pathname, mapped, sizeof(mapped));
    return real_readlink(p, buf, bufsiz);
}

char *realpath(const char *pathname, char *resolved_path) {
    resolve_reals();
    char mapped[PATH_MAX];
    const char *p = map_path(pathname, mapped, sizeof(mapped));
    return real_realpath(p, resolved_path);
}

static int ktr2_glXQueryCurrentRendererIntegerMESA(int attribute, unsigned int *value) {
    if (attribute == 0x8183 && value) { /* GLX_RENDERER_VENDOR_ID_MESA */
        *value = 0x1002; /* Route MangoHud v0.7.1 to our virtual amdgpu DRM telemetry */
        return 1;
    }
    if (attribute == 0x8184 && value) { /* GLX_RENDERER_DEVICE_ID_MESA */
        *value = 0x163f;
        return 1;
    }
    if (real_query_renderer_int)
        return real_query_renderer_int(attribute, value);
    return 0;
}

static void ktr2_glClear_impl(unsigned int mask) {
    resolve_reals();
    if (g_mango_idle_sleeping && check_mango_config_hidden())
        return;
    if (real_glClear)
        real_glClear(mask);
}

static void ktr2_glDrawElements_impl(unsigned int mode, int count, unsigned int type, const void *indices) {
    resolve_reals();
    if (count > 0) {
        g_mango_frame_draws++;
        g_mango_idle_sleeping = 0;
        g_mango_hidden_frames = 0;
    }
    if (real_glDrawElements)
        real_glDrawElements(mode, count, type, indices);
}

static void ktr2_glDrawElementsBaseVertex_impl(unsigned int mode, int count, unsigned int type, const void *indices, int basevertex) {
    resolve_reals();
    if (count > 0) {
        g_mango_frame_draws++;
        g_mango_idle_sleeping = 0;
        g_mango_hidden_frames = 0;
    }
    if (real_glDrawElementsBaseVertex)
        real_glDrawElementsBaseVertex(mode, count, type, indices, basevertex);
}

void glClear(unsigned int mask) {
    ktr2_glClear_impl(mask);
}

void glDrawElements(unsigned int mode, int count, unsigned int type, const void *indices) {
    ktr2_glDrawElements_impl(mode, count, type, indices);
}

void glDrawElementsBaseVertex(unsigned int mode, int count, unsigned int type, const void *indices, int basevertex) {
    ktr2_glDrawElementsBaseVertex_impl(mode, count, type, indices, basevertex);
}

void glfwSwapBuffers(void *window) {
    resolve_reals();
    int draws = g_mango_frame_draws;
    g_mango_frame_draws = 0;
    int hidden = check_mango_config_hidden();

    if (hidden && draws == 0) {
        if (g_mango_hidden_frames < 3) {
            g_mango_hidden_frames++;
            g_mango_idle_sleeping = 0;
            if (real_glfwSwapBuffers)
                real_glfwSwapBuffers(window);
            g_mango_last_swap_ms = mono_ms();
            return;
        }
        /* Overlay is hidden and already flushed transparent: suppress redundant
         * 60Hz full-screen clear+swap that otherwise wakes Xwayland/gamescope/weston. */
        g_mango_idle_sleeping = 1;
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 80000000L }; /* 80 ms */
        nanosleep(&ts, NULL);
        return;
    }

    g_mango_hidden_frames = 0;
    g_mango_idle_sleeping = 0;

    if (real_glfwSwapBuffers)
        real_glfwSwapBuffers(window);

    /* Cap visible HUD refresh to ~4 Hz (250 ms) so full-screen 1620x1080 overlay
     * copies through Xwayland + Gamescope do not steal 10+ FPS from games;
     * MangoHud telemetry already samples at 500 ms intervals. */
    uint64_t now = mono_ms();
    if (g_mango_last_swap_ms > 0 && now >= g_mango_last_swap_ms) {
        uint64_t elapsed = now - g_mango_last_swap_ms;
        if (elapsed < 250) {
            uint64_t rem = 250 - elapsed;
            struct timespec ts = { .tv_sec = 0, .tv_nsec = (long)(rem * 1000000ULL) };
            nanosleep(&ts, NULL);
        }
    }
    g_mango_last_swap_ms = mono_ms();
}

static ktr2_glproc_t intercept_gl_proc(const char *procname, ktr2_glproc_t fn) {
    if (!procname)
        return fn;
    if (strcmp(procname, "glXQueryCurrentRendererIntegerMESA") == 0) {
        real_query_renderer_int = (ktr2_query_renderer_int_fn)fn;
        return (ktr2_glproc_t)ktr2_glXQueryCurrentRendererIntegerMESA;
    }
    if (strcmp(procname, "glClear") == 0 && fn) {
        real_glClear = (ktr2_glClear_fn)fn;
        return (ktr2_glproc_t)ktr2_glClear_impl;
    }
    if (strcmp(procname, "glDrawElements") == 0 && fn) {
        real_glDrawElements = (ktr2_glDrawElements_fn)fn;
        return (ktr2_glproc_t)ktr2_glDrawElements_impl;
    }
    if (strcmp(procname, "glDrawElementsBaseVertex") == 0 && fn) {
        real_glDrawElementsBaseVertex = (ktr2_glDrawElementsBaseVertex_fn)fn;
        return (ktr2_glproc_t)ktr2_glDrawElementsBaseVertex_impl;
    }
    return fn;
}

ktr2_glproc_t glfwGetProcAddress(const char *procname) {
    resolve_reals();
    ktr2_glproc_t fn = real_glfwGetProcAddress ? real_glfwGetProcAddress(procname) : NULL;
    return intercept_gl_proc(procname, fn);
}

ktr2_glproc_t glXGetProcAddress(const unsigned char *procname) {
    resolve_reals();
    ktr2_glproc_t fn = real_glXGetProcAddress ? real_glXGetProcAddress(procname) : NULL;
    return intercept_gl_proc((const char *)procname, fn);
}

ktr2_glproc_t glXGetProcAddressARB(const unsigned char *procname) {
    resolve_reals();
    ktr2_glproc_t fn = real_glXGetProcAddressARB ? real_glXGetProcAddressARB(procname) : NULL;
    return intercept_gl_proc((const char *)procname, fn);
}
