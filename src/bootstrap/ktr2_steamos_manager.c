/*
 * ktr2-steamos-manager — Q10 SteamOS D-Bus & Login1 Hardware Bridge Daemon.
 *
 * Modes:
 *   --system   Runs as root on the System D-Bus (/run/dbus/system_bus_socket):
 *              1. Owns org.freedesktop.login1 (/org/freedesktop/login1) so
 *                 Steam Power Menu Sleep / Shutdown / Restart work natively
 *                 without systemd-logind.
 *              2. Owns org.ktr2.Hardware1 (/org/ktr2/Hardware1) so unprivileged
 *                 UID 1000 (--no-new-privs) session helpers can safely adjust
 *                 TDP (3-10W), Manual GPU Clock (300-1050 MHz), Performance
 *                 Profiles, CPU Boost, Wi-Fi Power Save, and LCD Brightness.
 *
 *   --session  Runs as UID 1000 inside ktr2-game-mode on the Session D-Bus:
 *              Owns com.steampowered.SteamOSManager1 with ObjectManager at /
 *              and child /com/steampowered/SteamOSManager1 implementing Valve's
 *              SteamOSManager1 interfaces (TdpLimit1, GpuPerformanceLevel1,
 *              PerformanceProfile1, CpuBoost1, CpuScaling1, FanControl1,
 *              WifiPowerManagement1, Manager2, and pure-handheld
 *              SessionManagement1 with ValidDesktopSessions=[] so Desktop Mode
 *              is cleanly disabled).
 *
 * Dynamically loads libgio-2.0.so.0 / libglib-2.0.so.0 via dlopen() so it
 * cross-compiles cleanly with bare aarch64-linux-gnu-gcc without -dev headers.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/* Minimal GLib / GIO C ABI declarations */
typedef int gint;
typedef unsigned int guint;
typedef int gboolean;
typedef char gchar;
typedef void *gpointer;
typedef const void *gconstpointer;
typedef unsigned long gsize;

typedef struct _GError {
    guint domain;
    gint code;
    gchar *message;
} GError;

typedef struct _GVariant GVariant;
typedef struct _GVariantBuilder GVariantBuilder;
typedef struct _GVariantType GVariantType;
typedef struct _GMainLoop GMainLoop;
typedef struct _GDBusConnection GDBusConnection;
typedef struct _GDBusMethodInvocation GDBusMethodInvocation;
typedef struct _GDBusInterfaceInfo GDBusInterfaceInfo;
typedef struct _GDBusNodeInfo {
    gint ref_count;
    gchar *path;
    GDBusInterfaceInfo **interfaces;
    struct _GDBusNodeInfo **nodes;
    gpointer *annotations;
} GDBusNodeInfo;

typedef void (*GDBusMethodCallFunc)(
    GDBusConnection *conn, const gchar *sender, const gchar *object_path,
    const gchar *interface_name, const gchar *method_name, GVariant *parameters,
    GDBusMethodInvocation *invocation, gpointer user_data);

typedef GVariant *(*GDBusGetPropertyFunc)(
    GDBusConnection *conn, const gchar *sender, const gchar *object_path,
    const gchar *interface_name, const gchar *property_name, GError **error,
    gpointer user_data);

typedef gboolean (*GDBusSetPropertyFunc)(
    GDBusConnection *conn, const gchar *sender, const gchar *object_path,
    const gchar *interface_name, const gchar *property_name, GVariant *value,
    GError **error, gpointer user_data);

typedef struct {
    GDBusMethodCallFunc method_call;
    GDBusGetPropertyFunc get_property;
    GDBusSetPropertyFunc set_property;
    gpointer padding[8];
} GDBusInterfaceVTable;

typedef void (*GBusAcquiredCallback)(GDBusConnection *conn, const gchar *name, gpointer user_data);
typedef void (*GBusNameAcquiredCallback)(GDBusConnection *conn, const gchar *name, gpointer user_data);
typedef void (*GBusNameLostCallback)(GDBusConnection *conn, const gchar *name, gpointer user_data);
typedef gboolean (*GSourceFunc)(gpointer user_data);

enum {
    G_BUS_TYPE_SYSTEM = 1,
    G_BUS_TYPE_SESSION = 2
};
enum {
    G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT = 1,
    G_BUS_NAME_OWNER_FLAGS_REPLACE = 2
};
enum {
    G_DBUS_CALL_FLAGS_NONE = 0
};

/* Function pointers resolved from libglib-2.0.so.0 & libgio-2.0.so.0 */
static GMainLoop *(*p_g_main_loop_new)(gpointer, gboolean);
static void (*p_g_main_loop_run)(GMainLoop *);
static void (*p_g_main_loop_quit)(GMainLoop *);
static guint (*p_g_timeout_add)(guint, GSourceFunc, gpointer);
static void (*p_g_error_free)(GError *);
static GVariant *(*p_g_variant_new)(const gchar *, ...);
static GVariant *(*p_g_variant_new_string)(const gchar *);
static GVariant *(*p_g_variant_new_uint32)(guint);
static GVariant *(*p_g_variant_new_int32)(gint);
static GVariant *(*p_g_variant_new_boolean)(gboolean);
static GVariant *(*p_g_variant_new_strv)(const gchar *const *, ssize_t);
static GVariant *(*p_g_variant_new_variant)(GVariant *);
static void (*p_g_variant_get)(GVariant *, const gchar *, ...);
static const gchar *(*p_g_variant_get_string)(GVariant *, gsize *);
static guint (*p_g_variant_get_uint32)(GVariant *);
static gint (*p_g_variant_get_int32)(GVariant *);
static gboolean (*p_g_variant_get_boolean)(GVariant *);
static void (*p_g_variant_unref)(GVariant *);
static GVariantBuilder *(*p_g_variant_builder_new)(const GVariantType *);
static void (*p_g_variant_builder_add)(GVariantBuilder *, const gchar *, ...);
static GVariant *(*p_g_variant_builder_end)(GVariantBuilder *);
static void (*p_g_variant_builder_unref)(GVariantBuilder *);

static guint (*p_g_bus_own_name)(int, const gchar *, int, GBusAcquiredCallback,
                                 GBusNameAcquiredCallback, GBusNameLostCallback,
                                 gpointer, gpointer);
static GDBusConnection *(*p_g_bus_get_sync)(int, gpointer, GError **);
static GDBusNodeInfo *(*p_g_dbus_node_info_new_for_xml)(const gchar *, GError **);
static GDBusInterfaceInfo *(*p_g_dbus_node_info_lookup_interface)(GDBusNodeInfo *, const gchar *);
static guint (*p_g_dbus_connection_register_object)(
    GDBusConnection *, const gchar *, GDBusInterfaceInfo *,
    const GDBusInterfaceVTable *, gpointer, gpointer, GError **);
static gboolean (*p_g_dbus_connection_emit_signal)(
    GDBusConnection *, const gchar *, const gchar *, const gchar *,
    const gchar *, GVariant *, GError **);
static gboolean (*p_g_dbus_connection_flush_sync)(GDBusConnection *, gpointer, GError **);
static GVariant *(*p_g_dbus_connection_call_sync)(
    GDBusConnection *, const gchar *, const gchar *, const gchar *,
    const gchar *, GVariant *, const GVariantType *, int, gint, gpointer, GError **);
static void (*p_g_dbus_method_invocation_return_value)(GDBusMethodInvocation *, GVariant *);
static void (*p_g_dbus_method_invocation_return_dbus_error)(
    GDBusMethodInvocation *, const gchar *, const gchar *);

#define LOAD_SYM(h, name) do { \
    *(void **)(&p_##name) = dlsym((h), #name); \
    if (!p_##name) { \
        fprintf(stderr, "ktr2-steamos-manager: missing symbol %s\n", #name); \
        return -1; \
    } \
} while (0)

static int load_glib_gio(void) {
    void *h_glib = dlopen("libglib-2.0.so.0", RTLD_NOW | RTLD_GLOBAL);
    void *h_gobj = dlopen("libgobject-2.0.so.0", RTLD_NOW | RTLD_GLOBAL);
    void *h_gio  = dlopen("libgio-2.0.so.0", RTLD_NOW | RTLD_GLOBAL);
    if (!h_glib || !h_gobj || !h_gio) {
        fprintf(stderr, "ktr2-steamos-manager: failed to dlopen glib/gio: %s\n", dlerror());
        return -1;
    }
    LOAD_SYM(h_glib, g_main_loop_new);
    LOAD_SYM(h_glib, g_main_loop_run);
    LOAD_SYM(h_glib, g_main_loop_quit);
    LOAD_SYM(h_glib, g_timeout_add);
    LOAD_SYM(h_glib, g_error_free);
    LOAD_SYM(h_glib, g_variant_new);
    LOAD_SYM(h_glib, g_variant_new_string);
    LOAD_SYM(h_glib, g_variant_new_uint32);
    LOAD_SYM(h_glib, g_variant_new_int32);
    LOAD_SYM(h_glib, g_variant_new_boolean);
    LOAD_SYM(h_glib, g_variant_new_strv);
    LOAD_SYM(h_glib, g_variant_new_variant);
    LOAD_SYM(h_glib, g_variant_get);
    LOAD_SYM(h_glib, g_variant_get_string);
    LOAD_SYM(h_glib, g_variant_get_uint32);
    LOAD_SYM(h_glib, g_variant_get_int32);
    LOAD_SYM(h_glib, g_variant_get_boolean);
    LOAD_SYM(h_glib, g_variant_unref);
    LOAD_SYM(h_glib, g_variant_builder_new);
    LOAD_SYM(h_glib, g_variant_builder_add);
    LOAD_SYM(h_glib, g_variant_builder_end);
    LOAD_SYM(h_glib, g_variant_builder_unref);

    LOAD_SYM(h_gio, g_bus_own_name);
    LOAD_SYM(h_gio, g_bus_get_sync);
    LOAD_SYM(h_gio, g_dbus_node_info_new_for_xml);
    LOAD_SYM(h_gio, g_dbus_node_info_lookup_interface);
    LOAD_SYM(h_gio, g_dbus_connection_register_object);
    LOAD_SYM(h_gio, g_dbus_connection_emit_signal);
    LOAD_SYM(h_gio, g_dbus_connection_flush_sync);
    LOAD_SYM(h_gio, g_dbus_connection_call_sync);
    LOAD_SYM(h_gio, g_dbus_method_invocation_return_value);
    LOAD_SYM(h_gio, g_dbus_method_invocation_return_dbus_error);
    return 0;
}

#define PATH_PERF_RUN    "/run/ktr2/perf.conf"
#define PATH_PERF_SAVE   "/run/media/steam/.ktr2/perf.conf"
#define PATH_BL          "/sys/class/leds/lcd-backlight/brightness"
#define PATH_SAVED_BL    "/run/ktr2/saved_brightness"
#define PATH_NO_RESPAWN  "/run/ktr2/no-respawn"

struct perf_state {
    guint tdp_watts;         /* 3..10 W (10 = uncapped) */
    char  gpu_level[16];     /* "auto" or "manual" */
    guint gpu_mhz;           /* 300..1050 MHz */
    char  perf_profile[24];  /* "power-saver", "balanced", "performance" */
    guint cpu_boost;         /* 0 or 1 */
    char  cpu_gov[24];       /* "powersave", "schedutil", "performance" */
    guint wifi_ps;           /* 0 or 1 */
    guint fan_ctrl;          /* 0 or 1 */
    gint  max_charge;        /* 80..100 */
};

static struct perf_state g_state = {
    .tdp_watts = 10,
    .gpu_level = "auto",
    .gpu_mhz = 1050,
    .perf_profile = "performance",
    .cpu_boost = 1,
    .cpu_gov = "schedutil",
    .wifi_ps = 0,
    .fan_ctrl = 0,
    .max_charge = 100
};

static GMainLoop *g_loop = NULL;
static GDBusConnection *g_sess_conn = NULL;
static GDBusConnection *g_sys_client = NULL;

static void on_term(int sig) {
    (void)sig;
    if (g_loop) p_g_main_loop_quit(g_loop);
}

static void write_str_file(const char *path, const char *s, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) return;
    ssize_t r = write(fd, s, strlen(s));
    (void)r;
    close(fd);
}

static void write_sysfs_val(const char *path, const char *s) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return;
    ssize_t r = write(fd, s, strlen(s));
    (void)r;
    close(fd);
}

static void signal_daemon_by_name(const char *comm_want, int sig) {
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "/bin/busybox pidof %s 2>/dev/null", comm_want);
    FILE *fp = popen(cmd, "r");
    if (!fp) return;
    int pid = 0;
    while (fscanf(fp, "%d", &pid) == 1) {
        if (pid > 1) kill((pid_t)pid, sig);
    }
    pclose(fp);
}

static void load_perf_conf_file(const char *path, struct perf_state *st) {
    FILE *fp = fopen(path, "r");
    if (!fp) return;
    char line[128];
    while (fgets(line, sizeof(line), fp)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = line, *v = eq + 1;
        size_t l = strlen(v);
        while (l > 0 && (v[l - 1] == '\n' || v[l - 1] == '\r')) v[--l] = '\0';
        if (strcmp(k, "tdp_watts") == 0) {
            int x = atoi(v);
            if (x >= 3 && x <= 10) st->tdp_watts = (guint)x;
        } else if (strcmp(k, "gpu_level") == 0) {
            if (strcmp(v, "manual") == 0 || strcmp(v, "auto") == 0)
                snprintf(st->gpu_level, sizeof(st->gpu_level), "%s", v);
        } else if (strcmp(k, "gpu_mhz") == 0) {
            int x = atoi(v);
            if (x >= 286 && x <= 1050) st->gpu_mhz = (guint)x;
        } else if (strcmp(k, "perf_profile") == 0) {
            if (strcmp(v, "power-saver") == 0 || strcmp(v, "balanced") == 0 || strcmp(v, "performance") == 0)
                snprintf(st->perf_profile, sizeof(st->perf_profile), "%s", v);
        } else if (strcmp(k, "cpu_boost") == 0) {
            st->cpu_boost = atoi(v) ? 1 : 0;
        } else if (strcmp(k, "cpu_gov") == 0) {
            if (strcmp(v, "powersave") == 0 || strcmp(v, "schedutil") == 0 || strcmp(v, "performance") == 0)
                snprintf(st->cpu_gov, sizeof(st->cpu_gov), "%s", v);
        } else if (strcmp(k, "wifi_ps") == 0) {
            st->wifi_ps = atoi(v) ? 1 : 0;
        }
    }
    fclose(fp);
}

static void save_perf_conf(const struct perf_state *st) {
    char buf[384];
    snprintf(buf, sizeof(buf),
             "tdp_watts=%u\n"
             "gpu_level=%s\n"
             "gpu_mhz=%u\n"
             "perf_profile=%s\n"
             "cpu_boost=%u\n"
             "cpu_gov=%s\n"
             "wifi_ps=%u\n",
             st->tdp_watts, st->gpu_level, st->gpu_mhz,
             st->perf_profile, st->cpu_boost, st->cpu_gov, st->wifi_ps);
    mkdir("/run/ktr2", 0711);
    write_str_file(PATH_PERF_RUN, buf, 0644);
    if (access("/run/media/steam/.ktr2", W_OK) == 0) {
        write_str_file(PATH_PERF_SAVE ".tmp", buf, 0644);
        rename(PATH_PERF_SAVE ".tmp", PATH_PERF_SAVE);
    }
}

/* =========================================================================
 * SYSTEM MODE (--system, runs as root on System D-Bus)
 * ========================================================================= */

static const char *g_login1_xml =
    "<node>"
    "  <interface name='org.freedesktop.login1.Manager'>"
    "    <method name='Suspend'><arg type='b' name='interactive' direction='in'/></method>"
    "    <method name='PowerOff'><arg type='b' name='interactive' direction='in'/></method>"
    "    <method name='Reboot'><arg type='b' name='interactive' direction='in'/></method>"
    "    <method name='Hibernate'><arg type='b' name='interactive' direction='in'/></method>"
    "    <method name='HybridSleep'><arg type='b' name='interactive' direction='in'/></method>"
    "    <method name='SuspendThenHibernate'><arg type='b' name='interactive' direction='in'/></method>"
    "    <method name='CanSuspend'><arg type='s' name='result' direction='out'/></method>"
    "    <method name='CanPowerOff'><arg type='s' name='result' direction='out'/></method>"
    "    <method name='CanReboot'><arg type='s' name='result' direction='out'/></method>"
    "    <method name='CanHibernate'><arg type='s' name='result' direction='out'/></method>"
    "  </interface>"
    "</node>";

static const char *g_hw1_xml =
    "<node>"
    "  <interface name='org.ktr2.Hardware1'>"
    "    <method name='ApplyPerfConfig'>"
    "      <arg type='u' name='tdp_watts' direction='in'/>"
    "      <arg type='s' name='gpu_level' direction='in'/>"
    "      <arg type='u' name='gpu_mhz' direction='in'/>"
    "      <arg type='s' name='perf_profile' direction='in'/>"
    "      <arg type='u' name='cpu_boost' direction='in'/>"
    "      <arg type='s' name='cpu_gov' direction='in'/>"
    "    </method>"
    "    <method name='SetBrightness'><arg type='u' name='value' direction='in'/></method>"
    "    <method name='SetWifiPowerSave'><arg type='u' name='state' direction='in'/></method>"
    "    <method name='SetTimezone'><arg type='s' name='tz' direction='in'/><arg type='b' name='ok' direction='out'/></method>"
    "    <method name='GetPerfState'>"
    "      <arg type='u' name='tdp_watts' direction='out'/>"
    "      <arg type='s' name='gpu_level' direction='out'/>"
    "      <arg type='u' name='gpu_mhz' direction='out'/>"
    "      <arg type='s' name='perf_profile' direction='out'/>"
    "      <arg type='u' name='cpu_boost' direction='out'/>"
    "      <arg type='s' name='cpu_gov' direction='out'/>"
    "      <arg type='u' name='wifi_ps' direction='out'/>"
    "    </method>"
    "  </interface>"
    "</node>";

static gboolean do_deferred_suspend(gpointer data) {
    (void)data;
    signal_daemon_by_name("ktr2-powerbuttond", SIGUSR1);
    return 0; /* G_SOURCE_REMOVE */
}

static gboolean do_deferred_poweroff(gpointer data) {
    (void)data;
    write_str_file(PATH_NO_RESPAWN, "poweroff\n", 0644);
    write_sysfs_val(PATH_BL, "0");
    sync();
    execl("/bin/busybox", "poweroff", "-f", (char *)NULL);
    _exit(0);
    return 0;
}

static gboolean do_deferred_reboot(gpointer data) {
    (void)data;
    write_str_file(PATH_NO_RESPAWN, "reboot\n", 0644);
    write_sysfs_val(PATH_BL, "0");
    sync();
    execl("/bin/busybox", "reboot", "-f", (char *)NULL);
    _exit(0);
    return 0;
}

static void on_login1_method(
    GDBusConnection *conn, const gchar *sender, const gchar *obj_path,
    const gchar *iface, const gchar *method, GVariant *params,
    GDBusMethodInvocation *inv, gpointer ud)
{
    (void)sender; (void)obj_path; (void)iface; (void)params; (void)ud;
    if (strcmp(method, "Suspend") == 0 ||
        strcmp(method, "Hibernate") == 0 ||
        strcmp(method, "HybridSleep") == 0 ||
        strcmp(method, "SuspendThenHibernate") == 0) {
        fprintf(stderr, "ktr2-steamos-manager: login1.%s -> triggering handheld sleep\n", method);
        fflush(stderr);
        p_g_dbus_method_invocation_return_value(inv, p_g_variant_new("()"));
        p_g_dbus_connection_flush_sync(conn, NULL, NULL);
        p_g_timeout_add(150, do_deferred_suspend, NULL);
        return;
    }
    if (strcmp(method, "PowerOff") == 0) {
        fprintf(stderr, "ktr2-steamos-manager: login1.PowerOff -> shutting down Q10\n");
        fflush(stderr);
        p_g_dbus_method_invocation_return_value(inv, p_g_variant_new("()"));
        p_g_dbus_connection_flush_sync(conn, NULL, NULL);
        p_g_timeout_add(250, do_deferred_poweroff, NULL);
        return;
    }
    if (strcmp(method, "Reboot") == 0) {
        fprintf(stderr, "ktr2-steamos-manager: login1.Reboot -> rebooting Q10\n");
        fflush(stderr);
        p_g_dbus_method_invocation_return_value(inv, p_g_variant_new("()"));
        p_g_dbus_connection_flush_sync(conn, NULL, NULL);
        p_g_timeout_add(250, do_deferred_reboot, NULL);
        return;
    }
    if (strcmp(method, "CanSuspend") == 0 ||
        strcmp(method, "CanPowerOff") == 0 ||
        strcmp(method, "CanReboot") == 0) {
        p_g_dbus_method_invocation_return_value(inv, p_g_variant_new("(s)", "yes"));
        return;
    }
    if (strcmp(method, "CanHibernate") == 0) {
        p_g_dbus_method_invocation_return_value(inv, p_g_variant_new("(s)", "no"));
        return;
    }
    p_g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", "Unsupported");
}

static int valid_tz_name(const char *tz) {
    if (!tz || !*tz || strlen(tz) > 64 || tz[0] == '/' || strstr(tz, ".."))
        return 0;
    for (const char *p = tz; *p; p++) {
        if (!(isalnum((unsigned char)*p) || *p == '_' || *p == '-' || *p == '+' || *p == '/'))
            return 0;
    }
    char zp[128];
    snprintf(zp, sizeof(zp), "/usr/share/zoneinfo/%s", tz);
    struct stat st;
    return (stat(zp, &st) == 0 && S_ISREG(st.st_mode));
}

static void on_hw1_method(
    GDBusConnection *conn, const gchar *sender, const gchar *obj_path,
    const gchar *iface, const gchar *method, GVariant *params,
    GDBusMethodInvocation *inv, gpointer ud)
{
    (void)conn; (void)sender; (void)obj_path; (void)iface; (void)ud;
    if (strcmp(method, "ApplyPerfConfig") == 0) {
        guint tdp = 10, mhz = 1050, boost = 1;
        const gchar *glevel = NULL, *prof = NULL, *gov = NULL;
        p_g_variant_get(params, "(u&su&su&s)", &tdp, &glevel, &mhz, &prof, &boost, &gov);
        if (tdp < 3) tdp = 3;
        if (tdp > 10) tdp = 10;
        if (mhz < 286) mhz = 286;
        if (mhz > 1050) mhz = 1050;
        g_state.tdp_watts = tdp;
        if (glevel && (strcmp(glevel, "manual") == 0 || strcmp(glevel, "auto") == 0))
            snprintf(g_state.gpu_level, sizeof(g_state.gpu_level), "%s", glevel);
        g_state.gpu_mhz = mhz;
        if (prof && (strcmp(prof, "power-saver") == 0 || strcmp(prof, "balanced") == 0 || strcmp(prof, "performance") == 0))
            snprintf(g_state.perf_profile, sizeof(g_state.perf_profile), "%s", prof);
        g_state.cpu_boost = boost ? 1 : 0;
        if (gov && (strcmp(gov, "powersave") == 0 || strcmp(gov, "schedutil") == 0 || strcmp(gov, "performance") == 0))
            snprintf(g_state.cpu_gov, sizeof(g_state.cpu_gov), "%s", gov);

        save_perf_conf(&g_state);
        signal_daemon_by_name("ktr2-boostd", SIGUSR1);
        fprintf(stderr, "ktr2-steamos-manager: applied perf tdp=%uW gpu=%s@%uMHz profile=%s boost=%u\n",
                g_state.tdp_watts, g_state.gpu_level, g_state.gpu_mhz, g_state.perf_profile, g_state.cpu_boost);
        fflush(stderr);
        p_g_dbus_method_invocation_return_value(inv, p_g_variant_new("()"));
        return;
    }
    if (strcmp(method, "SetBrightness") == 0) {
        guint val = 1637;
        p_g_variant_get(params, "(u)", &val);
        if (val < 20) val = 20;
        if (val > 2047) val = 2047;
        char b[24];
        snprintf(b, sizeof(b), "%u", val);
        write_sysfs_val(PATH_BL, b);
        snprintf(b, sizeof(b), "%u\n", val);
        write_str_file(PATH_SAVED_BL, b, 0644);
        p_g_dbus_method_invocation_return_value(inv, p_g_variant_new("()"));
        return;
    }
    if (strcmp(method, "SetWifiPowerSave") == 0) {
        guint st = 0;
        p_g_variant_get(params, "(u)", &st);
        g_state.wifi_ps = st ? 1 : 0;
        save_perf_conf(&g_state);
        int rc = system(g_state.wifi_ps
                        ? "iw dev wlan0 set power_save on >/dev/null 2>&1"
                        : "iw dev wlan0 set power_save off >/dev/null 2>&1");
        (void)rc;
        p_g_dbus_method_invocation_return_value(inv, p_g_variant_new("()"));
        return;
    }
    if (strcmp(method, "SetTimezone") == 0) {
        const gchar *tz = NULL;
        p_g_variant_get(params, "(&s)", &tz);
        gboolean ok = 0;
        if (valid_tz_name(tz)) {
            char b[80];
            snprintf(b, sizeof(b), "%s\n", tz);
            write_str_file("/run/ktr2/timezone", b, 0644);
            ok = 1;
        }
        p_g_dbus_method_invocation_return_value(inv, p_g_variant_new("(b)", ok));
        return;
    }
    if (strcmp(method, "GetPerfState") == 0) {
        p_g_dbus_method_invocation_return_value(
            inv,
            p_g_variant_new("(usususu)",
                            g_state.tdp_watts, g_state.gpu_level, g_state.gpu_mhz,
                            g_state.perf_profile, g_state.cpu_boost, g_state.cpu_gov,
                            g_state.wifi_ps));
        return;
    }
    p_g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", "Unsupported");
}

static void on_sys_bus_acquired(GDBusConnection *conn, const gchar *name, gpointer ud) {
    (void)ud;
    static int registered = 0;
    if (registered) return;
    registered = 1;

    GError *err = NULL;
    GDBusNodeInfo *n_login = p_g_dbus_node_info_new_for_xml(g_login1_xml, &err);
    if (n_login) {
        static const GDBusInterfaceVTable vt_login = { on_login1_method, NULL, NULL, {0} };
        p_g_dbus_connection_register_object(
            conn, "/org/freedesktop/login1", n_login->interfaces[0], &vt_login, NULL, NULL, NULL);
    }
    GDBusNodeInfo *n_hw = p_g_dbus_node_info_new_for_xml(g_hw1_xml, &err);
    if (n_hw) {
        static const GDBusInterfaceVTable vt_hw = { on_hw1_method, NULL, NULL, {0} };
        p_g_dbus_connection_register_object(
            conn, "/org/ktr2/Hardware1", n_hw->interfaces[0], &vt_hw, NULL, NULL, NULL);
    }
    fprintf(stderr, "ktr2-steamos-manager(--system): registered login1 & Hardware1 (bus=%s)\n", name);
    fflush(stderr);
}

/* =========================================================================
 * SESSION MODE (--session, runs as UID 1000 inside ktr2-game-mode)
 * ========================================================================= */

static const char *g_objmgr_xml =
    "<node>"
    "  <interface name='org.freedesktop.DBus.ObjectManager'>"
    "    <method name='GetManagedObjects'>"
    "      <arg type='a{oa{sa{sv}}}' name='objpath_interfaces_and_properties' direction='out'/>"
    "    </method>"
    "    <signal name='InterfacesAdded'>"
    "      <arg type='o' name='object_path'/>"
    "      <arg type='a{sa{sv}}' name='interfaces_and_properties'/>"
    "    </signal>"
    "    <signal name='InterfacesRemoved'>"
    "      <arg type='o' name='object_path'/>"
    "      <arg type='as' name='interfaces'/>"
    "    </signal>"
    "  </interface>"
    "</node>";

static const char *g_steamos_child_xml =
    "<node>"
    "  <interface name='com.steampowered.SteamOSManager1.Manager2'>"
    "    <method name='ReloadConfig'/>"
    "    <property name='DeviceModel' type='(ss)' access='read'/>"
    "  </interface>"
    "  <interface name='com.steampowered.SteamOSManager1.TdpLimit1'>"
    "    <property name='TdpLimit' type='u' access='readwrite'/>"
    "    <property name='TdpLimitMin' type='u' access='read'/>"
    "    <property name='TdpLimitMax' type='u' access='read'/>"
    "  </interface>"
    "  <interface name='com.steampowered.SteamOSManager1.GpuPerformanceLevel1'>"
    "    <property name='AvailableGpuPerformanceLevels' type='as' access='read'/>"
    "    <property name='GpuPerformanceLevel' type='s' access='readwrite'/>"
    "    <property name='ManualGpuClock' type='u' access='readwrite'/>"
    "    <property name='ManualGpuClockMin' type='u' access='read'/>"
    "    <property name='ManualGpuClockMax' type='u' access='read'/>"
    "  </interface>"
    "  <interface name='com.steampowered.SteamOSManager1.PerformanceProfile1'>"
    "    <property name='AvailablePerformanceProfiles' type='as' access='read'/>"
    "    <property name='PerformanceProfile' type='s' access='readwrite'/>"
    "    <property name='SuggestedDefaultPerformanceProfile' type='s' access='read'/>"
    "  </interface>"
    "  <interface name='com.steampowered.SteamOSManager1.CpuBoost1'>"
    "    <property name='CpuBoostState' type='u' access='readwrite'/>"
    "  </interface>"
    "  <interface name='com.steampowered.SteamOSManager1.CpuScaling1'>"
    "    <property name='AvailableCpuScalingGovernors' type='as' access='read'/>"
    "    <property name='CpuScalingGovernor' type='s' access='readwrite'/>"
    "  </interface>"
    "  <interface name='com.steampowered.SteamOSManager1.WifiPowerManagement1'>"
    "    <property name='WifiPowerManagementState' type='u' access='readwrite'/>"
    "  </interface>"
    "  <interface name='com.steampowered.SteamOSManager1.FanControl1'>"
    "    <property name='FanControlState' type='u' access='readwrite'/>"
    "  </interface>"
    "  <interface name='com.steampowered.SteamOSManager1.SessionManagement1'>"
    "    <method name='SwitchToDesktopMode'/>"
    "    <method name='SwitchToGameMode'/>"
    "    <method name='SwitchToLoginMode'><arg type='s' name='type' direction='in'/></method>"
    "    <method name='SwitchToDesktopSession'><arg type='s' name='sessions' direction='in'/></method>"
    "    <method name='ValidDesktopSessions'><arg type='as' name='sessions' direction='out'/></method>"
    "    <method name='CleanTemporarySessions'/>"
    "    <property name='DefaultDesktopSession' type='s' access='readwrite'/>"
    "    <property name='DefaultLoginMode' type='s' access='readwrite'/>"
    "  </interface>"
    "</node>";

static void sync_perf_to_system_bus(void) {
    if (!g_sys_client)
        g_sys_client = p_g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    if (!g_sys_client)
        return;
    GVariant *res = p_g_dbus_connection_call_sync(
        g_sys_client,
        "org.ktr2.Hardware1",
        "/org/ktr2/Hardware1",
        "org.ktr2.Hardware1",
        "ApplyPerfConfig",
        p_g_variant_new("(ususus)",
                        g_state.tdp_watts, g_state.gpu_level, g_state.gpu_mhz,
                        g_state.perf_profile, g_state.cpu_boost, g_state.cpu_gov),
        NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
    if (res) p_g_variant_unref(res);
}

static void sync_wifi_ps_to_system_bus(void) {
    if (!g_sys_client)
        g_sys_client = p_g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    if (!g_sys_client)
        return;
    GVariant *res = p_g_dbus_connection_call_sync(
        g_sys_client,
        "org.ktr2.Hardware1",
        "/org/ktr2/Hardware1",
        "org.ktr2.Hardware1",
        "SetWifiPowerSave",
        p_g_variant_new("(u)", g_state.wifi_ps),
        NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
    if (res) p_g_variant_unref(res);
}

static void emit_prop_changed(const char *iface, const char *prop, GVariant *val) {
    if (!g_sess_conn) return;
    GVariantBuilder *b_chg = p_g_variant_builder_new((const GVariantType *)"a{sv}");
    GVariantBuilder *b_inv = p_g_variant_builder_new((const GVariantType *)"as");
    p_g_variant_builder_add(b_chg, "{sv}", prop, val);
    GVariant *args = p_g_variant_new("(sa{sv}as)", iface, b_chg, b_inv);
    p_g_variant_builder_unref(b_chg);
    p_g_variant_builder_unref(b_inv);
    p_g_dbus_connection_emit_signal(
        g_sess_conn, NULL, "/com/steampowered/SteamOSManager1",
        "org.freedesktop.DBus.Properties", "PropertiesChanged", args, NULL);
}

static GVariant *build_all_interfaces_dict(void) {
    static const gchar *const gpu_levels[] = { "auto", "manual", NULL };
    static const gchar *const perf_profs[] = { "power-saver", "balanced", "performance", NULL };
    static const gchar *const cpu_govs[]   = { "powersave", "schedutil", "performance", NULL };

    GVariantBuilder *ifaces = p_g_variant_builder_new((const GVariantType *)"a{sa{sv}}");

    /* Manager2 */
    GVariantBuilder *b = p_g_variant_builder_new((const GVariantType *)"a{sv}");
    p_g_variant_builder_add(b, "{sv}", "DeviceModel", p_g_variant_new("(ss)", "KT Pocket", "KTR2 Q10"));
    p_g_variant_builder_add(ifaces, "{sa{sv}}", "com.steampowered.SteamOSManager1.Manager2", b);
    p_g_variant_builder_unref(b);

    /* TdpLimit1 */
    b = p_g_variant_builder_new((const GVariantType *)"a{sv}");
    p_g_variant_builder_add(b, "{sv}", "TdpLimit", p_g_variant_new_uint32(g_state.tdp_watts));
    p_g_variant_builder_add(b, "{sv}", "TdpLimitMin", p_g_variant_new_uint32(3));
    p_g_variant_builder_add(b, "{sv}", "TdpLimitMax", p_g_variant_new_uint32(10));
    p_g_variant_builder_add(ifaces, "{sa{sv}}", "com.steampowered.SteamOSManager1.TdpLimit1", b);
    p_g_variant_builder_unref(b);

    /* GpuPerformanceLevel1 */
    b = p_g_variant_builder_new((const GVariantType *)"a{sv}");
    p_g_variant_builder_add(b, "{sv}", "AvailableGpuPerformanceLevels", p_g_variant_new_strv(gpu_levels, -1));
    p_g_variant_builder_add(b, "{sv}", "GpuPerformanceLevel", p_g_variant_new_string(g_state.gpu_level));
    p_g_variant_builder_add(b, "{sv}", "ManualGpuClock", p_g_variant_new_uint32(g_state.gpu_mhz));
    p_g_variant_builder_add(b, "{sv}", "ManualGpuClockMin", p_g_variant_new_uint32(300));
    p_g_variant_builder_add(b, "{sv}", "ManualGpuClockMax", p_g_variant_new_uint32(1050));
    p_g_variant_builder_add(ifaces, "{sa{sv}}", "com.steampowered.SteamOSManager1.GpuPerformanceLevel1", b);
    p_g_variant_builder_unref(b);

    /* PerformanceProfile1 */
    b = p_g_variant_builder_new((const GVariantType *)"a{sv}");
    p_g_variant_builder_add(b, "{sv}", "AvailablePerformanceProfiles", p_g_variant_new_strv(perf_profs, -1));
    p_g_variant_builder_add(b, "{sv}", "PerformanceProfile", p_g_variant_new_string(g_state.perf_profile));
    p_g_variant_builder_add(b, "{sv}", "SuggestedDefaultPerformanceProfile", p_g_variant_new_string("performance"));
    p_g_variant_builder_add(ifaces, "{sa{sv}}", "com.steampowered.SteamOSManager1.PerformanceProfile1", b);
    p_g_variant_builder_unref(b);

    /* CpuBoost1 */
    b = p_g_variant_builder_new((const GVariantType *)"a{sv}");
    p_g_variant_builder_add(b, "{sv}", "CpuBoostState", p_g_variant_new_uint32(g_state.cpu_boost));
    p_g_variant_builder_add(ifaces, "{sa{sv}}", "com.steampowered.SteamOSManager1.CpuBoost1", b);
    p_g_variant_builder_unref(b);

    /* CpuScaling1 */
    b = p_g_variant_builder_new((const GVariantType *)"a{sv}");
    p_g_variant_builder_add(b, "{sv}", "AvailableCpuScalingGovernors", p_g_variant_new_strv(cpu_govs, -1));
    p_g_variant_builder_add(b, "{sv}", "CpuScalingGovernor", p_g_variant_new_string(g_state.cpu_gov));
    p_g_variant_builder_add(ifaces, "{sa{sv}}", "com.steampowered.SteamOSManager1.CpuScaling1", b);
    p_g_variant_builder_unref(b);

    /* WifiPowerManagement1 */
    b = p_g_variant_builder_new((const GVariantType *)"a{sv}");
    p_g_variant_builder_add(b, "{sv}", "WifiPowerManagementState", p_g_variant_new_uint32(g_state.wifi_ps));
    p_g_variant_builder_add(ifaces, "{sa{sv}}", "com.steampowered.SteamOSManager1.WifiPowerManagement1", b);
    p_g_variant_builder_unref(b);

    /* FanControl1 */
    b = p_g_variant_builder_new((const GVariantType *)"a{sv}");
    p_g_variant_builder_add(b, "{sv}", "FanControlState", p_g_variant_new_uint32(g_state.fan_ctrl));
    p_g_variant_builder_add(ifaces, "{sa{sv}}", "com.steampowered.SteamOSManager1.FanControl1", b);
    p_g_variant_builder_unref(b);

    /* SessionManagement1 (pure handheld: ValidDesktopSessions=[], DefaultLoginMode="game") */
    b = p_g_variant_builder_new((const GVariantType *)"a{sv}");
    p_g_variant_builder_add(b, "{sv}", "DefaultDesktopSession", p_g_variant_new_string(""));
    p_g_variant_builder_add(b, "{sv}", "DefaultLoginMode", p_g_variant_new_string("game"));
    p_g_variant_builder_add(ifaces, "{sa{sv}}", "com.steampowered.SteamOSManager1.SessionManagement1", b);
    p_g_variant_builder_unref(b);

    GVariant *ret = p_g_variant_builder_end(ifaces);
    p_g_variant_builder_unref(ifaces);
    return ret;
}

static void on_objmgr_method(
    GDBusConnection *conn, const gchar *sender, const gchar *obj_path,
    const gchar *iface, const gchar *method, GVariant *params,
    GDBusMethodInvocation *inv, gpointer ud)
{
    (void)conn; (void)sender; (void)obj_path; (void)iface; (void)params; (void)ud;
    if (strcmp(method, "GetManagedObjects") == 0) {
        GVariantBuilder *objs = p_g_variant_builder_new((const GVariantType *)"a{oa{sa{sv}}}");
        p_g_variant_builder_add(objs, "{o@a{sa{sv}}}",
                                "/com/steampowered/SteamOSManager1",
                                build_all_interfaces_dict());
        GVariant *out = p_g_variant_new("(@a{oa{sa{sv}}})", p_g_variant_builder_end(objs));
        p_g_variant_builder_unref(objs);
        p_g_dbus_method_invocation_return_value(inv, out);
        return;
    }
    p_g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", "Unsupported");
}

static void on_steamos_method(
    GDBusConnection *conn, const gchar *sender, const gchar *obj_path,
    const gchar *iface, const gchar *method, GVariant *params,
    GDBusMethodInvocation *inv, gpointer ud)
{
    (void)conn; (void)sender; (void)obj_path; (void)iface; (void)params; (void)ud;
    if (strcmp(method, "ReloadConfig") == 0 ||
        strcmp(method, "SwitchToGameMode") == 0 ||
        strcmp(method, "CleanTemporarySessions") == 0) {
        p_g_dbus_method_invocation_return_value(inv, p_g_variant_new("()"));
        return;
    }
    if (strcmp(method, "ValidDesktopSessions") == 0) {
        static const gchar *const empty[] = { NULL };
        p_g_dbus_method_invocation_return_value(
            inv, p_g_variant_new("(@as)", p_g_variant_new_strv(empty, 0)));
        return;
    }
    if (strcmp(method, "SwitchToDesktopMode") == 0 ||
        strcmp(method, "SwitchToDesktopSession") == 0 ||
        strcmp(method, "SwitchToLoginMode") == 0) {
        /* Pure handheld mode: cleanly decline desktop switch so Steam stays in GamepadUI */
        p_g_dbus_method_invocation_return_dbus_error(
            inv, "com.steampowered.SteamOSManager1.Error.Unsupported",
            "Desktop mode is disabled on Q10 handheld system");
        return;
    }
    p_g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", "Unsupported");
}

static GVariant *on_steamos_get_prop(
    GDBusConnection *conn, const gchar *sender, const gchar *obj_path,
    const gchar *iface, const gchar *prop, GError **error, gpointer ud)
{
    (void)conn; (void)sender; (void)obj_path; (void)iface; (void)error; (void)ud;
    static const gchar *const gpu_levels[] = { "auto", "manual", NULL };
    static const gchar *const perf_profs[] = { "power-saver", "balanced", "performance", NULL };
    static const gchar *const cpu_govs[]   = { "powersave", "schedutil", "performance", NULL };

    if (strcmp(prop, "DeviceModel") == 0)
        return p_g_variant_new("(ss)", "KT Pocket", "KTR2 Q10");
    if (strcmp(prop, "TdpLimit") == 0)
        return p_g_variant_new_uint32(g_state.tdp_watts);
    if (strcmp(prop, "TdpLimitMin") == 0)
        return p_g_variant_new_uint32(3);
    if (strcmp(prop, "TdpLimitMax") == 0)
        return p_g_variant_new_uint32(10);
    if (strcmp(prop, "AvailableGpuPerformanceLevels") == 0)
        return p_g_variant_new_strv(gpu_levels, -1);
    if (strcmp(prop, "GpuPerformanceLevel") == 0)
        return p_g_variant_new_string(g_state.gpu_level);
    if (strcmp(prop, "ManualGpuClock") == 0)
        return p_g_variant_new_uint32(g_state.gpu_mhz);
    if (strcmp(prop, "ManualGpuClockMin") == 0)
        return p_g_variant_new_uint32(300);
    if (strcmp(prop, "ManualGpuClockMax") == 0)
        return p_g_variant_new_uint32(1050);
    if (strcmp(prop, "AvailablePerformanceProfiles") == 0)
        return p_g_variant_new_strv(perf_profs, -1);
    if (strcmp(prop, "PerformanceProfile") == 0)
        return p_g_variant_new_string(g_state.perf_profile);
    if (strcmp(prop, "SuggestedDefaultPerformanceProfile") == 0)
        return p_g_variant_new_string("performance");
    if (strcmp(prop, "CpuBoostState") == 0)
        return p_g_variant_new_uint32(g_state.cpu_boost);
    if (strcmp(prop, "AvailableCpuScalingGovernors") == 0)
        return p_g_variant_new_strv(cpu_govs, -1);
    if (strcmp(prop, "CpuScalingGovernor") == 0)
        return p_g_variant_new_string(g_state.cpu_gov);
    if (strcmp(prop, "WifiPowerManagementState") == 0)
        return p_g_variant_new_uint32(g_state.wifi_ps);
    if (strcmp(prop, "FanControlState") == 0)
        return p_g_variant_new_uint32(g_state.fan_ctrl);
    if (strcmp(prop, "DefaultDesktopSession") == 0)
        return p_g_variant_new_string("");
    if (strcmp(prop, "DefaultLoginMode") == 0)
        return p_g_variant_new_string("game");
    return NULL;
}

static gboolean on_steamos_set_prop(
    GDBusConnection *conn, const gchar *sender, const gchar *obj_path,
    const gchar *iface, const gchar *prop, GVariant *val, GError **error, gpointer ud)
{
    (void)conn; (void)sender; (void)obj_path; (void)error; (void)ud;
    if (strcmp(prop, "TdpLimit") == 0) {
        guint w = p_g_variant_get_uint32(val);
        if (w < 3) w = 3;
        if (w > 10) w = 10;
        g_state.tdp_watts = w;
        sync_perf_to_system_bus();
        emit_prop_changed(iface, prop, p_g_variant_new_uint32(w));
        return 1;
    }
    if (strcmp(prop, "GpuPerformanceLevel") == 0) {
        const gchar *s = p_g_variant_get_string(val, NULL);
        if (s && (strcmp(s, "manual") == 0 || strcmp(s, "auto") == 0)) {
            snprintf(g_state.gpu_level, sizeof(g_state.gpu_level), "%s", s);
            sync_perf_to_system_bus();
            emit_prop_changed(iface, prop, p_g_variant_new_string(g_state.gpu_level));
        }
        return 1;
    }
    if (strcmp(prop, "ManualGpuClock") == 0) {
        guint mhz = p_g_variant_get_uint32(val);
        if (mhz < 300) mhz = 300;
        if (mhz > 1050) mhz = 1050;
        g_state.gpu_mhz = mhz;
        sync_perf_to_system_bus();
        emit_prop_changed(iface, prop, p_g_variant_new_uint32(mhz));
        return 1;
    }
    if (strcmp(prop, "PerformanceProfile") == 0) {
        const gchar *s = p_g_variant_get_string(val, NULL);
        if (s && (strcmp(s, "power-saver") == 0 || strcmp(s, "balanced") == 0 || strcmp(s, "performance") == 0)) {
            snprintf(g_state.perf_profile, sizeof(g_state.perf_profile), "%s", s);
            sync_perf_to_system_bus();
            emit_prop_changed(iface, prop, p_g_variant_new_string(g_state.perf_profile));
        }
        return 1;
    }
    if (strcmp(prop, "CpuBoostState") == 0) {
        g_state.cpu_boost = p_g_variant_get_uint32(val) ? 1 : 0;
        sync_perf_to_system_bus();
        emit_prop_changed(iface, prop, p_g_variant_new_uint32(g_state.cpu_boost));
        return 1;
    }
    if (strcmp(prop, "CpuScalingGovernor") == 0) {
        const gchar *s = p_g_variant_get_string(val, NULL);
        if (s && (strcmp(s, "powersave") == 0 || strcmp(s, "schedutil") == 0 || strcmp(s, "performance") == 0)) {
            snprintf(g_state.cpu_gov, sizeof(g_state.cpu_gov), "%s", s);
            sync_perf_to_system_bus();
            emit_prop_changed(iface, prop, p_g_variant_new_string(g_state.cpu_gov));
        }
        return 1;
    }
    if (strcmp(prop, "WifiPowerManagementState") == 0) {
        g_state.wifi_ps = p_g_variant_get_uint32(val) ? 1 : 0;
        sync_wifi_ps_to_system_bus();
        emit_prop_changed(iface, prop, p_g_variant_new_uint32(g_state.wifi_ps));
        return 1;
    }
    if (strcmp(prop, "FanControlState") == 0) {
        g_state.fan_ctrl = p_g_variant_get_uint32(val) ? 1 : 0;
        emit_prop_changed(iface, prop, p_g_variant_new_uint32(g_state.fan_ctrl));
        return 1;
    }
    if (strcmp(prop, "DefaultDesktopSession") == 0 || strcmp(prop, "DefaultLoginMode") == 0) {
        return 1;
    }
    return 1;
}

static void on_sess_bus_acquired(GDBusConnection *conn, const gchar *name, gpointer ud) {
    (void)name; (void)ud;
    g_sess_conn = conn;
    load_perf_conf_file(PATH_PERF_RUN, &g_state);

    GDBusNodeInfo *n_mgr = p_g_dbus_node_info_new_for_xml(g_objmgr_xml, NULL);
    if (n_mgr) {
        static const GDBusInterfaceVTable vt_mgr = { on_objmgr_method, NULL, NULL, {0} };
        p_g_dbus_connection_register_object(conn, "/", n_mgr->interfaces[0], &vt_mgr, NULL, NULL, NULL);
    }

    GDBusNodeInfo *n_child = p_g_dbus_node_info_new_for_xml(g_steamos_child_xml, NULL);
    if (n_child) {
        static const GDBusInterfaceVTable vt_child = { on_steamos_method, on_steamos_get_prop, on_steamos_set_prop, {0} };
        for (int i = 0; n_child->interfaces && n_child->interfaces[i]; i++) {
            p_g_dbus_connection_register_object(
                conn, "/com/steampowered/SteamOSManager1", n_child->interfaces[i],
                &vt_child, NULL, NULL, NULL);
        }
    }
}

static void on_sess_name_acquired(GDBusConnection *conn, const gchar *name, gpointer ud) {
    (void)ud;
    /* Emit InterfacesAdded on / so an already-running Steam client dynamically binds */
    GVariant *args = p_g_variant_new("(o@a{sa{sv}})",
                                     "/com/steampowered/SteamOSManager1",
                                     build_all_interfaces_dict());
    p_g_dbus_connection_emit_signal(
        conn, NULL, "/", "org.freedesktop.DBus.ObjectManager",
        "InterfacesAdded", args, NULL);
    fprintf(stderr, "ktr2-steamos-manager(--session): acquired %s & announced ObjectManager\n", name);
    fflush(stderr);
}

int main(int argc, char **argv) {
    int sys_mode = 0;
    if (argc >= 2 && strcmp(argv[1], "--system") == 0) {
        sys_mode = 1;
    } else if (argc >= 2 && strcmp(argv[1], "--session") == 0) {
        sys_mode = 0;
    } else {
        fprintf(stderr, "Usage: %s --system | --session\n", argv[0]);
        return 2;
    }

    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    signal(SIGPIPE, SIG_IGN);

    if (load_glib_gio() != 0)
        return 1;

    load_perf_conf_file(PATH_PERF_SAVE, &g_state);
    load_perf_conf_file(PATH_PERF_RUN, &g_state);
    if (sys_mode) {
        save_perf_conf(&g_state);
    }

    g_loop = p_g_main_loop_new(NULL, 0);
    int flags = G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT | G_BUS_NAME_OWNER_FLAGS_REPLACE;

    if (sys_mode) {
        p_g_bus_own_name(G_BUS_TYPE_SYSTEM, "org.freedesktop.login1", flags,
                         on_sys_bus_acquired, NULL, NULL, NULL, NULL);
        p_g_bus_own_name(G_BUS_TYPE_SYSTEM, "org.ktr2.Hardware1", flags,
                         on_sys_bus_acquired, NULL, NULL, NULL, NULL);
    } else {
        p_g_bus_own_name(G_BUS_TYPE_SESSION, "com.steampowered.SteamOSManager1", flags,
                         on_sess_bus_acquired, on_sess_name_acquired, NULL, NULL, NULL);
    }

    p_g_main_loop_run(g_loop);
    return 0;
}
