// rtspv: minimal RTSP viewer. Software decode by default; --vaapi decodes on
// VAAPI and presents a linux-dmabuf zero-copy subsurface. Esc/q quits.
// Letterboxed. Native Wayland only.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <linux/input-event-codes.h>
#include <wayland-client.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/pixdesc.h>
#include "protocol/xdg-shell-client-protocol.h"
#include "protocol/viewporter-client-protocol.h"
#include "protocol/linux-dmabuf-unstable-v1-client-protocol.h"

#define DRM_FORMAT_NV12 0x3231564e
#define MAX_BUFS 64
#define MAX_MODS 64
#define SW_BUFS 3

typedef struct {
    struct wl_buffer *buf;
    uint8_t *data;
    int stride, w, h, busy;
} SwBuf;

typedef struct {
    VASurfaceID surface;
    struct wl_buffer *buf;
    AVFrame *held;
    int busy;
    int w, h;
} Buf;

typedef struct {
    struct wl_display *dpy;
    struct wl_registry *registry;
    struct wl_compositor *comp;
    struct wl_shm *shm;
    struct wl_subcompositor *subcomp;
    struct xdg_wm_base *wm;
    struct zwp_linux_dmabuf_v1 *dmabuf;
    struct wp_viewporter *viewporter;
    struct wl_seat *seat;
    struct wl_keyboard *kbd;

    struct wl_surface *parent, *video;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    struct wl_subsurface *sub;
    struct wp_viewport *parent_vp, *video_vp;
    struct wl_buffer *bg;

    int w, h;               // logical window size
    int vw, vh;             // visible video size
    int configured, quit;

    uint64_t nv12_mods[MAX_MODS];
    int nv12_nmods;
    int have_nv12;

    int use_vaapi;
    AVBufferRef *hwdev;

    VADisplay vad;
    int va_fd;
    Buf bufs[MAX_BUFS];
    int nbufs;
    int warned_export;

    SwBuf sw[SW_BUFS];
    int sw_n, sw_w, sw_h;
    int *xmap;
    int map_dw, map_sw;
    int warned_sw;
    int channel, channel_pending, max_channel;
    struct wl_pointer *ptr;
    double scroll_acc, last_scroll;
} App;

struct rtsp_job {
    const char *url;
    int udp;
    AVFormatContext *fc;
    int err;
};

// Opened on a worker thread so the RTSP handshake overlaps VAAPI init.
static void *rtsp_open_thread(void *p) {
    struct rtsp_job *j = p;
    AVDictionary *o = NULL;
    av_dict_set(&o, "rtsp_transport", j->udp ? "udp" : "tcp", 0);
    av_dict_set(&o, "tcp_nodelay", "1", 0);
    av_dict_set(&o, "fflags", "nobuffer", 0);
    av_dict_set(&o, "probesize", "32", 0);
    av_dict_set(&o, "analyzeduration", "0", 0);
    av_dict_set(&o, "timeout", "5000000", 0);      // socket timeout, us
    av_dict_set(&o, "max_delay", "0", 0);
    j->err = avformat_open_input(&j->fc, j->url, NULL, &o);
    av_dict_free(&o);
    return NULL;
}

static enum AVPixelFormat pick_vaapi(AVCodecContext *c, const enum AVPixelFormat *f) {
    for (; *f != AV_PIX_FMT_NONE; f++)
        if (*f == AV_PIX_FMT_VAAPI) return *f;
    return AV_PIX_FMT_NONE;
}

// rtspv.conf in the directory holding the executable, so the config travels
// with the binary. Falls back to the argv[0] directory if /proc is unavailable.
static const char *config_path(char *buf, size_t n, const char *argv0) {
    static const char suffix[] = "/rtspv.conf";
    ssize_t len = readlink("/proc/self/exe", buf, n - 1);
    if (len > 0) {
        buf[len] = 0;
    } else {
        snprintf(buf, n, "%s", argv0);
    }
    char *slash = strrchr(buf, '/');
    if (slash && (size_t)(slash - buf) + sizeof suffix <= n) {
        memcpy(slash, suffix, sizeof suffix);
        return buf;
    }
    snprintf(buf, n, "rtspv.conf");
    return buf;
}

static int get_channel(const char *url) {
    const char *p = strstr(url, "channel=");
    if (!p) return -1;
    return atoi(p + 8);
}

static int channel_step(int cur, int step, int max) {
    if (max < 1) return -1;
    if (cur < 1 || cur > max) cur = step > 0 ? 0 : 1;
    int n = cur + step;
    if (n > max) n = 1;
    if (n < 1) n = max;
    return n;
}

static int set_channel(char *url, size_t cap, int ch) {
    char *p = strstr(url, "channel=");
    if (!p) return -1;
    p += 8;
    char *end = p;
    while (*end >= '0' && *end <= '9') end++;
    char num[32];
    int n = snprintf(num, sizeof num, "%d", ch);
    if (n < 0) return -1;
    size_t tail = strlen(end);
    if ((size_t)(p - url) + (size_t)n + tail + 1 > cap) return -1;
    memmove(p + n, end, tail + 1);
    memcpy(p, num, (size_t)n);
    return 0;
}

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
    return s;
}

// Plain-text config. A line holding a bare rtsp:// URL works, or use
// "url = rtsp://..." plus optional "transport = tcp|udp". '#' starts a comment.
// Returns 1 if a URL was found, 0 if read but empty, -1 if unreadable.
static int load_config(const char *path, char *url, size_t url_size, int *udp,
                       int *max_channel) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[8192];
    int found = 0;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *s = trim(line);
        if (!*s || *s == '#') continue;
        if (!strncasecmp(s, "rtsp://", 7) || !strncasecmp(s, "rtsps://", 8)) {
            snprintf(url, url_size, "%s", s);
            found = 1;
            continue;
        }
        char *eq = strchr(s, '=');
        if (!eq) { fprintf(stderr, "warning: %s: ignoring line '%s'\n", path, s); continue; }
        *eq = 0;
        char *key = trim(s), *val = trim(eq + 1);
        if (!strcasecmp(key, "url")) {
            snprintf(url, url_size, "%s", val);
            found = 1;
        } else if (!strcasecmp(key, "transport")) {
            if (!strcasecmp(val, "udp")) *udp = 1;
            else if (!strcasecmp(val, "tcp")) *udp = 0;
            else fprintf(stderr, "warning: %s: unknown transport '%s'\n", path, val);
        } else if (!strcasecmp(key, "max_channel")) {
            int v = atoi(val);
            if (v >= 1) *max_channel = v;
            else fprintf(stderr, "warning: %s: invalid max_channel '%s'\n", path, val);
        } else {
            fprintf(stderr, "warning: %s: unknown key '%s'\n", path, key);
        }
    }
    fclose(f);
    return found;
}

// Largest aspect-correct rectangle centered inside ww x wh (letterbox/pillarbox).
static void fit_rect(int vw, int vh, int ww, int wh, int *dx, int *dy, int *dw, int *dh) {
    if (vw <= 0 || vh <= 0 || ww <= 0 || wh <= 0) {
        *dx = *dy = *dw = *dh = 0;
        return;
    }
    int64_t w = ww, h = (int64_t)ww * vh / vw;
    if (h > wh) { h = wh; w = (int64_t)wh * vw / vh; }
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    *dw = (int)w; *dh = (int)h;
    *dx = (ww - *dw) / 2;
    *dy = (wh - *dh) / 2;
}

static void flush_dpy(struct wl_display *dpy) {
    while (wl_display_flush(dpy) < 0) {
        if (errno != EAGAIN) return;
        struct pollfd p = { wl_display_get_fd(dpy), POLLOUT, 0 };
        if (poll(&p, 1, -1) < 0) return;
    }
}

// Wayland pump; timeout_ms < 0 blocks, 0 polls, > 0 waits up to that long.
static void pump(App *a, int timeout_ms) {
    struct wl_display *dpy = a->dpy;
    while (wl_display_prepare_read(dpy) != 0) {
        if (wl_display_dispatch_pending(dpy) < 0) { a->quit = 1; return; }
    }
    if (wl_display_flush(dpy) < 0 && errno != EAGAIN) {
        wl_display_cancel_read(dpy);
        a->quit = 1;
        return;
    }
    struct pollfd p = { wl_display_get_fd(dpy), POLLIN, 0 };
    int r = poll(&p, 1, timeout_ms);
    if (r > 0) {
        if (wl_display_read_events(dpy) < 0) a->quit = 1;
    } else {
        wl_display_cancel_read(dpy);
    }
    if (wl_display_dispatch_pending(dpy) < 0) a->quit = 1;
}

static void update_video(App *a) {
    if (!a->configured || !a->sub || !a->video_vp || a->vw <= 0 || a->vh <= 0)
        return;
    int dx, dy, dw, dh;
    fit_rect(a->vw, a->vh, a->w, a->h, &dx, &dy, &dw, &dh);
    wl_subsurface_set_position(a->sub, dx, dy);
    wp_viewport_set_source(a->video_vp,
                           wl_fixed_from_int(0), wl_fixed_from_int(0),
                           wl_fixed_from_int(a->vw), wl_fixed_from_int(a->vh));
    wp_viewport_set_destination(a->video_vp, dw, dh);
    wl_surface_commit(a->video);
    wl_surface_commit(a->parent);
}

static struct wl_buffer *create_bg(App *a) {
    int fd = memfd_create("rtspv-bg", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    if (ftruncate(fd, 4) < 0) { close(fd); return NULL; }
    void *p = mmap(NULL, 4, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { close(fd); return NULL; }
    *(uint32_t *)p = 0xff000000;
    munmap(p, 4);
    struct wl_shm_pool *pool = wl_shm_create_pool(a->shm, fd, 4);
    struct wl_buffer *b = wl_shm_pool_create_buffer(pool, 0, 1, 1, 4,
                                                    WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    flush_dpy(a->dpy);
    close(fd);
    return b;
}

static void buf_release(void *data, struct wl_buffer *buf) {
    (void)buf;
    Buf *b = data;
    b->busy = 0;
    if (b->held) av_frame_unref(b->held);
}

static const struct wl_buffer_listener buf_listener = {
    .release = buf_release,
};

static int nv12_mod_supported(App *a, uint64_t mod) {
    for (int i = 0; i < a->nv12_nmods; i++)
        if (a->nv12_mods[i] == mod) return 1;
    return 0;
}

static void close_desc(VADRMPRIMESurfaceDescriptor *d) {
    for (uint32_t i = 0; i < d->num_objects; i++)
        if (d->objects[i].fd >= 0) close(d->objects[i].fd);
}

static void drop_cache(App *a) {
    for (int i = 0; i < a->nbufs; i++) {
        if (a->bufs[i].buf) wl_buffer_destroy(a->bufs[i].buf);
        if (a->bufs[i].held) av_frame_free(&a->bufs[i].held);
    }
    a->nbufs = 0;
}

static Buf *new_buf(App *a, VASurfaceID sid, AVFrame *fr) {
    VADRMPRIMESurfaceDescriptor d;
    memset(&d, 0, sizeof d);
    VAStatus st = vaExportSurfaceHandle(a->vad, sid,
            VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
            VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &d);
    if (st != VA_STATUS_SUCCESS) {
        if (!a->warned_export) {
            fprintf(stderr, "vaExportSurfaceHandle failed: %s\n", vaErrorStr(st));
            a->warned_export = 1;
        }
        return NULL;
    }
    uint32_t total_planes = 0;
    for (uint32_t i = 0; i < d.num_layers && i < 4; i++)
        total_planes += d.layers[i].num_planes;
    if (d.fourcc != DRM_FORMAT_NV12 || d.num_layers < 1 || d.num_layers > 4 ||
        total_planes != 2) {
        if (!a->warned_export) {
            fprintf(stderr, "unsupported dmabuf format/layout (fourcc %.4s, %u layers, %u planes)\n",
                    (char *)&d.fourcc, d.num_layers, total_planes);
            a->warned_export = 1;
        }
        close_desc(&d);
        return NULL;
    }
    uint64_t mod = d.objects[d.layers[0].object_index[0]].drm_format_modifier;
    if (!nv12_mod_supported(a, mod)) {
        if (!a->warned_export) {
            fprintf(stderr, "compositor does not support NV12 modifier 0x%llx\n",
                    (unsigned long long)mod);
            a->warned_export = 1;
        }
        close_desc(&d);
        return NULL;
    }
    if (a->nbufs >= MAX_BUFS) {
        fprintf(stderr, "dmabuf cache full, dropping frame\n");
        close_desc(&d);
        return NULL;
    }

    Buf *b = &a->bufs[a->nbufs];
    memset(b, 0, sizeof *b);
    b->surface = sid;
    b->w = (int)d.width;
    b->h = (int)d.height;
    b->held = av_frame_alloc();
    if (!b->held) { close_desc(&d); return NULL; }

    struct zwp_linux_buffer_params_v1 *params =
        zwp_linux_dmabuf_v1_create_params(a->dmabuf);
    if (!params) { av_frame_free(&b->held); close_desc(&d); return NULL; }
    uint32_t plane = 0;
    for (uint32_t l = 0; l < d.num_layers; l++) {
        for (uint32_t p = 0; p < d.layers[l].num_planes; p++) {
            uint32_t obj = d.layers[l].object_index[p];
            if (obj >= d.num_objects) continue;
            zwp_linux_buffer_params_v1_add(params, d.objects[obj].fd, plane++,
                                           d.layers[l].offset[p],
                                           d.layers[l].pitch[p],
                                           (uint32_t)(mod >> 32), (uint32_t)mod);
        }
    }
    b->buf = zwp_linux_buffer_params_v1_create_immed(params, d.width, d.height,
                                                     DRM_FORMAT_NV12, 0);
    zwp_linux_buffer_params_v1_destroy(params);
    flush_dpy(a->dpy);
    close_desc(&d);
    if (!b->buf) {
        av_frame_free(&b->held);
        return NULL;
    }
    wl_buffer_add_listener(b->buf, &buf_listener, b);
    a->nbufs++;
    (void)fr;
    return b;
}

static Buf *get_buf(App *a, VASurfaceID sid, AVFrame *fr) {
    for (int i = 0; i < a->nbufs; i++)
        if (a->bufs[i].surface == sid) return &a->bufs[i];
    return new_buf(a, sid, fr);
}

static void present_vaapi(App *a, AVFrame *fr) {
    if (!a->configured || fr->format != AV_PIX_FMT_VAAPI) return;
    if (fr->width != a->vw || fr->height != a->vh) {
        a->vw = fr->width;
        a->vh = fr->height;
        drop_cache(a);
    }
    VASurfaceID sid = (VASurfaceID)(uintptr_t)fr->data[3];
    Buf *b = get_buf(a, sid, fr);
    if (!b || b->busy) return;
    if (av_frame_ref(b->held, fr) < 0) return;
    b->busy = 1;
    wl_surface_attach(a->video, b->buf, 0, 0);
    wl_surface_damage_buffer(a->video, 0, 0, b->w, b->h);
    int dx, dy, dw, dh;
    fit_rect(fr->width, fr->height, a->w, a->h, &dx, &dy, &dw, &dh);
    wl_subsurface_set_position(a->sub, dx, dy);
    wp_viewport_set_source(a->video_vp,
                           wl_fixed_from_int(0), wl_fixed_from_int(0),
                           wl_fixed_from_int(fr->width), wl_fixed_from_int(fr->height));
    wp_viewport_set_destination(a->video_vp, dw, dh);
    wl_surface_commit(a->video);
    wl_surface_commit(a->parent);
    flush_dpy(a->dpy);
}

static inline uint8_t clamp_u8(int v) {
    return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
}

static void sw_release(void *data, struct wl_buffer *buf) {
    (void)buf;
    ((SwBuf *)data)->busy = 0;
}

static const struct wl_buffer_listener sw_listener = {
    .release = sw_release,
};

static void sw_destroy(App *a) {
    for (int i = 0; i < a->sw_n; i++) {
        if (a->sw[i].buf) wl_buffer_destroy(a->sw[i].buf);
        if (a->sw[i].data)
            munmap(a->sw[i].data, (size_t)a->sw[i].stride * a->sw[i].h);
    }
    a->sw_n = 0;
    a->sw_w = a->sw_h = 0;
    free(a->xmap);
    a->xmap = NULL;
    a->map_dw = a->map_sw = 0;
}

static int sw_new_buf(App *a) {
    if (a->sw_n >= SW_BUFS) return -1;
    SwBuf *b = &a->sw[a->sw_n];
    memset(b, 0, sizeof *b);
    int stride = a->w * 4;
    size_t size = (size_t)stride * a->h;
    int fd = memfd_create("rtspv-frame", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size) < 0) { close(fd); return -1; }
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { close(fd); return -1; }
    struct wl_shm_pool *pool = wl_shm_create_pool(a->shm, fd, (int32_t)size);
    b->buf = wl_shm_pool_create_buffer(pool, 0, a->w, a->h, stride,
                                       WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    flush_dpy(a->dpy);
    close(fd);
    if (!b->buf) { munmap(p, size); return -1; }
    b->data = p;
    b->stride = stride;
    b->w = a->w;
    b->h = a->h;
    wl_buffer_add_listener(b->buf, &sw_listener, b);
    a->sw_n++;
    return 0;
}

// Only one full-window buffer is needed to map the surface; the others are
// created on demand. New memfd pages already read as zero, so no memset here.
static int sw_create(App *a) {
    sw_destroy(a);
    if (a->w <= 0 || a->h <= 0) return -1;
    if (sw_new_buf(a) < 0) return -1;
    a->sw_w = a->w;
    a->sw_h = a->h;
    return 0;
}

static void sw_show_black(App *a) {
    if (a->sw_n == 0 && sw_new_buf(a) < 0) return;
    for (int i = 0; i < a->sw_n; i++) {
        SwBuf *b = &a->sw[i];
        if (b->busy) continue;
        b->busy = 1;
        wl_surface_attach(a->parent, b->buf, 0, 0);
        wl_surface_damage_buffer(a->parent, 0, 0, b->w, b->h);
        wl_surface_commit(a->parent);
        flush_dpy(a->dpy);
        return;
    }
}

// Convert YUV420P/NV12 (8- or 10-bit) into the BGRX rectangle at (ox, oy).
static void yuv_to_bgrx(AVFrame *fr, uint8_t *dst, int dls,
                        int ox, int oy, int dw, int dh, const int *xmap) {
    int semi = fr->format == AV_PIX_FMT_NV12 || fr->format == AV_PIX_FMT_P010LE;
    int ten = fr->format == AV_PIX_FMT_YUV420P10LE || fr->format == AV_PIX_FMT_P010LE;
    int full = fr->color_range == AVCOL_RANGE_JPEG ||
               fr->format == AV_PIX_FMT_YUVJ420P;
    int hd = fr->colorspace == AVCOL_SPC_BT709 ||
             (fr->colorspace == AVCOL_SPC_UNSPECIFIED && fr->height >= 720);
    int vw = fr->width, vh = fr->height;
    int cy = full ? 256 : 298;
    int offy = full ? 0 : 16;
    int crv, cgu, cgv, cbu;
    if (hd) {
        if (full) { crv = 403; cgu = 48; cgv = 120; cbu = 475; }
        else      { crv = 459; cgu = 55; cgv = 136; cbu = 541; }
    } else {
        if (full) { crv = 359; cgu = 88; cgv = 183; cbu = 454; }
        else      { crv = 409; cgu = 100; cgv = 208; cbu = 516; }
    }

    for (int dy = 0; dy < dh; dy++) {
        int sy = (int)((int64_t)dy * vh / dh);
        const uint8_t *yrow = fr->data[0] + (size_t)sy * fr->linesize[0];
        const uint8_t *urow = fr->data[1] + (size_t)(sy >> 1) * fr->linesize[1];
        const uint8_t *vrow = semi ? NULL :
            fr->data[2] + (size_t)(sy >> 1) * fr->linesize[2];
        uint32_t *out = (uint32_t *)(dst + (size_t)(oy + dy) * dls) + ox;
        for (int dx = 0; dx < dw; dx++) {
            int sx = xmap ? xmap[dx]
                          : vw == dw ? dx : (int)((int64_t)dx * vw / dw);
            int Y, U, V;
            if (ten) {
                Y = ((const uint16_t *)yrow)[sx] >> 2;
                if (semi) {
                    const uint16_t *uv = (const uint16_t *)(urow + (sx >> 1) * 4);
                    U = uv[0] >> 2;
                    V = uv[1] >> 2;
                } else {
                    U = ((const uint16_t *)urow)[sx >> 1] >> 2;
                    V = ((const uint16_t *)vrow)[sx >> 1] >> 2;
                }
            } else {
                Y = yrow[sx];
                if (semi) {
                    const uint8_t *uv = urow + (sx >> 1) * 2;
                    U = uv[0];
                    V = uv[1];
                } else {
                    U = urow[sx >> 1];
                    V = vrow[sx >> 1];
                }
            }
            int c = cy * (Y - offy);
            int d = U - 128;
            int e = V - 128;
            int r = clamp_u8((c + crv * e + 128) >> 8);
            int g = clamp_u8((c - cgu * d - cgv * e + 128) >> 8);
            int bl = clamp_u8((c + cbu * d + 128) >> 8);
            out[dx] = (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)bl;
        }
    }
}

static void present_sw(App *a, AVFrame *fr) {
    if (!a->configured) return;
    switch (fr->format) {
    case AV_PIX_FMT_YUV420P:
    case AV_PIX_FMT_YUVJ420P:
    case AV_PIX_FMT_YUV420P10LE:
    case AV_PIX_FMT_NV12:
    case AV_PIX_FMT_P010LE:
        break;
    default:
        if (!a->warned_sw) {
            fprintf(stderr, "unsupported software pixel format %s\n",
                    av_get_pix_fmt_name(fr->format));
            a->warned_sw = 1;
        }
        return;
    }
    if (a->sw_n == 0 || a->sw_w != a->w || a->sw_h != a->h) {
        if (sw_create(a) < 0) return;
    }
    SwBuf *b = NULL;
    for (int i = 0; i < a->sw_n; i++)
        if (!a->sw[i].busy) { b = &a->sw[i]; break; }
    if (!b && a->sw_n < SW_BUFS && sw_new_buf(a) == 0)
        b = &a->sw[a->sw_n - 1];
    if (!b) return;

    int dx, dy, dw, dh;
    fit_rect(fr->width, fr->height, a->w, a->h, &dx, &dy, &dw, &dh);
    if (a->map_dw != dw || a->map_sw != fr->width) {
        free(a->xmap);
        a->xmap = NULL;
        a->map_dw = dw;
        a->map_sw = fr->width;
        if (dw != fr->width) {
            a->xmap = malloc(sizeof *a->xmap * dw);
            if (a->xmap)
                for (int x = 0; x < dw; x++) a->xmap[x] = x * fr->width / dw;
        }
    }
    memset(b->data, 0, (size_t)b->stride * b->h);
    yuv_to_bgrx(fr, b->data, b->stride, dx, dy, dw, dh, a->xmap);
    b->busy = 1;
    wl_surface_attach(a->parent, b->buf, 0, 0);
    wl_surface_damage_buffer(a->parent, 0, 0, a->w, a->h);
    wl_surface_commit(a->parent);
    flush_dpy(a->dpy);
}

static void present(App *a, AVFrame *fr) {
    if (!a->configured) return;
    if (a->use_vaapi) present_vaapi(a, fr);
    else present_sw(a, fr);
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

// Bounded packet queue: the RTSP reader runs in its own thread so the main loop
// can keep servicing Wayland events (buffer releases, resize, keyboard) even
// when the socket is idle or bursty.
#define PKTQ_CAP 4
typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    AVPacket *items[PKTQ_CAP];
    int head, count;
    int eof, stop;
} PktQueue;

static void queue_init(PktQueue *q) {
    memset(q, 0, sizeof *q);
    pthread_mutex_init(&q->lock, NULL);
    pthread_cond_init(&q->cond, NULL);
}

static int queue_push(PktQueue *q, AVPacket *pkt) {
    pthread_mutex_lock(&q->lock);
    while (q->count == PKTQ_CAP && !q->stop)
        pthread_cond_wait(&q->cond, &q->lock);
    if (q->stop) {
        pthread_mutex_unlock(&q->lock);
        return -1;
    }
    q->items[(q->head + q->count) % PKTQ_CAP] = pkt;
    q->count++;
    pthread_cond_broadcast(&q->cond);
    pthread_mutex_unlock(&q->lock);
    return 0;
}

static AVPacket *queue_pop(PktQueue *q, int timeout_ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += (long)timeout_ms * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += ts.tv_nsec / 1000000000L;
        ts.tv_nsec %= 1000000000L;
    }
    pthread_mutex_lock(&q->lock);
    if (q->count == 0 && !q->eof)
        pthread_cond_timedwait(&q->cond, &q->lock, &ts);
    AVPacket *pkt = NULL;
    if (q->count > 0) {
        pkt = q->items[q->head];
        q->head = (q->head + 1) % PKTQ_CAP;
        q->count--;
        pthread_cond_broadcast(&q->cond);
    }
    pthread_mutex_unlock(&q->lock);
    return pkt;
}

static int queue_done(PktQueue *q) {
    pthread_mutex_lock(&q->lock);
    int done = q->eof && q->count == 0;
    pthread_mutex_unlock(&q->lock);
    return done;
}

static void queue_stop(PktQueue *q) {
    pthread_mutex_lock(&q->lock);
    q->stop = 1;
    pthread_cond_broadcast(&q->cond);
    pthread_mutex_unlock(&q->lock);
}

typedef struct {
    AVFormatContext *fc;
    AVCodecContext *cc;
    PktQueue q;
    pthread_t reader;
    int vi;
    AVRational tb;
    int stopped;
    int reader_started;
    int first_frame;
    int64_t start_pts, last_pts;
    double start_wall;
} Stream;



struct read_job {
    AVFormatContext *fc;
    PktQueue *q;
};

static void *packet_thread(void *p) {
    struct read_job *j = p;
    for (;;) {
        AVPacket *pkt = av_packet_alloc();
        if (!pkt) break;
        if (av_read_frame(j->fc, pkt) < 0) {
            av_packet_free(&pkt);
            break;
        }
        if (queue_push(j->q, pkt) < 0) {
            av_packet_free(&pkt);
            break;
        }
    }
    avformat_close_input(&j->fc);
    pthread_mutex_lock(&j->q->lock);
    j->q->eof = 1;
    pthread_cond_broadcast(&j->q->cond);
    pthread_mutex_unlock(&j->q->lock);
    free(j);
    return NULL;
}

// Space frames out by their PTS so network bursts don't turn into display
// bursts. If we're behind, frames are shown immediately.
static void present_paced(App *a, Stream *s, AVFrame *fr) {
    if (fr->pts != AV_NOPTS_VALUE && s->tb.num > 0 && s->tb.den > 0) {
        if (s->start_pts == AV_NOPTS_VALUE ||
            fr->pts < s->last_pts ||
            av_rescale_q(fr->pts - s->start_pts, s->tb, (AVRational){1, 1000000}) > 5000000) {
            s->start_pts = fr->pts;
            s->start_wall = now_ms();
        } else {
            int64_t delta_us = av_rescale_q(fr->pts - s->start_pts, s->tb,
                                            (AVRational){1, 1000000});
            double due = s->start_wall + (double)delta_us / 1000.0;
            for (;;) {
                double now = now_ms();
                if (now >= due || a->quit) break;
                int wait = (int)(due - now);
                if (wait > 10) wait = 10;
                pump(a, wait);
            }
        }
        s->last_pts = fr->pts;
    }
    present(a, fr);
}

static void stream_stop(Stream *s, int join) {
    if (!s || s->stopped) return;
    s->stopped = 1;
    queue_stop(&s->q);
    if (s->cc) avcodec_free_context(&s->cc);
    AVPacket *pkt;
    while ((pkt = queue_pop(&s->q, 0))) av_packet_free(&pkt);
    if (join && s->reader_started) {
        pthread_join(s->reader, NULL);
        s->reader_started = 0;
    }
}

static void stream_drain(App *a, Stream *s, AVFrame *fr) {
    while (!s->stopped && avcodec_receive_frame(s->cc, fr) >= 0) {
        s->first_frame = 1;
        present_paced(a, s, fr);
        av_frame_unref(fr);
    }
}

static void stream_packet(App *a, Stream *s, AVPacket *pkt, AVFrame *fr) {
    if (s->stopped || pkt->stream_index != s->vi) return;
    int sr;
    while ((sr = avcodec_send_packet(s->cc, pkt)) == AVERROR(EAGAIN)) {
        stream_drain(a, s, fr);
        pump(a, 5);
        if (a->quit || s->stopped) return;
    }
    if (sr >= 0) stream_drain(a, s, fr);
}

static int stream_setup(App *a, Stream *s, AVFormatContext *fc, const char *label) {
    memset(s, 0, sizeof *s);
    s->fc = fc;
    s->vi = -1;
    for (unsigned i = 0; i < fc->nb_streams; i++)
        if (fc->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            s->vi = i;
            break;
        }
    if (s->vi < 0) {
        fprintf(stderr, "%s: no video stream\n", label);
        return -1;
    }
    for (unsigned i = 0; i < fc->nb_streams; i++)
        if ((int)i != s->vi) fc->streams[i]->discard = AVDISCARD_ALL;
    AVCodecParameters *par = fc->streams[s->vi]->codecpar;
    const AVCodec *codec = avcodec_find_decoder(par->codec_id);
    AVCodecContext *cc = avcodec_alloc_context3(codec);
    if (!cc) { fprintf(stderr, "%s: decoder alloc failed\n", label); return -1; }
    if (avcodec_parameters_to_context(cc, par) < 0) {
        fprintf(stderr, "%s: codec parameters failed\n", label);
        avcodec_free_context(&cc);
        return -1;
    }
    if (a->use_vaapi) {
        cc->hw_device_ctx = av_buffer_ref(a->hwdev);
        cc->get_format = pick_vaapi;
        cc->thread_count = 1;
        cc->extra_hw_frames = 4;
    } else {
        cc->thread_count = 1;
    }
    cc->flags |= AV_CODEC_FLAG_LOW_DELAY;
    cc->flags2 |= AV_CODEC_FLAG2_FAST;
    if (avcodec_open2(cc, codec, NULL) < 0) {
        fprintf(stderr, "%s: decoder open failed\n", label);
        avcodec_free_context(&cc);
        return -1;
    }
    s->cc = cc;
    s->tb = fc->streams[s->vi]->time_base;
    s->start_pts = s->last_pts = AV_NOPTS_VALUE;
    queue_init(&s->q);
    struct read_job *rj = malloc(sizeof *rj);
    if (!rj) { fprintf(stderr, "%s: read job alloc failed\n", label); return -1; }
    rj->fc = fc;
    rj->q = &s->q;
    if (pthread_create(&s->reader, NULL, packet_thread, rj) != 0) {
        fprintf(stderr, "%s: read thread failed\n", label);
        free(rj);
        return -1;
    }
    s->reader_started = 1;
    return 0;
}

// --- Wayland protocol listeners ---

static void wm_ping(void *data, struct xdg_wm_base *wm, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener wm_listener = {
    .ping = wm_ping,
};

static void surface_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    App *a = data;
    xdg_surface_ack_configure(xs, serial);
    a->configured = 1;
    if (a->use_vaapi) {
        if (!a->bg) a->bg = create_bg(a);
        if (a->bg) {
            wl_surface_attach(a->parent, a->bg, 0, 0);
            wp_viewport_set_source(a->parent_vp,
                                   wl_fixed_from_int(0), wl_fixed_from_int(0),
                                   wl_fixed_from_int(1), wl_fixed_from_int(1));
            wp_viewport_set_destination(a->parent_vp, a->w, a->h);
            wl_surface_damage_buffer(a->parent, 0, 0, 1, 1);
        }
        wl_surface_commit(a->parent);
        update_video(a);
    } else if (a->sw_n == 0 || a->sw_w != a->w || a->sw_h != a->h) {
        if (sw_create(a) == 0) {
            sw_show_black(a);
        } else {
            fprintf(stderr, "failed to create shm buffers\n");
        }
    }
}

static const struct xdg_surface_listener surface_listener = {
    .configure = surface_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *t,
                               int32_t w, int32_t h, struct wl_array *states) {
    (void)t; (void)states;
    App *a = data;
    if (w > 0) a->w = w;
    if (h > 0) a->h = h;
}

static void toplevel_close(void *data, struct xdg_toplevel *t) {
    (void)t;
    ((App *)data)->quit = 1;
}

static void toplevel_bounds(void *data, struct xdg_toplevel *t, int32_t w, int32_t h) {
    (void)data; (void)t; (void)w; (void)h;
}

static void toplevel_caps(void *data, struct xdg_toplevel *t, struct wl_array *caps) {
    (void)data; (void)t; (void)caps;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
    .configure_bounds = toplevel_bounds,
    .wm_capabilities = toplevel_caps,
};

static void kbd_keymap(void *data, struct wl_keyboard *kb, uint32_t format,
                       int32_t fd, uint32_t size) {
    (void)data; (void)kb; (void)format; (void)size;
    close(fd);
}

static void kbd_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
                      struct wl_surface *surface, struct wl_array *keys) {
    (void)data; (void)kb; (void)serial; (void)surface; (void)keys;
}

static void kbd_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
                      struct wl_surface *surface) {
    (void)data; (void)kb; (void)serial; (void)surface;
}

static void kbd_key(void *data, struct wl_keyboard *kb, uint32_t serial,
                    uint32_t time, uint32_t key, uint32_t state) {
    (void)kb; (void)serial; (void)time;
    App *a = data;
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED) return;
    if (key == KEY_ESC || key == KEY_Q) {
        a->quit = 1;
    } else if (key == KEY_UP || key == KEY_RIGHT) {
        int n = channel_step(a->channel, 1, a->max_channel);
        if (n > 0) a->channel_pending = n;
    } else if (key == KEY_DOWN || key == KEY_LEFT) {
        int n = channel_step(a->channel, -1, a->max_channel);
        if (n > 0) a->channel_pending = n;
    } else if (key >= KEY_1 && key <= KEY_9) {
        a->channel_pending = (int)(key - KEY_1) + 1;
    } else if (key == KEY_0) {
        a->channel_pending = 0;
    }
}

static void kbd_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
                          uint32_t dep, uint32_t lat, uint32_t lock, uint32_t grp) {
    (void)data; (void)kb; (void)serial; (void)dep; (void)lat; (void)lock; (void)grp;
}

static void kbd_repeat(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay) {
    (void)data; (void)kb; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener kbd_listener = {
    .keymap = kbd_keymap,
    .enter = kbd_enter,
    .leave = kbd_leave,
    .key = kbd_key,
    .modifiers = kbd_modifiers,
    .repeat_info = kbd_repeat,
};

static void ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
                      struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy) {
    (void)data; (void)p; (void)serial; (void)surface; (void)sx; (void)sy;
}
static void ptr_leave(void *data, struct wl_pointer *p, uint32_t serial,
                      struct wl_surface *surface) {
    (void)data; (void)p; (void)serial; (void)surface;
}
static void ptr_motion(void *data, struct wl_pointer *p, uint32_t time,
                       wl_fixed_t sx, wl_fixed_t sy) {
    (void)data; (void)p; (void)time; (void)sx; (void)sy;
}
static void ptr_button(void *data, struct wl_pointer *p, uint32_t serial,
                       uint32_t time, uint32_t button, uint32_t state) {
    (void)data; (void)p; (void)serial; (void)time; (void)button; (void)state;
}
static void ptr_frame(void *data, struct wl_pointer *p) {
    (void)data; (void)p;
}
static void ptr_axis_source(void *data, struct wl_pointer *p, uint32_t source) {
    (void)data; (void)p; (void)source;
}
static void ptr_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis) {
    (void)data; (void)p; (void)time; (void)axis;
}
static void ptr_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis, int32_t discrete) {
    (void)data; (void)p; (void)axis; (void)discrete;
}
static void ptr_axis(void *data, struct wl_pointer *p, uint32_t time,
                     uint32_t axis, wl_fixed_t value) {
    (void)p; (void)time;
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
    App *a = data;
    double now = now_ms();
    if (now - a->last_scroll < 200) return;
    a->scroll_acc += wl_fixed_to_double(value);
    if (a->scroll_acc <= -1.0 || a->scroll_acc >= 1.0) {
        int step = a->scroll_acc < 0 ? 1 : -1;
        int n = channel_step(a->channel, step, a->max_channel);
        if (n > 0) a->channel_pending = n;
        a->scroll_acc = 0;
        a->last_scroll = now;
    }
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = ptr_enter,
    .leave = ptr_leave,
    .motion = ptr_motion,
    .button = ptr_button,
    .axis = ptr_axis,
    .frame = ptr_frame,
    .axis_source = ptr_axis_source,
    .axis_stop = ptr_axis_stop,
    .axis_discrete = ptr_axis_discrete,
};

static void seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
    App *a = data;
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !a->kbd) {
        a->kbd = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(a->kbd, &kbd_listener, a);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && a->kbd) {
        wl_keyboard_destroy(a->kbd);
        a->kbd = NULL;
    }
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !a->ptr) {
        a->ptr = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(a->ptr, &pointer_listener, a);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && a->ptr) {
        wl_pointer_destroy(a->ptr);
        a->ptr = NULL;
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_caps,
    .name = seat_name,
};

static void dma_format(void *data, struct zwp_linux_dmabuf_v1 *d, uint32_t format) {
    (void)d;
    App *a = data;
    if (format == DRM_FORMAT_NV12) a->have_nv12 = 1;
}

static void dma_modifier(void *data, struct zwp_linux_dmabuf_v1 *d,
                         uint32_t format, uint32_t hi, uint32_t lo) {
    (void)d;
    App *a = data;
    if (format != DRM_FORMAT_NV12) return;
    a->have_nv12 = 1;
    uint64_t mod = ((uint64_t)hi << 32) | lo;
    for (int i = 0; i < a->nv12_nmods; i++)
        if (a->nv12_mods[i] == mod) return;
    if (a->nv12_nmods < MAX_MODS)
        a->nv12_mods[a->nv12_nmods++] = mod;
}

static const struct zwp_linux_dmabuf_v1_listener dmabuf_listener = {
    .format = dma_format,
    .modifier = dma_modifier,
};

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
                            const char *iface, uint32_t ver) {
    App *a = data;
    if (!strcmp(iface, wl_compositor_interface.name)) {
        a->comp = wl_registry_bind(reg, name, &wl_compositor_interface,
                                   ver < 4 ? ver : 4);
    } else if (!strcmp(iface, wl_shm_interface.name)) {
        a->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (!strcmp(iface, wl_subcompositor_interface.name)) {
        if (a->use_vaapi)
            a->subcomp = wl_registry_bind(reg, name, &wl_subcompositor_interface, 1);
    } else if (!strcmp(iface, xdg_wm_base_interface.name)) {
        a->wm = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(a->wm, &wm_listener, a);
    } else if (!strcmp(iface, zwp_linux_dmabuf_v1_interface.name)) {
        if (a->use_vaapi) {
            uint32_t v = ver < 3 ? ver : 3;
            a->dmabuf = wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface, v);
            zwp_linux_dmabuf_v1_add_listener(a->dmabuf, &dmabuf_listener, a);
        }
    } else if (!strcmp(iface, wp_viewporter_interface.name)) {
        if (a->use_vaapi)
            a->viewporter = wl_registry_bind(reg, name, &wp_viewporter_interface, 1);
    } else if (!strcmp(iface, wl_seat_interface.name)) {
        a->seat = wl_registry_bind(reg, name, &wl_seat_interface,
                                   ver < 5 ? ver : 5);
        wl_seat_add_listener(a->seat, &seat_listener, a);
    }
}

static void registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_remove,
};

static int wayland_setup(App *a) {
    a->dpy = wl_display_connect(NULL);
    if (!a->dpy) { fprintf(stderr, "no Wayland display\n"); return -1; }
    a->registry = wl_display_get_registry(a->dpy);
    wl_registry_add_listener(a->registry, &registry_listener, a);
    if (wl_display_roundtrip(a->dpy) < 0) return -1;
    if (a->use_vaapi && a->dmabuf && wl_display_roundtrip(a->dpy) < 0) return -1;

    if (!a->comp || !a->shm || !a->wm || !a->seat) {
        fprintf(stderr, "missing Wayland globals (need compositor, shm, xdg-shell, seat)\n");
        return -1;
    }
    if (a->use_vaapi &&
        (!a->subcomp || !a->dmabuf || !a->viewporter || !a->have_nv12)) {
        fprintf(stderr, "missing Wayland globals for VAAPI (need subcompositor, linux-dmabuf with NV12, viewporter)\n");
        return -1;
    }

    a->parent = wl_compositor_create_surface(a->comp);
    a->xdg_surface = xdg_wm_base_get_xdg_surface(a->wm, a->parent);
    xdg_surface_add_listener(a->xdg_surface, &surface_listener, a);
    a->toplevel = xdg_surface_get_toplevel(a->xdg_surface);
    xdg_toplevel_add_listener(a->toplevel, &toplevel_listener, a);
    xdg_toplevel_set_title(a->toplevel, "rtspv");
    xdg_toplevel_set_app_id(a->toplevel, "rtspv");
    if (a->use_vaapi) {
        a->parent_vp = wp_viewporter_get_viewport(a->viewporter, a->parent);
        a->video = wl_compositor_create_surface(a->comp);
        a->video_vp = wp_viewporter_get_viewport(a->viewporter, a->video);
        a->sub = wl_subcompositor_get_subsurface(a->subcomp, a->video, a->parent);
        wl_subsurface_set_desync(a->sub);
    }

    wl_surface_commit(a->parent);
    while (!a->configured && !a->quit && wl_display_dispatch(a->dpy) >= 0) {}
    return a->configured && !a->quit ? 0 : -1;
}

static int open_render_node(void) {
    const char *lv = getenv("LIBVA_DRIVER_NAME");
    if (lv && !strcasecmp(lv, "nvidia")) {
        for (int i = 128; i < 140; i++) {
            char path[64], vpath[128], vendor[16] = "";
            snprintf(path, sizeof path, "/dev/dri/renderD%d", i);
            int fd = open(path, O_RDWR | O_CLOEXEC);
            if (fd < 0) continue;
            snprintf(vpath, sizeof vpath, "/sys/class/drm/renderD%d/device/vendor", i);
            FILE *f = fopen(vpath, "r");
            if (f) { if (!fgets(vendor, sizeof vendor, f)) vendor[0] = 0; fclose(f); }
            if (!strncmp(vendor, "0x10de", 6)) return fd;
            close(fd);
        }
    }
    for (int i = 128; i < 140; i++) {
        char path[64];
        snprintf(path, sizeof path, "/dev/dri/renderD%d", i);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd >= 0) return fd;
    }
    return -1;
}

int main(int argc, char **argv) {
    // URL precedence: argv, $RTSP_URL, config file. Keeping it out of argv
    // avoids ps/shell history; a 0600 config avoids repeating the env export.
    char cfg_url[4096] = "";
    char cfg_buf[4096];
    int cfg_udp = 0, max_channel = 1;
    const char *cfg = config_path(cfg_buf, sizeof cfg_buf, argv[0]);
    int have_cfg = load_config(cfg, cfg_url, sizeof cfg_url, &cfg_udp, &max_channel);

    // Flags may appear anywhere; the first non-flag is the URL.
    const char *url = NULL;
    int udp = 0, udp_set = 0, use_vaapi = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--vaapi") || !strcmp(argv[i], "vaapi")) {
            use_vaapi = 1;
        } else if (!strcmp(argv[i], "udp")) {
            udp = 1;
            udp_set = 1;
        } else if (!url) {
            url = argv[i];
            if (strchr(url, '@'))
                fprintf(stderr, "note: URL in argv is visible in ps/history; put it in %s\n", cfg);
        } else {
            fprintf(stderr, "warning: ignoring extra argument '%s'\n", argv[i]);
        }
    }
    if (!url || !*url) url = getenv("RTSP_URL");
    if ((!url || !*url) && have_cfg > 0) {
        url = cfg_url;
        if (!udp_set) udp = cfg_udp;
    }
    if (!url || !*url) {
        fprintf(stderr, "no RTSP URL. Set RTSP_URL, pass one, or create %s:\n"
                        "  rtsp://user:pass@host/path\n"
                        "  # optional: max_channel = 4\n"
                        "  # optional: transport = tcp|udp (default tcp)\n"
                        "usage: %s [--vaapi] [rtsp://host/path] [udp]\n"
                        "       0-9, arrows, mouse wheel switch channel= in the URL\n", cfg, argv[0]);
        return 1;
    }

    char url_buf[4096];
    snprintf(url_buf, sizeof url_buf, "%s", url);
    url = url_buf;

    av_log_set_level(AV_LOG_ERROR);

    struct rtsp_job job = { url, udp, NULL, 0 };
    pthread_t tid;
    int threaded = pthread_create(&tid, NULL, rtsp_open_thread, &job) == 0;
    if (!threaded) rtsp_open_thread(&job);

    App app;
    memset(&app, 0, sizeof app);
    app.w = 1280;
    app.h = 720;
    app.va_fd = -1;
    app.use_vaapi = use_vaapi;
    app.channel = get_channel(url);
    app.channel_pending = -1;
    app.max_channel = max_channel;
    if (wayland_setup(&app) < 0) return 1;

    if (app.use_vaapi) {
        app.va_fd = open_render_node();
        if (app.va_fd < 0) { fprintf(stderr, "no DRM render node\n"); return 1; }
        app.vad = vaGetDisplayDRM(app.va_fd);
        int maj, min;
        if (!app.vad || vaInitialize(app.vad, &maj, &min) != VA_STATUS_SUCCESS) {
            fprintf(stderr, "vaInitialize failed\n");
            return 1;
        }
        app.hwdev = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VAAPI);
        if (!app.hwdev) { fprintf(stderr, "hwdevice alloc failed\n"); return 1; }
        ((AVVAAPIDeviceContext *)((AVHWDeviceContext *)app.hwdev->data)->hwctx)->display = app.vad;
        if (av_hwdevice_ctx_init(app.hwdev) < 0) {
            fprintf(stderr, "hwdevice init failed\n");
            return 1;
        }
    }

    if (threaded) pthread_join(tid, NULL);
    if (job.err < 0 || !job.fc) { fprintf(stderr, "open failed\n"); return 1; }

    Stream stream;
    if (stream_setup(&app, &stream, job.fc, "main") < 0) return 1;

    AVFrame *fr = av_frame_alloc();
    while (!app.quit) {
        pump(&app, 0);
        if (app.quit) break;
        if (app.channel_pending >= 0) {
            int ch = app.channel_pending;
            app.channel_pending = -1;
            if (ch != app.channel && set_channel((char *)url, sizeof url_buf, ch) == 0) {
                fprintf(stderr, "switching to channel %d\n", ch);
                if (app.use_vaapi) {
                    drop_cache(&app);
                    app.vw = app.vh = 0;
                }
                stream_stop(&stream, 1);
                struct rtsp_job nj = { url, udp, NULL, 0 };
                rtsp_open_thread(&nj);
                if (nj.err == 0 && nj.fc &&
                    stream_setup(&app, &stream, nj.fc, "main") == 0) {
                    app.channel = ch;
                } else {
                    fprintf(stderr, "channel %d open failed\n", ch);
                    if (nj.fc) avformat_close_input(&nj.fc);
                    stream.stopped = 1;
                }
                app.scroll_acc = 0;
                app.last_scroll = now_ms();
            }
            continue;
        }
        int did = 0;
        for (int k = 0; k < 2; k++) {
            AVPacket *pkt = queue_pop(&stream.q, 0);
            if (!pkt) break;
            did = 1;
            stream_packet(&app, &stream, pkt, fr);
            av_packet_free(&pkt);
            if (app.quit) break;
        }
        if (app.quit) break;
        if (!did) {
            pump(&app, 2);
            if (!stream.stopped && queue_done(&stream.q)) break;
        }
    }
    stream_stop(&stream, 0);
    // Process exit frees everything; skip teardown for fastest close.
    return 0;
}
