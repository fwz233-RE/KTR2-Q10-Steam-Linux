/* SPDX-License-Identifier: GPL-2.0-or-later
 * Temporary-file-only regression: no modules, sysfs or hardware access.
 */
#define main ktr2_boot_main
#include "init.c"
#undef main

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "line %d: %s\n", __LINE__, #c); return 1; } } while (0)
static int put(const char *path, const char *value)
{
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    size_t n = strlen(value);
    int ok = write(fd, value, n) == (ssize_t)n;
    close(fd);
    return ok ? 0 : -1;
}
int main(void)
{
    char root[] = "/tmp/ktr2-display-hold-XXXXXX";
    CHECK(mkdtemp(root));
    char policy[PATH_MAX], master[PATH_MAX], override[PATH_MAX], driver[PATH_MAX], value[128];
    CHECK(snprintf(policy, sizeof(policy), "%s/policy", root) < (int)sizeof(policy));
    CHECK(snprintf(master, sizeof(master), "%s/master", root) < (int)sizeof(master));
    CHECK(snprintf(override, sizeof(override), "%s/driver_override", master) < (int)sizeof(override));
    CHECK(snprintf(driver, sizeof(driver), "%s/driver", master) < (int)sizeof(driver));
    CHECK(!mkdir(master, 0700));
    /* No policy leaves the baseline untouched, even without a sysfs node. */
    CHECK(!display_probe_hold(policy, master));
    CHECK(access(override, F_OK) < 0);
    CHECK(!put(policy, "invalid\n"));
    CHECK(display_probe_hold(policy, master) < 0 && errno == EINVAL);
    CHECK(!put(policy, DISPLAY_HOLD_VALUE));
    CHECK(display_probe_hold(policy, master) < 0 && errno == ENOENT);
    CHECK(!put(override, "(null)\n"));
    CHECK(!symlink("missing-driver", driver));
    CHECK(display_probe_hold(policy, master) < 0 && errno == EBUSY);
    CHECK(read_text(override, value, sizeof(value)) > 0 && !strcmp(value, "(null)\n"));
    CHECK(!unlink(driver));
    CHECK(!put(override, "another-driver\n"));
    CHECK(display_probe_hold(policy, master) < 0 && errno == EBUSY);
    CHECK(!put(override, "(null)\n"));
    CHECK(!display_probe_hold(policy, master));
    CHECK(read_text(override, value, sizeof(value)) > 0 && !strcmp(value, DISPLAY_HOLD_NAME "\n"));
    /* Repeated application must not silently accept somebody else's state. */
    CHECK(display_probe_hold(policy, master) < 0 && errno == EBUSY);
    CHECK(!put(override, "\n"));
    CHECK(!display_probe_hold(policy, master));
    CHECK(!unlink(policy)); CHECK(!unlink(override)); CHECK(!rmdir(master)); CHECK(!rmdir(root));
    puts("KTR2_DISPLAY_HOLD_TEST_OK (temporary files only; no hardware validation)");
    return 0;
}
