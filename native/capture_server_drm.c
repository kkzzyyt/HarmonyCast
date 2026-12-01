/* Read-only linear scanout capture for API 10 boards without virtual screens.
 * Never acquires DRM master, changes modes, writes display memory or opens audio. */
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "miniz.h"

#ifdef HC_CAPTURE_DRM_TEST
#include "capture_drm_stubs.h"
#define open hc_drm_open
#define ioctl hc_drm_ioctl
#define close hc_drm_close
#define fstat hc_drm_fstat
#define mmap hc_drm_mmap
#define munmap hc_drm_munmap
#else
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <linux/dma-buf.h>
#endif

static volatile sig_atomic_t stopped;
static int source_width, source_height, rotation, max_size = 1280, fps = 10;
static int frame_width, frame_height;
static unsigned char *frame;
static size_t frame_capacity;
static unsigned char *scanout_copy;
static size_t scanout_capacity;

static void stop_signal(int number) { (void)number; stopped = 1; }
static int control(int fd, unsigned long request, void *data) {
    int result;
    do { result = ioctl(fd, request, data); } while (result < 0 && errno == EINTR && !stopped);
    return result;
}

static int capture_frame(int fd) {
    uint32_t ids[64] = {0};
    struct drm_mode_get_plane_res list = {0};
    if (control(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &list) || !list.count_planes || list.count_planes > 64) return -1;
    const unsigned capacity = list.count_planes;
    list.plane_id_ptr = (uintptr_t)ids;
    if (control(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &list) || list.count_planes > capacity) return -1;
    struct drm_mode_get_plane selected = {0};
    unsigned active = 0;
    for (unsigned i = 0; i < list.count_planes; ++i) {
        struct drm_mode_get_plane plane = { .plane_id = ids[i] };
        if (control(fd, DRM_IOCTL_MODE_GETPLANE, &plane)) return -1;
        if (plane.crtc_id && plane.fb_id) { selected = plane; ++active; }
    }
    /* Multi-plane overlays need composition; returning only one is misleading. */
    if (active != 1) return -1;
    struct drm_mode_crtc crtc = { .crtc_id = selected.crtc_id };
    if (control(fd, DRM_IOCTL_MODE_GETCRTC, &crtc) || !crtc.mode_valid || crtc.x || crtc.y) return -1;
    struct drm_mode_fb_cmd2 fb = { .fb_id = selected.fb_id };
    if (control(fd, DRM_IOCTL_MODE_GETFB2, &fb)) return -1;
    int result = -1, dma = -1, syncing = 0;
    void *pixels = MAP_FAILED;
    size_t size = 0;
    const int rgba = fb.pixel_format == DRM_FORMAT_ABGR8888 || fb.pixel_format == DRM_FORMAT_XBGR8888;
    const int bgra = fb.pixel_format == DRM_FORMAT_ARGB8888 || fb.pixel_format == DRM_FORMAT_XRGB8888;
    if ((!rgba && !bgra) || !fb.handles[0] || fb.modifier[0] || fb.handles[1] || fb.handles[2] || fb.handles[3] ||
        !fb.width || !fb.height || fb.width > 8192 || fb.height > 8192 || fb.pitches[0] < fb.width * 4 ||
        fb.width != crtc.mode.hdisplay || fb.height != crtc.mode.vdisplay) goto done;
    const uint64_t length = (uint64_t)fb.offsets[0] + (uint64_t)fb.pitches[0] * fb.height;
    if (!length || length > 64 * 1024 * 1024) goto done;
    size = (size_t)length;
    const int logical_width = rotation % 2 ? (int)fb.height : (int)fb.width;
    const int logical_height = rotation % 2 ? (int)fb.width : (int)fb.height;
    if (logical_width != source_width || logical_height != source_height) goto done;
    struct drm_prime_handle prime = { .handle = fb.handles[0], .flags = DRM_CLOEXEC, .fd = -1 };
    if (control(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime)) goto done;
    dma = prime.fd;
    struct stat information;
    if (fstat(dma, &information) || information.st_size < 0 || (uint64_t)information.st_size < length) goto done;
    pixels = mmap(NULL, size, PROT_READ, MAP_SHARED, dma, 0);
    if (pixels == MAP_FAILED) goto done;
    struct dma_buf_sync sync = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
    if (!control(dma, DMA_BUF_IOCTL_SYNC, &sync)) syncing = 1;
    else if (errno != ENOTTY && errno != ENOSYS) goto done;
    const size_t row_bytes = (size_t)fb.width * 4;
    const size_t scanout_size = row_bytes * fb.height;
    if (scanout_capacity < scanout_size) {
        unsigned char *next = realloc(scanout_copy, scanout_size);
        if (!next) goto done;
        scanout_copy = next;
        scanout_capacity = scanout_size;
    }
    // Copy linear rows while the DMA buffer is mapped. Rotating directly on
    // uncached display memory reads a different source row for each pixel.
    const unsigned char *source = (const unsigned char *)pixels + fb.offsets[0];
    for (uint32_t y = 0; y < fb.height; ++y) {
        memcpy(scanout_copy + (size_t)y * row_bytes, source + (size_t)y * fb.pitches[0], row_bytes);
    }
    if (syncing) {
        struct dma_buf_sync end = { .flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ };
        syncing = 0;
        if (control(dma, DMA_BUF_IOCTL_SYNC, &end)) goto done;
    }
    const int edge = logical_width > logical_height ? logical_width : logical_height;
    frame_width = edge > max_size ? logical_width * max_size / edge : logical_width;
    frame_height = edge > max_size ? logical_height * max_size / edge : logical_height;
    if (frame_width < 1) frame_width = 1;
    if (frame_height < 1) frame_height = 1;
    const size_t output_size = (size_t)frame_width * frame_height * 4;
    if (frame_capacity < output_size) {
        unsigned char *next = realloc(frame, output_size);
        if (!next) goto done;
        frame = next; frame_capacity = output_size;
    }
    for (int y = 0; y < frame_height; ++y) {
        for (int x = 0; x < frame_width; ++x) {
            const int lx = x * logical_width / frame_width, ly = y * logical_height / frame_height;
            int px = lx, py = ly;
            if (rotation == 1) { px = ly; py = (int)fb.height - 1 - lx; }
            else if (rotation == 2) { px = (int)fb.width - 1 - lx; py = (int)fb.height - 1 - ly; }
            else if (rotation == 3) { px = (int)fb.width - 1 - ly; py = lx; }
            const unsigned char *pixel = scanout_copy + (size_t)py * row_bytes + (size_t)px * 4;
            unsigned char *out = frame + ((size_t)y * frame_width + x) * 4;
            out[0] = pixel[bgra ? 2 : 0]; out[1] = pixel[1]; out[2] = pixel[bgra ? 0 : 2]; out[3] = 255;
        }
    }
    result = 0;
done:
    if (syncing) {
        struct dma_buf_sync sync = { .flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ };
        if (control(dma, DMA_BUF_IOCTL_SYNC, &sync)) result = -1;
    }
    if (pixels != MAP_FAILED) munmap(pixels, size);
    if (dma >= 0) close(dma);
    for (unsigned i = 0; i < 4; ++i) {
        int duplicate = 0;
        for (unsigned j = 0; j < i; ++j) if (fb.handles[j] == fb.handles[i]) duplicate = 1;
        if (fb.handles[i] && !duplicate) {
            struct drm_gem_close handle = { .handle = fb.handles[i] };
            if (control(fd, DRM_IOCTL_GEM_CLOSE, &handle)) result = -1;
        }
    }
    return result;
}

static int send_all(int fd, const void *data, size_t size) {
    const unsigned char *bytes = data;
    while (size && !stopped) {
        const ssize_t count = send(fd, bytes, size, 0);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return -1;
        bytes += count; size -= (size_t)count;
    }
    return size ? -1 : 0;
}

static int send_frame(int client, unsigned char **compressed, size_t *capacity, uint64_t *bytes_sent) {
    const size_t raw_size = (size_t)frame_width * frame_height * 4;
    if (raw_size >= 1024 && *capacity < raw_size) {
        unsigned char *next = realloc(*compressed, raw_size);
        if (next) { *compressed = next; *capacity = raw_size; }
    }
    size_t length = 0;
    if (*capacity >= raw_size) {
        length = tdefl_compress_mem_to_mem(*compressed, raw_size, frame, raw_size,
                                          TDEFL_WRITE_ZLIB_HEADER | TDEFL_GREEDY_PARSING_FLAG | 1);
    }
    const int packed = length > 0 && length < raw_size;
    const uint32_t header[] = {
        htonl(packed ? 0x48435233 : 0x48435232), htonl(frame_width), htonl(frame_height), htonl(frame_width * 4),
        htonl((uint32_t)(packed ? length : raw_size)), htonl(source_width), htonl(source_height), 0
    };
    const size_t payload_size = packed ? length : raw_size;
    if (send_all(client, header, sizeof(header)) ||
        send_all(client, packed ? *compressed : frame, payload_size)) return -1;
    *bytes_sent += payload_size;
    return 0;
}
static int number(const char *text) {
    char *end = NULL; errno = 0;
    const long value = strtol(text, &end, 10);
    return errno || !*text || *end || value < 0 || value > INT_MAX ? -1 : (int)value;
}

int main(int argc, char **argv) {
    int port = 0;
    if (!(argc & 1)) return 2;
    for (int i = 1; i + 1 < argc; i += 2) {
        const int value = number(argv[i + 1]);
        if (value < 0) return 2;
        if (!strcmp(argv[i], "-p")) port = value;
        else if (!strcmp(argv[i], "-w")) source_width = value;
        else if (!strcmp(argv[i], "-h")) source_height = value;
        else if (!strcmp(argv[i], "-r")) rotation = value;
        else if (!strcmp(argv[i], "-f")) fps = value;
        else if (!strcmp(argv[i], "-m")) max_size = value;
        else if (!strcmp(argv[i], "-b")) { if (value > 20000000) return 2; }
        else return 2;
    }
    if (port < 1024 || port > 65535 || source_width < 1 || source_height < 1 || source_width > 8192 ||
        source_height > 8192 || rotation > 3 || fps < 1 || fps > 60 || max_size < 1 || max_size > 8192) return 2;
    if (fps > 10) fps = 10;
    if (max_size > 1280) max_size = 1280;
    signal(SIGPIPE, SIG_IGN); signal(SIGTERM, stop_signal); signal(SIGINT, stop_signal);
    const int drm = open("/dev/dri/card0", O_RDONLY | O_CLOEXEC);
    if (drm < 0) { perror("DRM capture unavailable"); return 3; }
    struct drm_set_client_cap cap = { .capability = DRM_CLIENT_CAP_UNIVERSAL_PLANES, .value = 1 };
    if (control(drm, DRM_IOCTL_SET_CLIENT_CAP, &cap) || capture_frame(drm)) {
        fprintf(stderr, "DRM capture unavailable: need a readable single-plane linear RGB display matching its geometry\n");
        close(drm); free(frame); free(scanout_copy); return 3;
    }
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) { close(drm); free(frame); free(scanout_copy); return 4; }
    int reuse = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in address = {0};
    address.sin_family = AF_INET; address.sin_port = htons(port); address.sin_addr.s_addr = htonl(0x7f000001U);
    if (bind(listener, (struct sockaddr *)&address, sizeof(address)) || listen(listener, 1)) {
        close(listener); close(drm); free(frame); free(scanout_copy); return 4;
    }
    fprintf(stderr, "DRM capture ready: %dx%d, rotation=%d, max %d FPS; read-only, no audio\n", source_width, source_height, rotation, fps);
    struct pollfd incoming = { .fd = listener, .events = POLLIN };
    if (poll(&incoming, 1, 15000) <= 0 || stopped) { close(listener); close(drm); free(frame); free(scanout_copy); return 5; }
    const int client = accept(listener, NULL, NULL); close(listener);
    if (client < 0) { close(drm); free(frame); free(scanout_copy); return 5; }
    struct timeval timeout = { .tv_sec = 3 };
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    unsigned long frames = 0;
    uint64_t bytes_sent = 0;
    unsigned char *compressed = NULL;
    size_t compressed_capacity = 0;
    while (!stopped) {
        struct pollfd peer = { .fd = client, .events = POLLIN | POLLHUP | POLLERR };
        if (poll(&peer, 1, 0) > 0) {
            if (peer.revents & (POLLHUP | POLLERR)) break;
            char data[128];
            if ((peer.revents & POLLIN) && recv(client, data, sizeof(data), 0) <= 0) break;
        }
        if (capture_frame(drm)) { fprintf(stderr, "DRM display layout changed or is no longer readable\n"); break; }
        if (send_frame(client, &compressed, &compressed_capacity, &bytes_sent)) break;
        ++frames;
        struct timespec pause = { .tv_sec = 1 / fps, .tv_nsec = (1000000000L / fps) % 1000000000L };
        while (nanosleep(&pause, &pause) && errno == EINTR && !stopped) {}
    }
    shutdown(client, SHUT_RDWR); close(client); close(drm); free(frame);
    free(compressed);
    free(scanout_copy);
    fprintf(stderr, "DRM capture stopped after %lu frames, %llu payload bytes sent\n",
            frames, (unsigned long long)bytes_sent);
    return 0;
}
