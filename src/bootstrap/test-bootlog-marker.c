/* SPDX-License-Identifier: GPL-2.0-or-later
 * Marker traversal and durable writes use temporary host files only.
 */
#define main ktr2_boot_main
#include "init.c"
#undef main
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "marker test failed line %d: %s errno=%d\n", __LINE__, #x, errno); return 1; } } while (0)

int main(void)
{
    char root[] = "/tmp/ktr2-bootlog-marker-XXXXXX";
    CHECK(mkdtemp(root));
    char etc[PATH_MAX], marker[PATH_MAX], saved[PATH_MAX], link[PATH_MAX];
    snprintf(etc, sizeof(etc), "%s/etc", root);
    snprintf(marker, sizeof(marker), "%s/etc/ktr2-linux-rootfs", root);
    snprintf(saved, sizeof(saved), "%s/etc-real", root);
    snprintf(link, sizeof(link), "%s-link", root);
    CHECK(mkdir(etc, 0700) == 0);
    int fd = open(marker, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    CHECK(bootlog_write_all(fd, ROOT_MARKER, strlen(ROOT_MARKER)));
    CHECK(bootlog_root_marker(root));
    CHECK(symlink(root, link) == 0);
    CHECK(!bootlog_root_marker(link));
    CHECK(unlink(link) == 0);
    CHECK(rename(etc, saved) == 0);
    CHECK(symlink("etc-real", etc) == 0);
    CHECK(!bootlog_root_marker(root));
    CHECK(unlink(etc) == 0 && rename(saved, etc) == 0);
    CHECK(bootlog_root_marker(root));
    char target[PATH_MAX];
    snprintf(target, sizeof(target), "%s/marker-target", root);
    CHECK(rename(marker, target) == 0);
    CHECK(symlink("../marker-target", marker) == 0);
    CHECK(!bootlog_root_marker(root));
    CHECK(unlink(marker) == 0 && rename(target, marker) == 0);
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    CHECK(bootlog_write_all(fd, "wrong rootfs marker\n", 19));
    CHECK(!bootlog_root_marker(root));
    CHECK(close(fd) == 0);
    CHECK(unlink(marker) == 0 && rmdir(etc) == 0 && rmdir(root) == 0);
    puts("KTR2_BOOTLOG_MARKER_OK (real symlink rejection and fdatasync; temporary files only)");
    return 0;
}
