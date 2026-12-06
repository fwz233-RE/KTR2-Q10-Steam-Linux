/* SPDX-License-Identifier: GPL-2.0-or-later
 * Minimal direct DRM/KMS status UI for the KT-R2 bring-up image.
 * It is a fallback when Weston cannot acquire a usable EGL/DRM path.
 * No Android, framebuffer, panel-register or vendor ioctl is used.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/types.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>

#ifndef DRM_MODE_CONNECTED
#define DRM_MODE_CONNECTED 1
#endif
#ifndef DRM_MODE_TYPE_PREFERRED
#define DRM_MODE_TYPE_PREFERRED (1 << 3)
#endif

static void fail(const char *what)
{
    fprintf(stderr, "ktr2-drm-scanout: %s: errno=%d %s\n", what, errno, strerror(errno));
}

static int drm_ioctl(int fd, unsigned long request, void *arg, const char *what)
{
    int rc;
    do rc = ioctl(fd, request, arg); while (rc < 0 && errno == EINTR);
    if (rc < 0) fail(what);
    return rc;
}

static int resource_ids(int fd, struct drm_mode_card_res *res,
                        uint32_t **fbs, uint32_t **crtcs,
                        uint32_t **connectors, uint32_t **encoders)
{
    *fbs = NULL;
    *crtcs = NULL;
    *connectors = NULL;
    *encoders = NULL;
    for (int attempt = 0; attempt < 3; attempt++) {
        uint32_t *new_fbs = NULL, *new_crtcs = NULL;
        uint32_t *new_connectors = NULL, *new_encoders = NULL;
        uint32_t fbs_capacity, crtcs_capacity;
        uint32_t connectors_capacity, encoders_capacity;
        memset(res, 0, sizeof(*res));
        if (drm_ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, res, "GETRESOURCES counts"))
            return -1;
        fbs_capacity = res->count_fbs;
        crtcs_capacity = res->count_crtcs;
        connectors_capacity = res->count_connectors;
        encoders_capacity = res->count_encoders;
        new_fbs = calloc(fbs_capacity, sizeof(*new_fbs));
        new_crtcs = calloc(crtcs_capacity, sizeof(*new_crtcs));
        new_connectors = calloc(connectors_capacity, sizeof(*new_connectors));
        new_encoders = calloc(encoders_capacity, sizeof(*new_encoders));
        if ((!new_fbs && fbs_capacity) || (!new_crtcs && crtcs_capacity) ||
            (!new_connectors && connectors_capacity) || (!new_encoders && encoders_capacity)) {
            free(new_fbs); free(new_crtcs); free(new_connectors); free(new_encoders);
            errno = ENOMEM;
            fail("resource allocation");
            return -1;
        }
        res->fb_id_ptr = (uintptr_t)new_fbs;
        res->crtc_id_ptr = (uintptr_t)new_crtcs;
        res->connector_id_ptr = (uintptr_t)new_connectors;
        res->encoder_id_ptr = (uintptr_t)new_encoders;
        if (drm_ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, res, "GETRESOURCES ids") == 0) {
            bool grew = res->count_fbs > fbs_capacity || res->count_crtcs > crtcs_capacity ||
                        res->count_connectors > connectors_capacity || res->count_encoders > encoders_capacity;
            if (!grew) {
                *fbs = new_fbs;
                *crtcs = new_crtcs;
                *connectors = new_connectors;
                *encoders = new_encoders;
                return 0;
            }
        }
        int saved_errno = errno;
        bool grew = res->count_fbs > fbs_capacity || res->count_crtcs > crtcs_capacity ||
                    res->count_connectors > connectors_capacity || res->count_encoders > encoders_capacity;
        free(new_fbs); free(new_crtcs); free(new_connectors); free(new_encoders);
        if (!grew) {
            errno = saved_errno;
            return -1;
        }
    }
    errno = EAGAIN;
    fail("GETRESOURCES changed repeatedly");
    return -1;
}

static int connector_info(int fd, uint32_t id, struct drm_mode_get_connector *conn,
                          struct drm_mode_modeinfo **modes, uint32_t **encoders)
{
    *modes = NULL;
    *encoders = NULL;
    for (int attempt = 0; attempt < 3; attempt++) {
        struct drm_mode_modeinfo *new_modes = NULL;
        uint32_t *new_encoders = NULL, *props = NULL;
        uint64_t *prop_values = NULL;
        uint32_t modes_capacity, encoders_capacity, props_capacity;
        memset(conn, 0, sizeof(*conn));
        conn->connector_id = id;
        if (drm_ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, conn, "GETCONNECTOR counts"))
            return -1;
        modes_capacity = conn->count_modes;
        encoders_capacity = conn->count_encoders;
        props_capacity = conn->count_props;
        new_modes = calloc(modes_capacity, sizeof(*new_modes));
        new_encoders = calloc(encoders_capacity, sizeof(*new_encoders));
        props = calloc(props_capacity, sizeof(*props));
        prop_values = calloc(props_capacity, sizeof(*prop_values));
        if ((!new_modes && modes_capacity) || (!new_encoders && encoders_capacity) ||
            (!props && props_capacity) || (!prop_values && props_capacity)) {
            free(new_modes); free(new_encoders); free(props); free(prop_values);
            errno = ENOMEM;
            fail("connector allocation");
            return -1;
        }
        conn->modes_ptr = (uintptr_t)new_modes;
        conn->encoders_ptr = (uintptr_t)new_encoders;
        conn->props_ptr = (uintptr_t)props;
        conn->prop_values_ptr = (uintptr_t)prop_values;
        if (drm_ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, conn, "GETCONNECTOR data") == 0) {
            bool grew = conn->count_modes > modes_capacity ||
                        conn->count_encoders > encoders_capacity ||
                        conn->count_props > props_capacity;
            if (!grew) {
                *modes = new_modes;
                *encoders = new_encoders;
                free(props);
                free(prop_values);
                return 0;
            }
        } else {
            int saved_errno = errno;
            free(new_modes); free(new_encoders); free(props); free(prop_values);
            errno = saved_errno;
            return -1;
        }
        free(new_modes); free(new_encoders); free(props); free(prop_values);
    }
    errno = EAGAIN;
    fail("GETCONNECTOR changed repeatedly");
    return -1;
}

static int choose_connector(int fd, uint32_t *connector_id,
                           struct drm_mode_modeinfo *mode,
                           uint32_t *encoder_id, uint32_t *crtc_id)
{
    struct drm_mode_card_res res;
    uint32_t *fbs = NULL, *crtcs = NULL, *connectors = NULL, *resource_encoders = NULL;
    if (resource_ids(fd, &res, &fbs, &crtcs, &connectors, &resource_encoders)) goto error;
    int found = -1;
    for (uint32_t i = 0; i < res.count_connectors; i++) {
        struct drm_mode_get_connector conn;
        struct drm_mode_modeinfo *modes = NULL;
        uint32_t *encoders = NULL;
        if (connector_info(fd, connectors[i], &conn, &modes, &encoders)) {
            free(modes); free(encoders); continue;
        }
        if (conn.connection != DRM_MODE_CONNECTED || conn.count_modes == 0 ||
            (conn.count_encoders == 0 && !conn.encoder_id)) {
            free(modes); free(encoders); continue;
        }
        uint32_t chosen_mode = 0;
        for (uint32_t m = 0; m < conn.count_modes; m++)
            if (modes[m].type & DRM_MODE_TYPE_PREFERRED) { chosen_mode = m; break; }
        uint32_t chosen_encoder = conn.encoder_id;
        if (!chosen_encoder) chosen_encoder = encoders[0];
        struct drm_mode_get_encoder enc = {0};
        enc.encoder_id = chosen_encoder;
        if (drm_ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &enc, "GETENCODER")) {
            free(modes); free(encoders); continue;
        }
        uint32_t chosen_crtc = enc.crtc_id;
        if (!chosen_crtc) {
            for (uint32_t c = 0; c < res.count_crtcs && c < 32; c++) {
                if (enc.possible_crtcs & (1u << c)) { chosen_crtc = crtcs[c]; break; }
            }
        }
        if (!chosen_crtc) { free(modes); free(encoders); continue; }
        *connector_id = connectors[i];
        *mode = modes[chosen_mode];
        *encoder_id = chosen_encoder;
        *crtc_id = chosen_crtc;
        found = 0;
        printf("connector=%u encoder=%u crtc=%u mode=%s %ux%u\n",
               *connector_id, *encoder_id, *crtc_id, mode->name,
               mode->hdisplay, mode->vdisplay);
        free(modes); free(encoders);
        break;
    }
    free(fbs); free(crtcs); free(connectors); free(resource_encoders);
    if (found) { errno = ENODEV; fail("connected connector"); }
    return found;
error:
    free(fbs); free(crtcs); free(connectors); free(resource_encoders);
    return -1;
}

static int open_drm_card(uint32_t *connector, struct drm_mode_modeinfo *mode,
                         uint32_t *encoder, uint32_t *crtc, char *selected,
                         size_t selected_size)
{
    DIR *dir = opendir("/dev/dri");
    if (!dir) return -1;
    struct dirent *entry;
    int result = -1;
    while ((entry = readdir(dir))) {
        if (strncmp(entry->d_name, "card", 4) || !entry->d_name[4]) continue;
        bool digits = true;
        for (const char *p = entry->d_name + 4; *p; p++)
            if (*p < '0' || *p > '9') { digits = false; break; }
        if (!digits) continue;
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "/dev/dri/%s", entry->d_name) >= (int)sizeof(path)) continue;
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        if (choose_connector(fd, connector, mode, encoder, crtc) == 0) {
            snprintf(selected, selected_size, "%s", path);
            result = fd;
            break;
        }
        close(fd);
    }
    closedir(dir);
    if (result < 0) { errno = ENODEV; fail("connected DRM card"); }
    else fprintf(stderr, "ktr2-drm-scanout: DRM card=%s\n", selected);
    return result;
}

static void glyph(uint32_t *pixels, uint32_t width, uint32_t height,
                  size_t stride_pixels, uint32_t x, uint32_t y, char ch,
                  uint32_t color, uint32_t scale)
{
    /* Compact 5x7 font for the fixed bring-up status message. */
    static const uint8_t font[37][7] = {
        {14,17,17,31,17,17,17},{30,17,17,30,17,17,30},{14,17,16,16,16,17,14},
        {30,17,17,17,17,17,30},{31,16,16,30,16,16,31},{31,16,16,30,16,16,16},
        {14,17,16,23,17,17,14},{17,17,17,31,17,17,17},{14,4,4,4,4,4,14},
        {7,2,2,2,18,18,12},{17,18,20,24,20,18,17},{16,16,16,16,16,16,31},
        {17,27,21,21,17,17,17},{17,25,21,19,17,17,17},{14,17,17,17,17,17,14},
        {30,17,17,30,16,16,16},{14,17,17,17,21,18,13},{30,17,17,30,20,18,17},
        {15,16,16,14,1,1,30},{31,4,4,4,4,4,4},{17,17,17,17,17,17,14},
        {17,17,17,17,17,10,4},{17,17,17,21,21,27,17},{17,17,10,4,10,17,17},
        {17,17,10,4,4,4,4},{31,1,2,4,8,16,31},
        {14,17,19,21,25,17,14},{4,12,4,4,4,4,14},{14,17,1,2,4,8,31},
        {30,1,1,14,1,1,30},{2,6,10,18,31,2,2},{31,16,16,30,1,1,30},
        {14,16,16,30,17,17,14},{31,1,2,4,8,8,8},{14,17,17,31,17,17,17},
        {30,17,17,30,17,17,30},
    };
    int index = -1;
    if (ch >= 'A' && ch <= 'Z') index = ch - 'A';
    else if (ch >= '0' && ch <= '9') index = 26 + ch - '0';
    if (index < 0) return;
    for (uint32_t row = 0; row < 7; row++) for (uint32_t col = 0; col < 5; col++)
        if (font[index][row] & (1u << (4 - col)))
            for (uint32_t dy = 0; dy < scale; dy++) for (uint32_t dx = 0; dx < scale; dx++) {
                uint32_t px = x + col * scale + dx, py = y + row * scale + dy;
                if (px < width && py < height)
                    pixels[(size_t)py * stride_pixels + px] = color;
            }
}

static int read_sysfs_text(const char *path, char *buf, size_t capacity)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, capacity - 1);
    int err = errno;
    close(fd);
    if (n < 0) { errno = err; return -1; }
    buf[n] = 0;
    return (int)n;
}

static void set_panel_backlight(const char *stage)
{
    const char *roots[] = {"/sys/class/leds", "/sys/class/backlight"};
    for (size_t r = 0; r < sizeof(roots) / sizeof(roots[0]); r++) {
        DIR *dir = opendir(roots[r]);
        if (!dir) continue;
        struct dirent *entry;
        while ((entry = readdir(dir))) {
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..") ||
                (!strstr(entry->d_name, "lcd") && !strstr(entry->d_name, "backlight")))
                continue;
            char max_path[PATH_MAX], value_path[PATH_MAX], max_text[64];
            if (snprintf(max_path, sizeof(max_path), "%s/%s/max_brightness", roots[r], entry->d_name) >= (int)sizeof(max_path) ||
                snprintf(value_path, sizeof(value_path), "%s/%s/brightness", roots[r], entry->d_name) >= (int)sizeof(value_path) ||
                read_sysfs_text(max_path, max_text, sizeof(max_text)) < 0)
                continue;
            char *end = NULL;
            errno = 0;
            unsigned long max = strtoul(max_text, &end, 10);
            if (errno || end == max_text || max == 0 || max > 1000000) continue;
            unsigned long target = max * 80 / 100;
            if (!target) target = 1;
            char value[64];
            snprintf(value, sizeof(value), "%lu", target);
            int fd = open(value_path, O_WRONLY | O_CLOEXEC);
            int rc = -1;
            if (fd >= 0) {
                size_t n = strlen(value);
                rc = write(fd, value, n) == (ssize_t)n ? 0 : -1;
                close(fd);
            }
            fprintf(stderr, "ktr2-drm-scanout: backlight stage=%s path=%s max=%lu target=%lu write_rc=%d\n",
                    stage, value_path, max, target, rc);
            closedir(dir);
            return;
        }
        closedir(dir);
    }
    fprintf(stderr, "ktr2-drm-scanout: backlight stage=%s unavailable\n", stage);
}

static void draw_status(uint32_t *pixels, uint32_t width, uint32_t height,
                        size_t stride_pixels)
{
    uint32_t background = 0xff101828, accent = 0xff2bd9a8, white = 0xffffffff;
    for (uint32_t y = 0; y < height; y++)
        for (uint32_t x = 0; x < width; x++)
            pixels[(size_t)y * stride_pixels + x] = background;
    for (uint32_t y = 0; y < height / 3; y++) {
        uint32_t shade = 0xff101828 + ((y * 0x2020u) / (height / 3));
        for (uint32_t x = 0; x < width; x++) pixels[(size_t)y * stride_pixels + x] = shade;
    }
    const char *title = "KTR2 LINUX";
    const char *subtitle = "DISPLAY READY";
    uint32_t scale = width >= 1000 ? 8 : 3;
    uint32_t x = width / 10, y = height / 4;
    for (const char *p = title; *p; p++, x += 6 * scale)
        glyph(pixels, width, height, stride_pixels, x, y, *p, accent, scale);
    x = width / 10; y += 12 * scale;
    for (const char *p = subtitle; *p; p++, x += 6 * scale)
        glyph(pixels, width, height, stride_pixels, x, y, *p, white,
              scale / 2 ? scale / 2 : 1);
}

int main(int argc, char **argv)
{
    int hold = 0;
    bool query_only = false;
    const char *frame_path = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--query-only")) query_only = true;
        else if (!strcmp(argv[i], "--hold")) hold = 1;
        else if (!strcmp(argv[i], "--frame") && i + 1 < argc) frame_path = argv[++i];
        else { fprintf(stderr, "usage: %s [--query-only] [--hold] [--frame /run/frame.xrgb]\n", argv[0]); return 2; }
    }
    char selected_card[PATH_MAX] = "";
    uint32_t connector = 0, encoder = 0, crtc = 0;
    struct drm_mode_modeinfo mode;
    int fd = open_drm_card(&connector, &mode, &encoder, &crtc,
                           selected_card, sizeof(selected_card));
    if (fd < 0) return 1;
    if (query_only) {
        puts("query_only=success; no allocation, backlight write or modeset");
        close(fd);
        return 0;
    }
    uint32_t width = mode.hdisplay, height = mode.vdisplay;
    set_panel_backlight("before-setcrtc");
    struct drm_mode_create_dumb create = {0};
    create.width = width; create.height = height; create.bpp = 32;
    if (drm_ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &create, "CREATE_DUMB")) { close(fd); return 1; }
    if (create.pitch < width * sizeof(uint32_t) || create.pitch % sizeof(uint32_t) != 0) {
        fprintf(stderr, "ktr2-drm-scanout: invalid dumb-buffer pitch=%u width=%u\n",
                create.pitch, width);
        close(fd);
        return 1;
    }
    size_t stride_pixels = create.pitch / sizeof(uint32_t);
    struct drm_mode_map_dumb map = {0}; map.handle = create.handle;
    if (drm_ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map, "MAP_DUMB")) { close(fd); return 1; }
    uint32_t *pixels = mmap(NULL, create.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
    if (pixels == MAP_FAILED) { fail("mmap dumb buffer"); close(fd); return 1; }
    memset(pixels, 0, create.size);
    int loaded = 0;
    if (frame_path) {
        int frame = open(frame_path, O_RDONLY | O_CLOEXEC);
        if (frame >= 0) {
            size_t row_bytes = (size_t)width * sizeof(uint32_t);
            loaded = 1;
            for (uint32_t y = 0; y < height && loaded; y++) {
                size_t done = 0;
                unsigned char *row = (unsigned char *)pixels + (size_t)y * create.pitch;
                while (done < row_bytes) {
                    ssize_t n = read(frame, row + done, row_bytes - done);
                    if (n <= 0) { loaded = 0; break; }
                    done += (size_t)n;
                }
            }
            close(frame);
        }
    }
    if (!loaded) draw_status(pixels, width, height, stride_pixels);
    struct drm_mode_fb_cmd fb = {0};
    fb.width = width; fb.height = height; fb.pitch = create.pitch;
    fb.bpp = 32; fb.depth = 24; fb.handle = create.handle;
    if (drm_ioctl(fd, DRM_IOCTL_MODE_ADDFB, &fb, "ADDFB")) { munmap(pixels, create.size); close(fd); return 1; }
    struct drm_mode_crtc set = {0};
    set.crtc_id = crtc; set.fb_id = fb.fb_id; set.set_connectors_ptr = (uintptr_t)&connector;
    set.count_connectors = 1; set.mode_valid = 1; set.mode = mode;
    if (drm_ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &set, "SETCRTC")) {
        drm_ioctl(fd, DRM_IOCTL_MODE_RMFB, &fb.fb_id, "RMFB");
        munmap(pixels, create.size); close(fd); return 1;
    }
    set_panel_backlight("after-setcrtc");
    printf("direct_kms=active connector=%u crtc=%u mode=%s %ux%u frame=%s setcrtc=success backlight=80-percent\n",
           connector, crtc, mode.name, width, height, loaded ? "gpu-frame" : "status-ui");
    fflush(stdout);
    if (hold) for (;;) pause();
    return 0;
}
