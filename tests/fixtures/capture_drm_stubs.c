#include "capture_drm_stubs.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int handles, exports, maps, syncs;
static unsigned char pixels[40] = {
    255,0,0,255, 0,255,0,255, 99,99,99,99,
    0,0,255,255, 255,255,255,255, 99,99,99,99,
    0,0,0,255, 255,255,0,255, 99,99,99,99
};
static unsigned char large_pixels[64 * 64 * 4];
static int mode(const char *name) { const char *value = getenv("HC_DRM_MODE"); return value && !strcmp(value, name); }
int hc_drm_open(const char *path, int flags) {
    assert(!strcmp(path, "/dev/dri/card0") && (flags & O_ACCMODE) == O_RDONLY);
    if (mode("denied")) { errno = EACCES; return -1; }
    if (mode("offset")) { memmove(pixels + 4, pixels, 36); memset(pixels, 77, 4); }
    return 10000;
}
int hc_drm_close(int fd) { if (fd == 10001) { --exports; return 0; } return fd == 10000 ? 0 : close(fd); }
int hc_drm_fstat(int fd, struct stat *info) {
    assert(fd == 10001); memset(info, 0, sizeof(*info));
    info->st_size = mode("short-buffer") ? 1 : mode("compressible") ? sizeof(large_pixels) : sizeof(pixels);
    return 0;
}
int hc_drm_ioctl(int fd, unsigned long request, void *data) {
    assert(fd == 10000 || fd == 10001);
    switch (request) {
    case DRM_IOCTL_SET_CLIENT_CAP: {
        struct drm_set_client_cap *cap = data; assert(cap->capability == DRM_CLIENT_CAP_UNIVERSAL_PLANES && cap->value == 1); return 0;
    }
    case DRM_IOCTL_MODE_GETPLANERESOURCES: {
        struct drm_mode_get_plane_res *res = data;
        if (res->plane_id_ptr) { uint32_t *ids = (void *)(uintptr_t)res->plane_id_ptr; ids[0] = 54; ids[1] = 71; }
        res->count_planes = mode("too-many-planes") ? 1000 : 2; return 0;
    }
    case DRM_IOCTL_MODE_GETPLANE: {
        struct drm_mode_get_plane *plane = data;
        if ((plane->plane_id == 54 || mode("multiple-planes")) && !mode("no-screen")) { plane->crtc_id = 68; plane->fb_id = 93; } return 0;
    }
    case DRM_IOCTL_MODE_GETCRTC: {
        struct drm_mode_crtc *crtc = data; crtc->mode_valid = 1;
        crtc->mode.hdisplay = mode("compressible") ? 64 : 2; crtc->mode.vdisplay = mode("compressible") ? 64 : 3;
        return 0;
    }
    case DRM_IOCTL_MODE_GETFB2: {
        struct drm_mode_fb_cmd2 *fb = data;
        fb->width = mode("oversize") ? 9000 : 2; fb->height = 3; fb->pitches[0] = mode("bad-stride") ? 1 : 12;
        if (mode("compressible")) { fb->width = fb->height = 64; fb->pitches[0] = 64 * 4; }
        fb->handles[0] = mode("no-handle") ? 0 : 3; handles += fb->handles[0] != 0;
        fb->modifier[0] = mode("compressed") ? 1 : 0; fb->offsets[0] = mode("offset") ? 4 : 0;
        fb->pixel_format = mode("unsupported-format") ? 0 : mode("bgra") ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_ABGR8888; return 0;
    }
    case DRM_IOCTL_PRIME_HANDLE_TO_FD: {
        if (mode("export-fail")) { errno = EPERM; return -1; }
        struct drm_prime_handle *prime = data; assert(prime->handle == 3); prime->fd = 10001; ++exports; return 0;
    }
    case DRM_IOCTL_GEM_CLOSE: { struct drm_gem_close *gem = data; assert(gem->handle == 3); --handles; return 0; }
    case DMA_BUF_IOCTL_SYNC: {
        struct dma_buf_sync *sync = data;
        if (mode("no-sync")) { errno = ENOTTY; return -1; }
        if (sync->flags == (DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ)) ++syncs;
        else { assert(sync->flags == (DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ)); --syncs; } return 0;
    }
    default: assert(!"unexpected display-changing ioctl"); return -1;
    }
}
void *hc_drm_mmap(void *address, size_t length, int prot, int flags, int fd, off_t offset) {
    (void)address;
    assert(length <= (mode("compressible") ? sizeof(large_pixels) : sizeof(pixels)));
    assert(prot == PROT_READ && flags == MAP_SHARED && fd == 10001 && offset == 0);
    if (mode("map-fail")) { errno = ENOMEM; return MAP_FAILED; }
    ++maps;
    return mode("compressible") ? large_pixels : pixels;
}
int hc_drm_munmap(void *address, size_t length) {
    (void)length; assert(address == pixels || address == large_pixels); --maps; return 0;
}
__attribute__((destructor)) static void verify_release(void) {
    assert(handles == 0 && exports == 0 && maps == 0 && syncs == 0);
    fprintf(stderr, "DRM resources released; display ioctls read-only\n");
}
