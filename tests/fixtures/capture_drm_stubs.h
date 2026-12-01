#pragma once
#include <stdint.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>

struct drm_set_client_cap { uint64_t capability, value; };
struct drm_mode_get_plane_res { uint64_t plane_id_ptr; uint32_t count_planes; };
struct drm_mode_get_plane { uint32_t plane_id, crtc_id, fb_id; };
struct drm_mode_fb_cmd2 {
    uint32_t fb_id, width, height, pixel_format, flags;
    uint32_t handles[4], pitches[4], offsets[4]; uint64_t modifier[4];
};
struct drm_mode_crtc { uint32_t crtc_id, fb_id, x, y, mode_valid; struct { uint16_t hdisplay, vdisplay; } mode; };
struct drm_prime_handle { uint32_t handle, flags; int fd; };
struct drm_gem_close { uint32_t handle; };
struct dma_buf_sync { uint64_t flags; };
enum {
    DRM_CLIENT_CAP_UNIVERSAL_PLANES = 2, DRM_CLOEXEC = 1,
    DRM_IOCTL_SET_CLIENT_CAP = 100, DRM_IOCTL_MODE_GETPLANERESOURCES, DRM_IOCTL_MODE_GETPLANE,
    DRM_IOCTL_MODE_GETFB2, DRM_IOCTL_MODE_GETCRTC, DRM_IOCTL_PRIME_HANDLE_TO_FD, DRM_IOCTL_GEM_CLOSE,
    DMA_BUF_IOCTL_SYNC, DMA_BUF_SYNC_START = 0, DMA_BUF_SYNC_READ = 1, DMA_BUF_SYNC_END = 4
};
#define DRM_FORMAT_ABGR8888 0x34324241U
#define DRM_FORMAT_XBGR8888 0x34324258U
#define DRM_FORMAT_ARGB8888 0x34325241U
#define DRM_FORMAT_XRGB8888 0x34325258U

int hc_drm_open(const char *, int);
int hc_drm_ioctl(int, unsigned long, void *);
int hc_drm_close(int);
int hc_drm_fstat(int, struct stat *);
void *hc_drm_mmap(void *, size_t, int, int, int, off_t);
int hc_drm_munmap(void *, size_t);
