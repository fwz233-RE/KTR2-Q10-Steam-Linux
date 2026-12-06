/*
 * ktr2-kms-handoff — Root one-shot DRM master + PM socket FD handoff helper.
 *
 * Opens /dev/dri/card0 as DRM master and binds /run/ktr2/weston-pm.sock (0600),
 * then serves a single SCM_RIGHTS connection on <handoff_sock> (owned by UID/GID
 * 1000, mode 0600) to pass [drm_master_fd, pm_listen_fd] to unprivileged
 * gamescope (--backend ktr2kms), and exits immediately.
 *
 * Keeps /dev/dri/card0 and /run/ktr2/weston-pm.sock strictly root-only (0600)
 * while remaining immune to dbus-run-session / setpriv FD closing.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define PM_SOCK_PATH "/run/ktr2/weston-pm.sock"
#define DRM_IOCTL_SET_MASTER 0x641e

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

static int bind_unix_listen(const char *path, uid_t uid, gid_t gid, mode_t mode) {
    unlink(path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        fprintf(stderr, "ktr2-kms-handoff: socket(%s) failed: %s\n", path, strerror(errno));
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        errno = ENAMETOOLONG;
        return -1;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "ktr2-kms-handoff: bind(%s) failed: %s\n", path, strerror(errno));
        close(fd);
        return -1;
    }
    if (chown(path, uid, gid) < 0) {
        fprintf(stderr, "ktr2-kms-handoff: chown(%s) failed: %s\n", path, strerror(errno));
        close(fd);
        unlink(path);
        return -1;
    }
    if (chmod(path, mode) < 0) {
        fprintf(stderr, "ktr2-kms-handoff: chmod(%s) failed: %s\n", path, strerror(errno));
        close(fd);
        unlink(path);
        return -1;
    }
    if (listen(fd, 4) < 0) {
        fprintf(stderr, "ktr2-kms-handoff: listen(%s) failed: %s\n", path, strerror(errno));
        close(fd);
        unlink(path);
        return -1;
    }
    return fd;
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s <handoff_sock> <uid> <gid> [timeout_s]\n", argv[0]);
        return 2;
    }
    const char *handoff_sock = argv[1];
    uid_t uid = (uid_t)strtoul(argv[2], NULL, 10);
    gid_t gid = (gid_t)strtoul(argv[3], NULL, 10);
    int timeout_s = (argc >= 5) ? atoi(argv[4]) : 30;
    if (timeout_s <= 0) timeout_s = 30;

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    int drm_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (drm_fd < 0) {
        fprintf(stderr, "ktr2-kms-handoff: open(/dev/dri/card0) failed: %s\n", strerror(errno));
        return 1;
    }
    if (ioctl(drm_fd, DRM_IOCTL_SET_MASTER, 0) < 0) {
        fprintf(stderr, "ktr2-kms-handoff: DRM_IOCTL_SET_MASTER failed: %s (is weston still running?)\n", strerror(errno));
        close(drm_fd);
        return 1;
    }

    mkdir("/run/ktr2", 0755);
    int pm_fd = bind_unix_listen(PM_SOCK_PATH, 0, 0, 0600);
    if (pm_fd < 0) {
        close(drm_fd);
        return 1;
    }

    int hfd = bind_unix_listen(handoff_sock, uid, gid, 0600);
    if (hfd < 0) {
        close(pm_fd);
        unlink(PM_SOCK_PATH);
        close(drm_fd);
        return 1;
    }

    fprintf(stderr, "ktr2-kms-handoff: ready sock=%s drm_fd=%d pm_fd=%d\n", handoff_sock, drm_fd, pm_fd);
    fflush(stderr);

    struct pollfd pfd = { .fd = hfd, .events = POLLIN, .revents = 0 };
    int pr = poll(&pfd, 1, timeout_s * 1000);
    if (pr <= 0 || g_stop) {
        fprintf(stderr, "ktr2-kms-handoff: timed out or interrupted waiting for gamescope (pr=%d)\n", pr);
        unlink(handoff_sock);
        close(hfd);
        close(pm_fd);
        unlink(PM_SOCK_PATH);
        close(drm_fd);
        return 1;
    }

    int cfd = accept4(hfd, NULL, NULL, SOCK_CLOEXEC);
    if (cfd < 0) {
        fprintf(stderr, "ktr2-kms-handoff: accept4 failed: %s\n", strerror(errno));
        unlink(handoff_sock);
        close(hfd);
        close(pm_fd);
        close(drm_fd);
        return 1;
    }

    char byte = 'K';
    struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
    union {
        char buf[CMSG_SPACE(sizeof(int) * 2)];
        struct cmsghdr align;
    } u;
    memset(&u, 0, sizeof(u));
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = u.buf;
    msg.msg_controllen = sizeof(u.buf);

    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int) * 2);
    int send_fds[2] = { drm_fd, pm_fd };
    memcpy(CMSG_DATA(cmsg), send_fds, sizeof(send_fds));

    ssize_t n = sendmsg(cfd, &msg, 0);
    int saved_err = errno;
    close(cfd);
    unlink(handoff_sock);
    close(hfd);
    close(pm_fd);
    close(drm_fd);

    if (n <= 0) {
        fprintf(stderr, "ktr2-kms-handoff: sendmsg failed: %s\n", strerror(saved_err));
        return 1;
    }
    fprintf(stderr, "ktr2-kms-handoff: handed off drm_master + pm_listen cleanly\n");
    return 0;
}
