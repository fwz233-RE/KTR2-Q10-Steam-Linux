/* SPDX-License-Identifier: GPL-2.0-or-later
 * Host/QEMU regression harness for ConfigFS UDC writes. No mounts, gadgets,
 * sysfs or device access.
 */
#define main ktr2_boot_main
#define open mock_open
#define write mock_write
#define close mock_close
#include "init.c"
#undef main
#undef open
#undef write
#undef close

static int next_fd = 17;
static int open_calls, write_calls, close_calls;
static int configfs_bound;
static char observed_path[PATH_MAX];
static unsigned char observed_data[32];
static size_t observed_count;

int mock_open(const char *path, int flags, ...)
{
    (void)flags;
    open_calls++;
    snprintf(observed_path, sizeof(observed_path), "%s", path);
    return next_fd;
}

ssize_t mock_write(int fd, const void *data, size_t count)
{
    if (fd != next_fd) { errno = EBADF; return -1; }
    write_calls++;
    observed_count = count;
    if (count > sizeof(observed_data)) { errno = EOVERFLOW; return -1; }
    memcpy(observed_data, data, count);
    /* This models the ConfigFS store callback: an empty write is a no-op,
     * while a nonempty newline write clears the current UDC binding. */
    if (count > 0 && count == 1 && observed_data[0] == '\n') configfs_bound = 0;
    return (ssize_t)count;
}

int mock_close(int fd)
{
    if (fd != next_fd) { errno = EBADF; return -1; }
    close_calls++;
    return 0;
}

#define CHECK(condition) do { \
    if (!(condition)) { fprintf(stderr, "failed line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

static void reset_observation(void)
{
    open_calls = write_calls = close_calls = 0;
    observed_path[0] = 0;
    observed_count = 0;
    memset(observed_data, 0, sizeof(observed_data));
}

int main(void)
{
    const char *udc = "/config/usb_gadget/ktr2_diag/UDC";

    reset_observation();
    configfs_bound = 1;
    CHECK(write_text(udc, "") == 0);
    CHECK(!strcmp(observed_path, udc));
    CHECK(open_calls == 1 && write_calls == 1 && close_calls == 1);
    CHECK(observed_count == 0 && configfs_bound == 1);

    reset_observation();
    configfs_bound = 1;
    CHECK(write_text(udc, "\n") == 0);
    CHECK(!strcmp(observed_path, udc));
    CHECK(open_calls == 1 && write_calls == 1 && close_calls == 1);
    CHECK(observed_count == 1 && observed_data[0] == '\n');
    CHECK(configfs_bound == 0);

    reset_observation();
    CHECK(write_text(udc, "11201000.usb0") == 0);
    CHECK(observed_count == strlen("11201000.usb0"));
    CHECK(!memcmp(observed_data, "11201000.usb0", observed_count));

    puts("KTR2_USB_UDC_WRITE_REGRESSION_OK (mock ConfigFS; no hardware validation)");
    return 0;
}
