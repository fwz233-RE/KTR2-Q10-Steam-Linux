/*
 * ktr2-weston-pm.so — Minimal Weston 13 module for synchronous DRM DPMS sleep/wake.
 *
 * Listens on Unix domain socket /run/ktr2/weston-pm.sock inside Weston's own
 * wl_event_loop so ktr2-powerbuttond can cleanly turn CRTC0 OFF (releasing
 * mediatek-drm's disp_crtc0_wakelock and firing mtk_disp_notify BLANK to
 * touch/gamepad MCU/fan/Connsys) BEFORE entering hardware s2idle, and turn
 * CRTC0 back ON upon resume without killing Weston, Gamescope, Steam, or games.
 *
 * Commands (plain ASCII over SOCK_STREAM):
 *   "sleep"     -> weston_compositor_sleep(ec)
 *   "offscreen" -> weston_compositor_offscreen(ec)
 *   "wake"      -> weston_compositor_wake(ec) + weston_compositor_schedule_repaint(ec)
 *   "ping"      -> replies "pong\n"
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define SOCK_PATH "/run/ktr2/weston-pm.sock"
#define WL_EVENT_READABLE 0x01

struct wl_display;
struct wl_event_loop;
struct wl_event_source;
struct weston_compositor;

typedef int (*wl_event_loop_fd_func_t)(int fd, uint32_t mask, void *data);

extern struct wl_event_loop *wl_display_get_event_loop(struct wl_display *display);
extern struct wl_event_source *wl_event_loop_add_fd(struct wl_event_loop *loop,
                                                    int fd, uint32_t mask,
                                                    wl_event_loop_fd_func_t func,
                                                    void *data);
extern void weston_compositor_sleep(struct weston_compositor *compositor);
extern void weston_compositor_offscreen(struct weston_compositor *compositor);
extern void weston_compositor_wake(struct weston_compositor *compositor);
extern void weston_compositor_schedule_repaint(struct weston_compositor *compositor);
extern int weston_log(const char *fmt, ...);

static int g_listen_fd = -1;
static struct wl_event_source *g_ev_src = NULL;

static void write_all(int fd, const char *s) {
    size_t len = strlen(s);
    while (len > 0) {
        ssize_t n = write(fd, s, len);
        if (n <= 0) break;
        s += n;
        len -= (size_t)n;
    }
}

static int on_client_connect(int fd, uint32_t mask, void *data) {
    (void)mask;
    struct weston_compositor *ec = (struct weston_compositor *)data;

    for (;;) {
        int cfd = accept4(fd, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                break;
            break;
        }

        struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        char buf[64];
        ssize_t n = read(cfd, buf, sizeof(buf) - 1);
        if (n > 0) {
            buf[n] = '\0';
            while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
                buf[--n] = '\0';

            if (strcmp(buf, "sleep") == 0) {
                weston_log("ktr2-weston-pm: sleep -> weston_compositor_sleep\n");
                weston_compositor_sleep(ec);
                write_all(cfd, "ok\n");
            } else if (strcmp(buf, "offscreen") == 0) {
                weston_log("ktr2-weston-pm: offscreen -> weston_compositor_offscreen\n");
                weston_compositor_offscreen(ec);
                write_all(cfd, "ok\n");
            } else if (strcmp(buf, "wake") == 0) {
                weston_log("ktr2-weston-pm: wake -> weston_compositor_wake\n");
                weston_compositor_wake(ec);
                weston_compositor_schedule_repaint(ec);
                write_all(cfd, "ok\n");
            } else if (strcmp(buf, "ping") == 0) {
                write_all(cfd, "pong\n");
            } else {
                write_all(cfd, "err unknown\n");
            }
        }
        close(cfd);
    }
    return 0;
}

__attribute__((visibility("default")))
int wet_module_init(struct weston_compositor *ec, int *argc, char *argv[]) {
    (void)argc;
    (void)argv;

    if (!ec)
        return -1;

    /* Verified in Ubuntu 24.04 libweston-13.so.0 / systemd-notify.so:
     * struct weston_compositor has wl_display at byte offset 24 (0x18). */
    struct wl_display *disp = *(struct wl_display **)((char *)ec + 24);
    if (!disp) {
        weston_log("ktr2-weston-pm: ec->wl_display is NULL\n");
        return -1;
    }

    struct wl_event_loop *loop = wl_display_get_event_loop(disp);
    if (!loop) {
        weston_log("ktr2-weston-pm: wl_display_get_event_loop failed\n");
        return -1;
    }

    mkdir("/run/ktr2", 0755);
    unlink(SOCK_PATH);

    int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (sfd < 0) {
        weston_log("ktr2-weston-pm: socket failed: %s\n", strerror(errno));
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", SOCK_PATH);

    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        weston_log("ktr2-weston-pm: bind(%s) failed: %s\n", SOCK_PATH, strerror(errno));
        close(sfd);
        return -1;
    }
    chmod(SOCK_PATH, 0600);

    if (listen(sfd, 4) < 0) {
        weston_log("ktr2-weston-pm: listen failed: %s\n", strerror(errno));
        close(sfd);
        unlink(SOCK_PATH);
        return -1;
    }

    g_ev_src = wl_event_loop_add_fd(loop, sfd, WL_EVENT_READABLE, on_client_connect, ec);
    if (!g_ev_src) {
        weston_log("ktr2-weston-pm: wl_event_loop_add_fd failed\n");
        close(sfd);
        unlink(SOCK_PATH);
        return -1;
    }

    g_listen_fd = sfd;
    weston_log("ktr2-weston-pm: ready on %s\n", SOCK_PATH);
    return 0;
}
