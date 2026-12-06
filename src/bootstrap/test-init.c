/* SPDX-License-Identifier: GPL-2.0-or-later
 * Host/QEMU regression harness. No mounts, modules, gadget or device writes.
 * Emulates ConfigFS's syscall-time target lookup to catch relative targets.
 */
#define main ktr2_boot_main
#define symlink test_symlink
#define realpath test_realpath
#include "init.c"
#undef realpath
#undef symlink
#undef main

static char observed_target[PATH_MAX], observed_link[PATH_MAX];
static int link_error, link_calls, foreign_link, resolve_error;

int test_symlink(const char *target, const char *link)
{
    link_calls++;
    snprintf(observed_target, sizeof(observed_target), "%s", target);
    snprintf(observed_link, sizeof(observed_link), "%s", link);
    if (strcmp(target, USB_GADGET_BASE "/functions/acm.gs0")) { errno = ENOENT; return -1; }
    if (link_error) { errno = link_error; return -1; }
    return 0;
}

char *test_realpath(const char *path, char *resolved)
{
    if (resolve_error) { errno = ENOENT; return NULL; }
    if (strcmp(path, USB_GADGET_BASE "/configs/c.1/acm.gs0") &&
        strcmp(path, USB_GADGET_BASE "/functions/acm.gs0")) {
        errno = EINVAL;
        return NULL;
    }
    const char *target = foreign_link && strstr(path, "/configs/") ?
                         USB_GADGET_BASE "/functions/ffs.adb" : USB_GADGET_BASE "/functions/acm.gs0";
    snprintf(resolved, PATH_MAX, "%s", target);
    return resolved;
}

#define CHECK(condition) do { \
    if (!(condition)) { fprintf(stderr, "failed line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

int main(void)
{
    CHECK(self_test() == 0);
    char root[256], usb[8], modules[16];
    CHECK(boot_options("console=tty0 root=/dev/ram", root, sizeof(root), usb, sizeof(usb),
                       modules, sizeof(modules)) == 1);
    CHECK(boot_options("ktr2.modules=bringup ktr2.usbdiag=1 ktr2.root=internal-userdata",
                       root, sizeof(root), usb, sizeof(usb), modules, sizeof(modules)) == 0);
    CHECK(!strcmp(root, "internal-userdata") && !strcmp(usb, "1") && !strcmp(modules, "bringup"));
    CHECK(boot_options("ktr2.modules=bringup ktr2.usbdiag=0", root, sizeof(root), usb,
                       sizeof(usb), modules, sizeof(modules)) == 0);
    const char *bad_options[] = {"ktr2.modules=", "ktr2.root=", "ktr2.usbdiag=",
        "ktr2.modules", "ktr2.modules=other", "ktr2.usbdiag=1 ktr2.root=internal-userdata",
        "ktr2.modules=bringup ktr2.modules=bringup", "ktr2.modules=bringup ktr2.usbdiag=2",
        "ktr2.modules=bringup ktr2.root=x ktr2.root=y"};
    for (size_t i = 0; i < sizeof(bad_options) / sizeof(bad_options[0]); i++)
        CHECK(boot_options(bad_options[i], root, sizeof(root), usb, sizeof(usb),
                           modules, sizeof(modules)) == -1);
    unsigned int maj, min;
    CHECK(parse_dev_number("253:0\n", &maj, &min) && maj == 253 && min == 0);
    CHECK(parse_dev_number("252:17", &maj, &min) && maj == 252 && min == 17);
    const char *invalid[] = {"", "-1:0", "0:0", "1:-1", "1:+1", "1:2junk", "1:2\n\n",
                             "4096:0", "1:1048576", "999999999999999999999:0", "1 2", " 1:2"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++)
        CHECK(!parse_dev_number(invalid[i], &maj, &min));
    CHECK(!parse_dev_number(NULL, &maj, &min));
    char udc_state[] = "not attached\r\n";
    trim_line(udc_state);
    CHECK(!strcmp(udc_state, "not attached"));
    char configured_state[] = "configured\n";
    trim_line(configured_state);
    CHECK(!strcmp(configured_state, "configured"));
    unsigned long long start, size;
    CHECK(internal_policy("ktr2-internal-root-v1\nname=userdata\nstart_sectors=22347776\nsize_sectors=476938176\n", &start, &size));
    CHECK(start == 22347776 && size == 476938176);
    const char *bad_policy[] = {
        "ktr2-internal-root-v1\nname=super\nstart_sectors=1\nsize_sectors=2\n",
        "ktr2-internal-root-v1\nname=userdata\nstart_sectors=0\nsize_sectors=2\n",
        "ktr2-internal-root-v1\nname=userdata\nstart_sectors=1\nsize_sectors=0\n",
        "ktr2-internal-root-v1\nname=userdata\nstart_sectors=1\nsize_sectors=2\nextra=1\n",
        "ktr2-internal-root-v1\nname=userdata\nstart_sectors=-1\nsize_sectors=2\n",
        "ktr2-internal-root-v1\nname=userdata\nstart_sectors=18446744073709551616\nsize_sectors=2\n",
    };
    for (size_t i = 0; i < sizeof(bad_policy) / sizeof(bad_policy[0]); i++)
        CHECK(!internal_policy(bad_policy[i], &start, &size));
    CHECK(!internal_userdata_partition("/dev/block/by-name/userdata"));
    CHECK(!internal_userdata_partition("/dev/mmcblk1p1"));
    CHECK(test_symlink("../../functions/acm.gs0", "unused") == -1 && errno == ENOENT);
    link_calls = 0;
    CHECK(link_usb_function(USB_GADGET_BASE) == 0);
    CHECK(!strcmp(observed_target, USB_GADGET_BASE "/functions/acm.gs0"));
    CHECK(!strcmp(observed_link, "/config/usb_gadget/ktr2_diag/configs/c.1/acm.gs0"));
    CHECK(link_calls == 1);
    link_error = EEXIST;
    CHECK(link_usb_function(USB_GADGET_BASE) == 0);
    foreign_link = 1;
    CHECK(link_usb_function(USB_GADGET_BASE) == -1 && errno == EEXIST);
    foreign_link = 0;
    resolve_error = 1;
    CHECK(link_usb_function(USB_GADGET_BASE) == -1 && errno == ENOENT);
    resolve_error = 0;
    link_error = EACCES;
    CHECK(link_usb_function(USB_GADGET_BASE) == -1 && errno == EACCES);
    link_error = 0;
    link_calls = 0;
    CHECK(link_usb_function(NULL) == -1 && errno == EINVAL);
    CHECK(link_usb_function("relative/gadget") == -1 && errno == EINVAL);
    char too_long[PATH_MAX];
    memset(too_long, 'x', sizeof(too_long));
    too_long[0] = '/'; too_long[sizeof(too_long) - 1] = 0;
    CHECK(link_usb_function(too_long) == -1 && errno == ENAMETOOLONG);
    CHECK(link_calls == 0);
    puts("KTR2_USB_LINK_REGRESSION_OK (mock syscalls; no hardware validation)");
    return 0;
}
