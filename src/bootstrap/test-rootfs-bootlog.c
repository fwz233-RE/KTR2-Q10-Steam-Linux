/* SPDX-License-Identifier: GPL-2.0-or-later
 * Policy rejection and real nonblocking pipe tests; no block-device access.
 */
#define _GNU_SOURCE
#include <unistd.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/wait.h>
#define main ktr2_boot_main
#define getpid mock_getpid
#define open mock_open
#define read mock_read
#define close mock_close
#define opendir mock_opendir

pid_t mock_getpid(void);
int mock_open(const char *path, int flags, ...);
ssize_t mock_read(int fd, void *buf, size_t length);
int mock_close(int fd);
DIR *mock_opendir(const char *path);
#include "init.c"
#undef main
#undef getpid
#undef open
#undef read
#undef close
#undef opendir

static const char *test_policy;
static int scanned, opened;

pid_t mock_getpid(void) { return 1; }
int mock_open(const char *path, int flags, ...)
{
    (void)flags;
    opened++;
    if (!strcmp(path, ROOTFS_BOOTLOG_POLICY) && test_policy) return 999;
    errno = ENOENT;
    return -1;
}
ssize_t mock_read(int fd, void *buf, size_t length)
{
    if (fd != 999) return read(fd, buf, length);
    size_t n = strlen(test_policy);
    if (n > length) n = length;
    memcpy(buf, test_policy, n);
    return (ssize_t)n;
}
int mock_close(int fd) { return fd == 999 ? 0 : close(fd); }
DIR *mock_opendir(const char *path)
{ (void)path; scanned++; errno = ENOENT; return NULL; }

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "bootlog test failure line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void)
{
    const char *rejected[] = {NULL, "", "ktr2-rootfs-bootlog-v1\n",
        "ktr2-internal-root-v1\nname=metadata\nstart_sectors=22347776\nsize_sectors=476938176\n",
        "ktr2-internal-root-v1\nname=userdata\nstart_sectors=1\nsize_sectors=476938176\n",
        "ktr2-internal-root-v1\nname=userdata\nstart_sectors=22347776\nsize_sectors=1\n"};
    for (size_t i = 0; i < sizeof(rejected) / sizeof(rejected[0]); i++) {
        test_policy = rejected[i]; scanned = opened = 0;
        setup_rootfs_bootlog();
        CHECK(opened == 1 && !scanned && !rootfs_bootlog_enabled && rootfs_bootlog == -1);
    }
    test_policy = "ktr2-internal-root-v1\nname=userdata\nstart_sectors=22347776\nsize_sectors=476938176\n";
    scanned = 0;
    setup_rootfs_bootlog();
    CHECK(scanned == 1 && !rootfs_bootlog_enabled && rootfs_bootlog == -1);
    CHECK(bootlog_uuid("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"));
    CHECK(!bootlog_uuid("../../etc/shadow"));
    CHECK(!bootlog_uuid("aaaaaaaaXbbbb-cccc-dddd-eeeeeeeeeeee"));
    rootfs_bootlog_prefix_used = 0;
    rootfs_bootlog_record("entry before storage");
    CHECK(rootfs_bootlog_prefix_used == strlen("entry before storage\n"));
    CHECK(!memcmp(rootfs_bootlog_prefix, "entry before storage\n", rootfs_bootlog_prefix_used));
    int pipes[2];
    CHECK(pipe2(pipes, O_CLOEXEC | O_NONBLOCK) == 0);
    rootfs_bootlog = pipes[1]; rootfs_bootlog_bytes = 0;
    rootfs_bootlog_record("first record");
    char buf[4096];
    CHECK(read(pipes[0], buf, sizeof(buf)) == (ssize_t)strlen("first record\n"));
    memset(buf, 'x', sizeof(buf));
    while (write(pipes[1], buf, sizeof(buf)) > 0) {}
    CHECK(errno == EAGAIN);
    rootfs_bootlog_record("pipe full must return");
    CHECK(!rootfs_bootlog_stopped && rootfs_bootlog_bytes == strlen("first record\n"));
    while (read(pipes[0], buf, sizeof(buf)) > 0) {}
    CHECK(errno == EAGAIN);
    rootfs_bootlog_record("pipe recovered");
    CHECK(read(pipes[0], buf, sizeof(buf)) == (ssize_t)strlen("pipe recovered\n"));
    rootfs_bootlog_bytes = ROOTFS_BOOTLOG_LIMIT;
    rootfs_bootlog_record("past cap");
    CHECK(rootfs_bootlog_stopped && rootfs_bootlog == -1);
    CHECK(read(pipes[0], buf, sizeof(buf)) == 0);
    close(pipes[0]);
    puts("KTR2_ROOTFS_BOOTLOG_TEST_OK (policy rejection; real pipe backpressure/cap; no device writes)");
    return 0;
}
