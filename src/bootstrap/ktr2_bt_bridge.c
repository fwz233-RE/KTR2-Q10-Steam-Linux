/*
 * ktr2-bt-bridge — Userspace HCI H4 bridge between MediaTek /dev/stpbt and
 * Linux kernel hci_uart (N_HCI / HCI_UART_H4) over a PTY.
 *
 * Opening /dev/stpbt powers on the MT6637 Bluetooth controller via bt_drv_6878
 * and loads the MediaTek firmware patch. Attaching N_HCI + HCI_UART_H4 on the
 * PTY slave registers a standard Linux kernel hci0 device so BlueZ, Steam, and
 * PipeWire Bluetooth audio (A2DP/HFP) work out of the box.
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
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#ifndef N_HCI
#define N_HCI 15
#endif
#ifndef HCIUARTSETPROTO
#define HCIUARTSETPROTO _IOW('U', 200, int)
#endif
#ifndef HCIUARTSETFLAGS
#define HCIUARTSETFLAGS _IOW('U', 203, unsigned long)
#endif
#define HCI_UART_H4 0

#define HCI_CMD_PKT 0x01
#define HCI_ACL_PKT 0x02
#define HCI_SCO_PKT 0x03
#define HCI_EVT_PKT 0x04
#define HCI_ISO_PKT 0x05

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static int h4_packet_len(const uint8_t *buf, size_t have) {
    if (have == 0)
        return 0;
    switch (buf[0]) {
    case HCI_CMD_PKT:
        if (have < 4)
            return 0;
        return 4 + (int)buf[3];
    case HCI_ACL_PKT:
        if (have < 5)
            return 0;
        return 5 + (int)((uint16_t)buf[3] | ((uint16_t)buf[4] << 8));
    case HCI_SCO_PKT:
        if (have < 4)
            return 0;
        return 4 + (int)buf[3];
    case HCI_EVT_PKT:
        if (have < 3)
            return 0;
        return 3 + (int)buf[2];
    case HCI_ISO_PKT:
        if (have < 5)
            return 0;
        return 5 + (int)(((uint16_t)buf[3] | ((uint16_t)buf[4] << 8)) & 0x3fff);
    default:
        return -1;
    }
}

static ssize_t write_all_retry(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    int retries = 0;
    while (off < len && !g_stop) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n > 0) {
            off += (size_t)n;
            retries = 0;
            continue;
        }
        if (n == 0) {
            if (++retries > 200)
                return -1;
            usleep(1000);
            continue;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT };
            int prc = poll(&pfd, 1, 50);
            if (prc < 0 && errno != EINTR)
                return -1;
            if (++retries > 200)
                return -1;
            continue;
        }
        return -1;
    }
    return (ssize_t)off;
}

static int setup_raw_tty(int fd) {
    struct termios tio;
    if (tcgetattr(fd, &tio) < 0)
        return -1;
    cfmakeraw(&tio);
    tio.c_cflag |= CLOCAL | CREAD;
    tio.c_cflag &= ~CRTSCTS;
    cfsetispeed(&tio, B3000000);
    cfsetospeed(&tio, B3000000);
    if (tcsetattr(fd, TCSANOW, &tio) < 0)
        return -1;
    tcflush(fd, TCIOFLUSH);
    return 0;
}

int main(int argc, char **argv) {
    const char *stpbt_path = (argc > 1 && argv[1][0]) ? argv[1] : "/dev/stpbt";

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    fprintf(stderr, "ktr2-bt-bridge: opening %s...\n", stpbt_path);
    int stp_fd = open(stpbt_path, O_RDWR | O_NOCTTY);
    if (stp_fd < 0) {
        fprintf(stderr, "ktr2-bt-bridge: open(%s) failed: %s\n", stpbt_path, strerror(errno));
        return 1;
    }
    fprintf(stderr, "ktr2-bt-bridge: %s opened (BT powered on)\n", stpbt_path);

    int ptm_fd = posix_openpt(O_RDWR | O_NOCTTY);
    if (ptm_fd < 0) {
        fprintf(stderr, "ktr2-bt-bridge: posix_openpt failed: %s\n", strerror(errno));
        close(stp_fd);
        return 1;
    }
    if (grantpt(ptm_fd) < 0 || unlockpt(ptm_fd) < 0) {
        fprintf(stderr, "ktr2-bt-bridge: grantpt/unlockpt failed: %s\n", strerror(errno));
        close(ptm_fd);
        close(stp_fd);
        return 1;
    }
    char pts_name[128] = {0};
    if (ptsname_r(ptm_fd, pts_name, sizeof(pts_name)) != 0) {
        fprintf(stderr, "ktr2-bt-bridge: ptsname_r failed: %s\n", strerror(errno));
        close(ptm_fd);
        close(stp_fd);
        return 1;
    }

    int pts_fd = open(pts_name, O_RDWR | O_NOCTTY);
    if (pts_fd < 0) {
        fprintf(stderr, "ktr2-bt-bridge: open(%s) failed: %s\n", pts_name, strerror(errno));
        close(ptm_fd);
        close(stp_fd);
        return 1;
    }

    if (setup_raw_tty(pts_fd) < 0) {
        fprintf(stderr, "ktr2-bt-bridge: setup_raw_tty(%s) failed: %s\n", pts_name, strerror(errno));
        close(pts_fd);
        close(ptm_fd);
        close(stp_fd);
        return 1;
    }

    int ldisc = N_HCI;
    if (ioctl(pts_fd, TIOCSETD, &ldisc) < 0) {
        fprintf(stderr, "ktr2-bt-bridge: TIOCSETD(N_HCI) failed: %s (is hci_uart loaded?)\n", strerror(errno));
        close(pts_fd);
        close(ptm_fd);
        close(stp_fd);
        return 1;
    }
    int proto = HCI_UART_H4;
    if (ioctl(pts_fd, HCIUARTSETPROTO, proto) < 0) {
        fprintf(stderr, "ktr2-bt-bridge: HCIUARTSETPROTO(H4) failed: %s\n", strerror(errno));
        close(pts_fd);
        close(ptm_fd);
        close(stp_fd);
        return 1;
    }

    /* Non-blocking on PTY master and /dev/stpbt for clean poll() relay */
    int fl = fcntl(ptm_fd, F_GETFL, 0);
    if (fl >= 0) fcntl(ptm_fd, F_SETFL, fl | O_NONBLOCK);
    fl = fcntl(stp_fd, F_GETFL, 0);
    if (fl >= 0) fcntl(stp_fd, F_SETFL, fl | O_NONBLOCK);

    fprintf(stderr, "ktr2-bt-bridge: attached %s -> N_HCI H4, relaying packets\n", pts_name);
    fflush(stderr);

    uint8_t tx_buf[8192];
    size_t tx_len = 0;
    uint8_t rx_buf[4096];

    while (!g_stop) {
        struct pollfd pfds[2] = {
            { .fd = ptm_fd, .events = POLLIN },
            { .fd = stp_fd, .events = POLLIN },
        };
        int rc = poll(pfds, 2, 500);
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "ktr2-bt-bridge: poll error: %s\n", strerror(errno));
            break;
        }
        if (rc == 0)
            continue;

        /* Kernel hci0 -> PTY master -> frame complete H4 packet -> /dev/stpbt */
        if (pfds[0].revents & POLLIN) {
            for (;;) {
                if (tx_len >= sizeof(tx_buf)) {
                    fprintf(stderr, "ktr2-bt-bridge: tx_buf overflow, resetting\n");
                    tx_len = 0;
                }
                ssize_t n = read(ptm_fd, tx_buf + tx_len, sizeof(tx_buf) - tx_len);
                if (n > 0) {
                    tx_len += (size_t)n;
                    while (tx_len > 0) {
                        int plen = h4_packet_len(tx_buf, tx_len);
                        if (plen < 0) {
                            /* Drop unexpected leading byte */
                            memmove(tx_buf, tx_buf + 1, --tx_len);
                            continue;
                        }
                        if (plen == 0 || (size_t)plen > tx_len)
                            break;
                        /*
                         * MT6637 firmware advertises Read Synchronization Train Parameters
                         * (opcode 0x0c77) in its Supported Commands bitmask, yet rejects it
                         * with Unknown HCI Command (0x01), aborting Linux hci0 init.
                         * Synthesize a benign Command Complete if the kernel ever sends 0x0c77.
                         */
                        if (tx_buf[0] == HCI_CMD_PKT && plen == 4 &&
                            tx_buf[1] == 0x77 && tx_buf[2] == 0x0c) {
                            /* Command Complete for 0x0c77: status=0, interval=0x0080, timeout=0x0002ee00, service_data=0 */
                            static const uint8_t fake_cc[] = {
                                HCI_EVT_PKT, 0x0e, 0x0b, 0x01, 0x77, 0x0c,
                                0x00, 0x80, 0x00, 0x00, 0xee, 0x02, 0x00, 0x00
                            };
                            (void)write_all_retry(ptm_fd, fake_cc, sizeof(fake_cc));
                        } else if (write_all_retry(stp_fd, tx_buf, (size_t)plen) < 0) {
                            fprintf(stderr, "ktr2-bt-bridge: write(/dev/stpbt, %d) failed: %s\n",
                                    plen, strerror(errno));
                            g_stop = 1;
                            break;
                        }
                        if ((size_t)plen < tx_len)
                            memmove(tx_buf, tx_buf + plen, tx_len - (size_t)plen);
                        tx_len -= (size_t)plen;
                    }
                    if (g_stop)
                        break;
                    continue;
                }
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
                    break;
                fprintf(stderr, "ktr2-bt-bridge: ptm read error: %s\n", strerror(errno));
                g_stop = 1;
                break;
            }
        }

        /* /dev/stpbt -> PTY master -> kernel hci0 */
        if (!g_stop && (pfds[1].revents & POLLIN)) {
            for (;;) {
                ssize_t n = read(stp_fd, rx_buf, sizeof(rx_buf));
                if (n > 0) {
                    /*
                     * Quirk: clear unsupported MT6637 bits in Read Local Supported Commands
                     * (Command Complete 0x0e, opcode 0x1002, plen 68 -> total 71 bytes):
                     *   - octet 31 bits 4-5: Read/Write Synchronization Train Parameters
                     *   - octet 45 bit 2: Read Local Supported Codecs V2
                     */
                    if (n >= 71 && rx_buf[0] == HCI_EVT_PKT && rx_buf[1] == 0x0e &&
                        rx_buf[4] == 0x02 && rx_buf[5] == 0x10 && rx_buf[6] == 0x00) {
                        rx_buf[7 + 31] &= (uint8_t)~0x30;
                        rx_buf[7 + 45] &= (uint8_t)~0x04;
                    }
                    if (write_all_retry(ptm_fd, rx_buf, (size_t)n) < 0) {
                        fprintf(stderr, "ktr2-bt-bridge: write(ptm, %zd) failed: %s\n",
                                n, strerror(errno));
                        g_stop = 1;
                        break;
                    }
                    continue;
                }
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
                    break;
                if (n == 0)
                    break;
                fprintf(stderr, "ktr2-bt-bridge: stpbt read error: %s\n", strerror(errno));
                g_stop = 1;
                break;
            }
        }

        if ((pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) ||
            (pfds[1].revents & (POLLERR | POLLHUP | POLLNVAL))) {
            fprintf(stderr, "ktr2-bt-bridge: fd hangup/error (ptm=0x%x stp=0x%x)\n",
                    pfds[0].revents, pfds[1].revents);
            break;
        }
    }

    fprintf(stderr, "ktr2-bt-bridge: shutting down cleanly\n");
    close(pts_fd);
    close(ptm_fd);
    close(stp_fd);
    return 0;
}
