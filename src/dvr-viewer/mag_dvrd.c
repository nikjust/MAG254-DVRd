/*
 * MAG254-DVRd v2.0: Hybrid Dual-HW + Fast-LUT 4-Channel RTSP DVR Viewer for Infomir MAG254
 *
 * Key v2.0 optimizations (benchmarked on real STxH205 650MHz SH4 + XM DVR):
 *  - Hybrid 2x HW (STVID[0] + STVID[1] via native mag-hwplay -> libstbplayer.so)
 *    + 2x SW (FFmpeg low_delay + integer BT.601 LUT YUV420P->ARGB8888 direct to /dev/fb0 mmap).
 *  - Zero sws_scale upscale, zero alpha OR pass, zero full-screen backbuffer memcpy.
 *  - Zero-delay in-process H.264 Annex-B -> MPEG-TS UDP injector (127.0.0.1:15000/15001)
 *    with per-camera SPS/PPS + GOP cache ring buffer:
 *      * Cam 1/2 fullscreen: ~0.3 ms instant STB_SetViewport resize (zero black screen)
 *      * Cam 3/4 fullscreen: ~0.3-0.6 s instant GOP burst into STVID (was ~10 s!)
 *      * Background seamless HD upgrade to main_url via idle STVID decoder + swap on EVT 0x4
 *  - Exact 1:1 CIF 2x2 layout (352x288 x 4 = 704x576 centered in graphicres=720x576)
 *    with alpha=0 transparent cutouts for HW tiles and floating compact OSD badges.
 *  - Clean STB_ReleasePlayer() shutdown so STAPI is never left wedged.
 */

#define _GNU_SOURCE
#include "config.h"
#include "font8x8.h"
#include "ts_mux.h"
#include "dvrip.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/fb.h>
#include <net/if.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/time.h>
#include <libswscale/swscale.h>

#define STATUS_JSON_DEFAULT "/ram/dvr_status.json"
#define CMD_FIFO_DEFAULT    "/var/run/mag-dvrd.cmd"

#define HW_UDP_PORT_BASE    15000
#define GOP_MAX_BYTES       (256 * 1024)
#define GOP_MAX_PKTS        48
#define SPS_MAX_BYTES       1024

/* Colors in ARGB8888 (0xAARRGGBB) */
#define COL_TRANSPARENT 0x00000000u
#define COL_BG_DARK     0xFF0A0E14u
#define COL_TILE_BG     0xFF141B24u
#define COL_BORDER      0xFF2B3646u
#define COL_HUD_BG      0xD00D131Cu
#define COL_TEXT_WHITE  0xFFF2F6FAu
#define COL_TEXT_MUTED  0xFFA8B5C5u
#define COL_STATUS_LIVE 0xFF2ECC71u
#define COL_STATUS_CONN 0xFFF39C12u
#define COL_STATUS_ERR  0xFFE74C3Cu

static const uint32_t CAM_BADGE_COLORS[DVR_MAX_CAMS] = {
    0xFFE53935u, /* RED    - Camera 1 */
    0xFF43A047u, /* GREEN  - Camera 2 */
    0xFFE0B000u, /* YELLOW - Camera 3 */
    0xFF1E88E5u  /* BLUE   - Camera 4 */
};

static const char *CAM_COLOR_TAG[DVR_MAX_CAMS] = {
    "RED", "GRN", "YEL", "BLU"
};

typedef enum {
    CAM_ST_IDLE = 0,
    CAM_ST_CONNECTING,
    CAM_ST_LIVE,
    CAM_ST_ERROR,
    CAM_ST_PAUSED,
    CAM_ST_HW_QUAD,
    CAM_ST_HW_FULLSCREEN
} CamStatusEnum;

static const char *cam_status_str(CamStatusEnum st) {
    switch (st) {
        case CAM_ST_CONNECTING:    return "CONNECTING";
        case CAM_ST_LIVE:          return "LIVE";
        case CAM_ST_ERROR:         return "NO_SIGNAL";
        case CAM_ST_PAUSED:        return "PAUSED";
        case CAM_ST_HW_QUAD:       return "HW_LIVE";
        case CAM_ST_HW_FULLSCREEN: return "HW_FULL";
        default:                   return "IDLE";
    }
}

typedef struct {
    int x, y, w, h;
} Rect;

typedef struct {
    uint8_t *data;
    size_t size;
    size_t cap;
    size_t off[GOP_MAX_PKTS];
    size_t len[GOP_MAX_PKTS];
    int    is_key[GOP_MAX_PKTS];
    int    count;
    uint8_t sps_pps[SPS_MAX_BYTES];
    size_t  sps_pps_len;
} GopCache;

typedef struct {
    int index;
    pthread_mutex_t mtx;
    CamStatusEnum status;
    char err_msg[128];
    char codec_name[32];
    int src_w;
    int src_h;
    double fps;
    uint64_t frames_decoded;
    uint64_t reconnects;
    int64_t last_frame_ms;

    int64_t io_deadline_ms;
    int local_gen;

    GopCache gop;
} CamRuntime;

typedef struct {
    int fd;
    uint8_t *mmap_ptr;
    size_t mmap_len;
    int width;
    int height;
    int bpp;
    int stride_bytes;
    int stride_px;
    int headless;
    uint32_t *headless_buf;
    pthread_mutex_t mtx;
} Framebuffer;

/* Globals */
static volatile sig_atomic_t g_running = 1;
static volatile sig_atomic_t g_reload_req = 0;

static pthread_mutex_t g_state_mtx = PTHREAD_MUTEX_INITIALIZER;
static DvrConfig g_cfg;
static int g_view_mode = -1;       /* -1 = 2x2 quad, 0..3 = fullscreen cam */
static int g_osd_enabled = 1;
static int g_generation = 1;       /* bumps on config reload */
static int g_fs_gen = 1;           /* bumps on every view-mode switch */
static int g_redraw_needed = 1;
static int64_t g_start_ms = 0;

static CamRuntime g_cams[DVR_MAX_CAMS];
static Framebuffer g_fb;
static int g_vid_w = 1920;         /* STVID output plane width (from /ram/stbvmode) */
static int g_vid_h = 1080;         /* STVID output plane height (from /ram/stbvmode) */

static char g_cfg_path[256] = "/etc/dvr.conf";
static char g_status_path[256] = STATUS_JSON_DEFAULT;
static char g_cmd_fifo[256] = CMD_FIFO_DEFAULT;
static char g_headless_ppm[256] = "";
static int  g_no_hw_player = 0;

/* Dual-STVID hardware decoder state (mag-hwplay child process) */
static pthread_mutex_t g_hw_mtx = PTHREAD_MUTEX_INITIALIZER;
static pid_t g_hw_pid = -1;
static int   g_hw_in_fd = -1;
static int   g_hw_out_fd = -1;
static int   g_hw_cnt = 0;               /* 0, 1, or 2 hardware decoders ready */
static pthread_t g_hw_evt_tid;
static int   g_hw_evt_started = 0;

/* Per-STVID MPEG-TS UDP injector channels */
static pthread_mutex_t g_ts_mtx[2] = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER };
static TsMux g_ts[2];
static uint64_t g_ts_pts[2] = { 0, 0 };
static int g_hw_port_cam[2] = { -1, -1 };     /* -1=idle, 0..3=cam sub, 10..13=cam main */
static int g_hw_fs_pid = -1;                  /* active STVID pid in fullscreen */
static volatile int64_t g_hw_evt_ready_ms[2] = { 0, 0 };
static volatile uint32_t g_hw_evt_gen[2] = { 0, 0 };
static volatile uint32_t g_hw_evt_media_gen[2] = { 0, 0 };
static volatile int g_hw_need_idr[2] = { 0, 0 };

/* Background main-stream seamless HD upgrade thread state */
static pthread_mutex_t g_upg_mtx = PTHREAD_MUTEX_INITIALIZER;
static int g_upg_active = 0;
static pthread_t g_upg_tid;

/* Precomputed BT.601 YUV420P -> ARGB8888 integer LUTs */
static int32_t g_lut_y[256];
static int32_t g_lut_cr_r[256];
static int32_t g_lut_cr_g[256];
static int32_t g_lut_cb_g[256];
static int32_t g_lut_cb_b[256];
static uint8_t g_lut_clip[1024];

static void yuv_init_lut(void) {
    for (int i = 0; i < 256; i++) {
        g_lut_y[i]    = 298 * (i - 16) + 128;
        g_lut_cr_r[i] = 409 * (i - 128);
        g_lut_cr_g[i] = -208 * (i - 128);
        g_lut_cb_g[i] = -100 * (i - 128);
        g_lut_cb_b[i] = 516 * (i - 128);
    }
    for (int i = 0; i < 1024; i++) {
        int v = i - 256;
        if (v < 0) v = 0;
        else if (v > 255) v = 255;
        g_lut_clip[i] = (uint8_t)v;
    }
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static uint64_t now_90k(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 90000ULL + (uint64_t)ts.tv_nsec * 90ULL / 1000000ULL;
}

static void log_msg(const char *fmt, ...) {
    char ts[32];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm);

    va_list ap;
    fprintf(stderr, "[%s] ", ts);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n");
    fflush(stderr);
}

static void on_signal(int sig) {
    if (sig == SIGHUP) g_reload_req = 1;
    else g_running = 0;
}

/* ==================== Geometry & Direct Framebuffer Drawing ==================== */

static int get_bar_h(void) {
    return (g_fb.height >= 720) ? 22 : 16;
}

static int get_scale(void) {
    return (g_fb.height >= 720) ? 2 : 1;
}

/* Edge-to-edge 2x2 tiles with zero margins and zero borders */
static Rect compute_tile_rect(int cam_idx) {
    Rect r;
    int hw = g_fb.width / 2;
    int hh = g_fb.height / 2;
    r.x = (cam_idx % 2) * hw;
    r.y = (cam_idx / 2) * hh;
    r.w = (cam_idx % 2 == 0) ? hw : (g_fb.width - hw);
    r.h = (cam_idx / 2 == 0) ? hh : (g_fb.height - hh);
    return r;
}

static void detect_video_plane_size(void) {
    g_vid_w = g_fb.width;
    g_vid_h = g_fb.height;
    FILE *f = fopen("/ram/stbvmode", "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        char val[64] = "";
        if (sscanf(line, "mode = %63s", val) == 1 || sscanf(line, "mode=%63s", val) == 1) {
            if (strncasecmp(val, "1080", 4) == 0) { g_vid_w = 1920; g_vid_h = 1080; }
            else if (strncasecmp(val, "720", 3) == 0) { g_vid_w = 1280; g_vid_h = 720; }
            else if (strncasecmp(val, "576", 3) == 0 || strcasecmp(val, "PAL") == 0) { g_vid_w = 720; g_vid_h = 576; }
            else if (strncasecmp(val, "480", 3) == 0 || strcasecmp(val, "NTSC") == 0) { g_vid_w = 720; g_vid_h = 480; }
            break;
        }
    }
    fclose(f);
    log_msg("STVID video output plane: %dx%d (OSD fb: %dx%d)", g_vid_w, g_vid_h, g_fb.width, g_fb.height);
}

/* Convert OSD framebuffer rect to STVID hardware video plane coordinates */
static Rect fb_to_vid_rect(int x, int y, int w, int h) {
    Rect v;
    if (g_fb.width <= 0 || g_fb.height <= 0) {
        v.x = x; v.y = y; v.w = w; v.h = h;
        return v;
    }
    v.x = (x * g_vid_w) / g_fb.width;
    v.y = (y * g_vid_h) / g_fb.height;
    v.w = (w * g_vid_w) / g_fb.width;
    v.h = (h * g_vid_h) / g_fb.height;
    return v;
}

static inline uint32_t *fb_row_ptr(Framebuffer *fb, int y) {
    if (fb->headless) return fb->headless_buf + (size_t)y * (size_t)fb->stride_px;
    return (uint32_t *)(fb->mmap_ptr + (size_t)y * (size_t)fb->stride_bytes);
}

static int fb_init(Framebuffer *fb, const char *dev, int headless) {
    memset(fb, 0, sizeof(*fb));
    fb->fd = -1;
    fb->headless = headless;
    pthread_mutex_init(&fb->mtx, NULL);

    if (headless) {
        fb->width = 720;
        fb->height = 576;
        fb->bpp = 32;
        fb->stride_bytes = fb->width * 4;
        fb->stride_px = fb->width;
        fb->headless_buf = calloc((size_t)fb->width * (size_t)fb->height, sizeof(uint32_t));
        if (!fb->headless_buf) return -1;
        log_msg("Framebuffer initialized in HEADLESS mode (%dx%d)", fb->width, fb->height);
        return 0;
    }

    fb->fd = open(dev, O_RDWR);
    if (fb->fd < 0) {
        log_msg("ERROR: cannot open %s: %s", dev, strerror(errno));
        return -1;
    }

    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
    memset(&vinfo, 0, sizeof(vinfo));
    memset(&finfo, 0, sizeof(finfo));

    if (ioctl(fb->fd, FBIOGET_FSCREENINFO, &finfo) != 0 ||
        ioctl(fb->fd, FBIOGET_VSCREENINFO, &vinfo) != 0) {
        log_msg("ERROR: fb ioctl failed on %s: %s", dev, strerror(errno));
        close(fb->fd);
        fb->fd = -1;
        return -1;
    }

    fb->width = (int)vinfo.xres;
    fb->height = (int)vinfo.yres;
    fb->bpp = (int)vinfo.bits_per_pixel;
    fb->stride_bytes = (int)(finfo.line_length ? finfo.line_length : (uint32_t)(fb->width * 4));
    fb->stride_px = fb->stride_bytes / 4;
    fb->mmap_len = finfo.smem_len ? finfo.smem_len : (size_t)fb->stride_bytes * (size_t)fb->height;

    fb->mmap_ptr = mmap(NULL, fb->mmap_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb->fd, 0);
    if (fb->mmap_ptr == MAP_FAILED) {
        log_msg("ERROR: mmap %s failed: %s", dev, strerror(errno));
        fb->mmap_ptr = NULL;
        close(fb->fd);
        fb->fd = -1;
        return -1;
    }

    log_msg("Framebuffer %s ready: %dx%d %dbpp stride=%d smem=%zu",
            dev, fb->width, fb->height, fb->bpp, fb->stride_bytes, fb->mmap_len);
    return 0;
}

static void fb_close(Framebuffer *fb) {
    if (fb->mmap_ptr && fb->mmap_ptr != MAP_FAILED) {
        munmap(fb->mmap_ptr, fb->mmap_len);
        fb->mmap_ptr = NULL;
    }
    if (fb->fd >= 0) {
        close(fb->fd);
        fb->fd = -1;
    }
    free(fb->headless_buf);
    fb->headless_buf = NULL;
    pthread_mutex_destroy(&fb->mtx);
}

static void fb_flush_headless(void) {
    if (!g_fb.headless || !g_headless_ppm[0] || !g_fb.headless_buf) return;
    char tmp[300];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_headless_ppm);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", g_fb.width, g_fb.height);
    uint8_t *row = malloc((size_t)g_fb.width * 3);
    if (row) {
        for (int y = 0; y < g_fb.height; y++) {
            const uint32_t *src = fb_row_ptr(&g_fb, y);
            for (int x = 0; x < g_fb.width; x++) {
                uint32_t p = src[x];
                row[x * 3 + 0] = (uint8_t)((p >> 16) & 0xFF);
                row[x * 3 + 1] = (uint8_t)((p >> 8) & 0xFF);
                row[x * 3 + 2] = (uint8_t)(p & 0xFF);
            }
            fwrite(row, 1, (size_t)g_fb.width * 3, f);
        }
        free(row);
    }
    fclose(f);
    rename(tmp, g_headless_ppm);
}

static inline void fill_rect_locked(int x, int y, int w, int h, uint32_t color) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > g_fb.width) w = g_fb.width - x;
    if (y + h > g_fb.height) h = g_fb.height - y;
    if (w <= 0 || h <= 0) return;

    if (color == 0 && x == 0 && w == g_fb.width) {
        for (int row = y; row < y + h; row++) {
            memset(fb_row_ptr(&g_fb, row), 0, (size_t)w * 4);
        }
        return;
    }
    for (int row = y; row < y + h; row++) {
        uint32_t *dst = fb_row_ptr(&g_fb, row) + x;
        for (int col = 0; col < w; col++) dst[col] = color;
    }
}

static void draw_char_locked(int x, int y, char c, int scale, uint32_t color) {
    if (c < 32 || c > 126) c = '?';
    const uint8_t *glyph = FONT8X8[(int)c - 32];
    for (int gy = 0; gy < 8; gy++) {
        uint8_t bits = glyph[gy];
        if (!bits) continue;
        for (int gx = 0; gx < 8; gx++) {
            if (bits & (1u << gx)) {
                fill_rect_locked(x + gx * scale, y + gy * scale, scale, scale, color);
            }
        }
    }
}

static void draw_text_locked(int x, int y, const char *s, int scale, uint32_t color) {
    int cx = x;
    while (*s) {
        if (cx + 8 * scale > g_fb.width) break;
        draw_char_locked(cx, y, *s++, scale, color);
        cx += 8 * scale;
    }
}

static void draw_bottom_bar_locked(const char *ip_str, int web_port, int is_full) {
    int bar_h = get_bar_h();
    int y = g_fb.height - bar_h;
    fill_rect_locked(0, y, g_fb.width, bar_h, COL_HUD_BG);
    char hint[160];
    if (is_full) {
        snprintf(hint, sizeof(hint),
                 "[R/G/Y/B] Cam 1-4 | [BACK/OK] 2x2 | [INFO] OSD | http://%s:%d",
                 ip_str, web_port);
    } else {
        snprintf(hint, sizeof(hint),
                 "MAG254-DVR | %s:%d | [R/G/Y/B] Cam 1-4 | [INFO] OSD",
                 ip_str, web_port);
    }
    draw_text_locked(8, y + (bar_h - 8) / 2, hint, 1, COL_TEXT_WHITE);
}

static void draw_tile_osd_locked(int cam_idx, const Rect *tr, const DvrConfig *cfg,
                                 CamStatusEnum st, int sw, int sh, double fps) {
    int scale = get_scale();
    int pill_h = (scale >= 2) ? 22 : 14;
    fill_rect_locked(tr->x + 2, tr->y + 2, tr->w - 4, pill_h, COL_HUD_BG);

    int badge_w = (scale >= 2) ? 84 : 44;
    fill_rect_locked(tr->x + 3, tr->y + 3, badge_w, pill_h - 2, CAM_BADGE_COLORS[cam_idx]);
    char btxt[16];
    snprintf(btxt, sizeof(btxt), "[%s]", CAM_COLOR_TAG[cam_idx]);
    draw_text_locked(tr->x + 5, tr->y + 3 + (pill_h - 2 - 8 * scale) / 2,
                     btxt, scale, (cam_idx == 2) ? 0xFF101010u : COL_TEXT_WHITE);

    char info[96];
    if (st == CAM_ST_LIVE || st == CAM_ST_HW_QUAD) {
        snprintf(info, sizeof(info), "%.12s %dx%d %.1ffps%s",
                 cfg->cams[cam_idx].name, sw, sh, fps,
                 (st == CAM_ST_HW_QUAD) ? " HW" : "");
    } else {
        snprintf(info, sizeof(info), "%.12s [%s]",
                 cfg->cams[cam_idx].name, cam_status_str(st));
    }
    uint32_t dot_col = (st == CAM_ST_LIVE || st == CAM_ST_HW_QUAD) ? COL_STATUS_LIVE
                     : (st == CAM_ST_CONNECTING ? COL_STATUS_CONN : COL_STATUS_ERR);
    fill_rect_locked(tr->x + tr->w - 12, tr->y + (pill_h - 4) / 2 + 1, 6, 6, dot_col);
    draw_text_locked(tr->x + badge_w + 8, tr->y + 3 + (pill_h - 2 - 8 * scale) / 2,
                     info, scale, COL_TEXT_WHITE);
}

/* RAM-surface drawing helpers so SW tiles composite video + OSD off-screen with ZERO blinking */
static inline void buf_fill_rect(uint32_t *buf, int bw, int bh, int x, int y, int w, int h, uint32_t color) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > bw) w = bw - x;
    if (y + h > bh) h = bh - y;
    if (w <= 0 || h <= 0) return;
    for (int row = y; row < y + h; row++) {
        uint32_t *d = buf + (size_t)row * (size_t)bw + x;
        for (int col = 0; col < w; col++) d[col] = color;
    }
}

static void buf_draw_char(uint32_t *buf, int bw, int bh, int x, int y, char c, int scale, uint32_t color) {
    if (c < 32 || c > 126) c = '?';
    const uint8_t *glyph = FONT8X8[(int)c - 32];
    for (int gy = 0; gy < 8; gy++) {
        uint8_t bits = glyph[gy];
        if (!bits) continue;
        for (int gx = 0; gx < 8; gx++) {
            if (bits & (1u << gx)) {
                buf_fill_rect(buf, bw, bh, x + gx * scale, y + gy * scale, scale, scale, color);
            }
        }
    }
}

static void buf_draw_text(uint32_t *buf, int bw, int bh, int x, int y, const char *s, int scale, uint32_t color) {
    int cx = x;
    while (*s) {
        if (cx + 8 * scale > bw) break;
        buf_draw_char(buf, bw, bh, cx, y, *s++, scale, color);
        cx += 8 * scale;
    }
}

static void buf_draw_tile_osd(uint32_t *buf, int bw, int bh, int cam_idx,
                              const DvrConfig *cfg, CamStatusEnum st,
                              int sw, int sh, double fps) {
    int scale = get_scale();
    int pill_h = (scale >= 2) ? 22 : 14;
    buf_fill_rect(buf, bw, bh, 2, 2, bw - 4, pill_h, COL_HUD_BG);

    int badge_w = (scale >= 2) ? 84 : 44;
    buf_fill_rect(buf, bw, bh, 3, 3, badge_w, pill_h - 2, CAM_BADGE_COLORS[cam_idx]);
    char btxt[16];
    snprintf(btxt, sizeof(btxt), "[%s]", CAM_COLOR_TAG[cam_idx]);
    buf_draw_text(buf, bw, bh, 5, 3 + (pill_h - 2 - 8 * scale) / 2,
                  btxt, scale, (cam_idx == 2) ? 0xFF101010u : COL_TEXT_WHITE);

    char info[96];
    if (st == CAM_ST_LIVE || st == CAM_ST_HW_QUAD) {
        snprintf(info, sizeof(info), "%.12s %dx%d %.1ffps%s",
                 cfg->cams[cam_idx].name, sw, sh, fps,
                 (st == CAM_ST_HW_QUAD) ? " HW" : "");
    } else {
        snprintf(info, sizeof(info), "%.12s [%s]",
                 cfg->cams[cam_idx].name, cam_status_str(st));
    }
    uint32_t dot_col = (st == CAM_ST_LIVE || st == CAM_ST_HW_QUAD) ? COL_STATUS_LIVE
                     : (st == CAM_ST_CONNECTING ? COL_STATUS_CONN : COL_STATUS_ERR);
    buf_fill_rect(buf, bw, bh, bw - 12, (pill_h - 4) / 2 + 1, 6, 6, dot_col);
    buf_draw_text(buf, bw, bh, badge_w + 8, 3 + (pill_h - 2 - 8 * scale) / 2,
                  info, scale, COL_TEXT_WHITE);
}

/* Flicker-free YUV420P -> ARGB8888 off-screen RAM composite (video + OSD) + single burst memcpy to /dev/fb0 */
static void yuv_blit_tile_to_fb(const AVFrame *f, const Rect *dst,
                                int cam_idx, const DvrConfig *cfg,
                                CamStatusEnum st, double fps,
                                const char *ip_str, int osd) {
    (void)ip_str;
    int sw = f->width, sh = f->height;
    int dw = dst->w, dh = dst->h;
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;

    const uint8_t *yp0 = f->data[0];
    const uint8_t *up0 = f->data[1];
    const uint8_t *vp0 = f->data[2];
    int yls = f->linesize[0];
    int uls = f->linesize[1];
    int vls = f->linesize[2];

    /* Per-camera reusable off-screen RAM buffer (no heap churn, no cross-thread lock during YUV->RGB!) */
    static uint32_t *s_tile_buf[DVR_MAX_CAMS] = { NULL, NULL, NULL, NULL };
    static size_t s_tile_cap[DVR_MAX_CAMS] = { 0, 0, 0, 0 };
    size_t need_px = (size_t)dw * (size_t)dh;
    if (s_tile_cap[cam_idx] < need_px) {
        free(s_tile_buf[cam_idx]);
        s_tile_buf[cam_idx] = malloc(need_px * sizeof(uint32_t));
        s_tile_cap[cam_idx] = s_tile_buf[cam_idx] ? need_px : 0;
    }
    uint32_t *tbuf = s_tile_buf[cam_idx];
    if (!tbuf) return;

    if (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P) {
        if (sh == dh && (dh & 1) == 0 && dw <= 1280) {
            /* Fast vertical 1:1 path (e.g. 352x288 -> 360x288): precompute xmap once */
            int xmap[1280];
            if (sw == dw) {
                for (int x = 0; x < dw; x++) xmap[x] = x;
            } else {
                for (int x = 0; x < dw; x++) xmap[x] = (x * sw) / dw;
            }
            for (int y = 0; y < dh; y += 2) {
                const uint8_t *yr0 = yp0 + y * yls;
                const uint8_t *yr1 = yr0 + yls;
                const uint8_t *ur  = up0 + (y >> 1) * uls;
                const uint8_t *vr  = vp0 + (y >> 1) * vls;
                uint32_t *d0 = tbuf + (size_t)y * (size_t)dw;
                uint32_t *d1 = d0 + dw;
                for (int x = 0; x < dw; x++) {
                    int sx = xmap[x];
                    int cb = ur[sx >> 1];
                    int cr = vr[sx >> 1];
                    int dr = g_lut_cr_r[cr];
                    int dg = g_lut_cr_g[cr] + g_lut_cb_g[cb];
                    int db = g_lut_cb_b[cb];

                    int yy = g_lut_y[yr0[sx]];
                    d0[x] = 0xFF000000u
                          | ((uint32_t)g_lut_clip[((yy + dr) >> 8) + 256] << 16)
                          | ((uint32_t)g_lut_clip[((yy + dg) >> 8) + 256] << 8)
                          |  (uint32_t)g_lut_clip[((yy + db) >> 8) + 256];

                    yy = g_lut_y[yr1[sx]];
                    d1[x] = 0xFF000000u
                          | ((uint32_t)g_lut_clip[((yy + dr) >> 8) + 256] << 16)
                          | ((uint32_t)g_lut_clip[((yy + dg) >> 8) + 256] << 8)
                          |  (uint32_t)g_lut_clip[((yy + db) >> 8) + 256];
                }
            }
        } else {
            int xstep = (sw << 16) / dw;
            int ystep = (sh << 16) / dh;
            for (int y = 0; y < dh; y++) {
                int sy = (y * ystep) >> 16;
                const uint8_t *yr = yp0 + sy * yls;
                const uint8_t *ur = up0 + (sy >> 1) * uls;
                const uint8_t *vr = vp0 + (sy >> 1) * vls;
                uint32_t *drow = tbuf + (size_t)y * (size_t)dw;
                int fx = 0;
                for (int x = 0; x < dw; x++) {
                    int sx = fx >> 16;
                    fx += xstep;
                    int cb = ur[sx >> 1];
                    int cr = vr[sx >> 1];
                    int yy = g_lut_y[yr[sx]];
                    drow[x] = 0xFF000000u
                            | ((uint32_t)g_lut_clip[((yy + g_lut_cr_r[cr]) >> 8) + 256] << 16)
                            | ((uint32_t)g_lut_clip[((yy + g_lut_cr_g[cr] + g_lut_cb_g[cb]) >> 8) + 256] << 8)
                            |  (uint32_t)g_lut_clip[((yy + g_lut_cb_b[cb]) >> 8) + 256];
                }
            }
        }
    }

    /* Composite OSD pill in RAM BEFORE touching /dev/fb0 -> ZERO blinking, ZERO borders! */
    if (osd) {
        buf_draw_tile_osd(tbuf, dw, dh, cam_idx, cfg, st, sw, sh, fps);
    }

    /* Single atomic burst copy of finished tile into /dev/fb0 mmap */
    pthread_mutex_lock(&g_fb.mtx);
    for (int y = 0; y < dh; y++) {
        memcpy(fb_row_ptr(&g_fb, dst->y + y) + dst->x,
               tbuf + (size_t)y * (size_t)dw,
               (size_t)dw * 4);
    }
    pthread_mutex_unlock(&g_fb.mtx);
}

/* ==================== H.264 Annex-B GOP Cache + MPEG-TS Injection ==================== */

static int has_start_code_nal(const uint8_t *p, size_t len, int nal_type) {
    if (len < 5) return 0;
    for (size_t i = 0; i + 4 < len && i < 64; i++) {
        if (p[i] == 0 && p[i + 1] == 0) {
            if (p[i + 2] == 1 && (p[i + 3] & 0x1F) == nal_type) return 1;
            if (p[i + 2] == 0 && p[i + 3] == 1 && (p[i + 4] & 0x1F) == nal_type) return 1;
        }
    }
    return 0;
}

static void gop_free(GopCache *g) {
    free(g->data);
    memset(g, 0, sizeof(*g));
}

static void gop_set_extradata(GopCache *g, const uint8_t *ext, int ext_sz) {
    if (!ext || ext_sz <= 0 || ext_sz > (int)sizeof(g->sps_pps)) return;
    if (ext[0] == 0 && ext[1] == 0) {
        memcpy(g->sps_pps, ext, (size_t)ext_sz);
        g->sps_pps_len = (size_t)ext_sz;
    }
}

static void gop_push_pkt(GopCache *g, const uint8_t *pkt_data, size_t pkt_size, int is_key) {
    if (!pkt_data || pkt_size == 0 || pkt_size > GOP_MAX_BYTES) return;
    if (!g->data) {
        g->data = malloc(GOP_MAX_BYTES);
        if (!g->data) return;
        g->cap = GOP_MAX_BYTES;
    }

    int need_sps = is_key && g->sps_pps_len > 0 && !has_start_code_nal(pkt_data, pkt_size, 7);
    size_t add_len = pkt_size + (need_sps ? g->sps_pps_len : 0);
    if (add_len > g->cap) return;

    if (is_key) {
        g->size = 0;
        g->count = 0;
    } else if (g->count == 0 || g->count >= GOP_MAX_PKTS || g->size + add_len > g->cap) {
        return; /* wait for next IDR to reset cleanly */
    }

    size_t pos = g->size;
    if (need_sps) {
        memcpy(g->data + pos, g->sps_pps, g->sps_pps_len);
        pos += g->sps_pps_len;
    }
    memcpy(g->data + pos, pkt_data, pkt_size);
    g->off[g->count] = g->size;
    g->len[g->count] = add_len;
    g->is_key[g->count] = is_key;
    g->count++;
    g->size += add_len;
}

/* Push a single frame (with SPS/PPS prepended on keyframes) to STVID pid 0 or 1 */
static void ts_send_frame(int pid, const uint8_t *es, size_t es_len,
                          const uint8_t *sps, size_t sps_len, int is_key) {
    if (pid < 0 || pid > 1 || !es || es_len == 0) return;

    static uint8_t tmp_buf[2][GOP_MAX_BYTES];
    pthread_mutex_lock(&g_ts_mtx[pid]);
    if (g_ts[pid].sock < 0) tsmux_init(&g_ts[pid], "127.0.0.1", HW_UDP_PORT_BASE + pid);

    const uint8_t *send_ptr = es;
    size_t send_len = es_len;
    if (is_key && sps && sps_len > 0 && !has_start_code_nal(es, es_len, 7) &&
        sps_len + es_len <= sizeof(tmp_buf[pid])) {
        memcpy(tmp_buf[pid], sps, sps_len);
        memcpy(tmp_buf[pid] + sps_len, es, es_len);
        send_ptr = tmp_buf[pid];
        send_len = sps_len + es_len;
    }

    uint64_t pts = now_90k();
    if (pts <= g_ts_pts[pid]) pts = g_ts_pts[pid] + 3600;
    g_ts_pts[pid] = pts;

    if (is_key) tsmux_send_pat_pmt(&g_ts[pid]);
    tsmux_send_h264(&g_ts[pid], send_ptr, send_len, pts, is_key);
    tsmux_flush(&g_ts[pid]);
    pthread_mutex_unlock(&g_ts_mtx[pid]);
}

/* Immediately blast a camera's cached GOP into STVID pid for sub-second startup */
static void ts_burst_cached_gop(int pid, int cam_idx) {
    if (pid < 0 || pid > 1 || cam_idx < 0 || cam_idx >= DVR_MAX_CAMS) return;

    uint8_t *copy = NULL;
    size_t copy_sz = 0;
    size_t off[GOP_MAX_PKTS], len[GOP_MAX_PKTS];
    int is_key[GOP_MAX_PKTS], count = 0;

    pthread_mutex_lock(&g_cams[cam_idx].mtx);
    GopCache *g = &g_cams[cam_idx].gop;
    if (g->data && g->count > 0 && g->size > 0) {
        copy = malloc(g->size);
        if (copy) {
            memcpy(copy, g->data, g->size);
            copy_sz = g->size;
            count = g->count;
            memcpy(off, g->off, (size_t)count * sizeof(size_t));
            memcpy(len, g->len, (size_t)count * sizeof(size_t));
            memcpy(is_key, g->is_key, (size_t)count * sizeof(int));
        }
    }
    pthread_mutex_unlock(&g_cams[cam_idx].mtx);

    if (!copy || count <= 0 || copy_sz == 0) {
        free(copy);
        return;
    }

    pthread_mutex_lock(&g_ts_mtx[pid]);
    if (g_ts[pid].sock < 0) tsmux_init(&g_ts[pid], "127.0.0.1", HW_UDP_PORT_BASE + pid);
    uint64_t now = now_90k();
    uint64_t base = now - (uint64_t)count * 3600ULL;
    /* Send PAT/PMT twice for guaranteed STPTI lock on very first UDP datagram */
    tsmux_send_pat_pmt(&g_ts[pid]);
    for (int i = 0; i < count; i++) {
        uint64_t pts = base + (uint64_t)i * 3600ULL;
        if (i == 0 || is_key[i]) tsmux_send_pat_pmt(&g_ts[pid]);
        tsmux_send_h264(&g_ts[pid], copy + off[i], len[i], pts, is_key[i]);
        tsmux_flush(&g_ts[pid]);
    }
    g_ts_pts[pid] = base + (uint64_t)count * 3600ULL;
    pthread_mutex_unlock(&g_ts_mtx[pid]);
    free(copy);
    log_msg("TS burst pid=%d cam=%d: %d cached frames (%zu bytes)", pid, cam_idx + 1, count, copy_sz);
}

/* ==================== Hardware Player Helper (mag-hwplay) ==================== */

static void hw_send_line_locked(const char *line) {
    if (g_hw_in_fd < 0) return;
    size_t len = strlen(line);
    ssize_t w = write(g_hw_in_fd, line, len);
    (void)w;
}

static void *hw_evt_thread_fn(void *arg) {
    (void)arg;
    char buf[512];
    size_t used = 0;
    while (g_running) {
        int fd;
        pthread_mutex_lock(&g_hw_mtx);
        fd = g_hw_out_fd;
        pthread_mutex_unlock(&g_hw_mtx);
        if (fd < 0) { usleep(100000); continue; }

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        struct timeval tv = { 0, 200000 };
        int r = select(fd + 1, &rfds, NULL, NULL, &tv);
        if (r <= 0 || !FD_ISSET(fd, &rfds)) continue;

        ssize_t n = read(fd, buf + used, sizeof(buf) - 1 - used);
        if (n <= 0) break;
        used += (size_t)n;
        buf[used] = '\0';

        char *nl;
        while ((nl = strchr(buf, '\n')) != NULL) {
            *nl = '\0';
            if (strncmp(buf, "READY ", 6) == 0) {
                int c = atoi(buf + 6);
                pthread_mutex_lock(&g_hw_mtx);
                g_hw_cnt = c;
                pthread_mutex_unlock(&g_hw_mtx);
                log_msg("mag-hwplay READY: %d hardware STVID decoders", c);
            } else if (strncmp(buf, "EVT ", 4) == 0) {
                int pid = 0;
                unsigned int evt = 0;
                unsigned long long dt = 0;
                if (sscanf(buf, "EVT %d 0x%x %llu", &pid, &evt, &dt) == 3 &&
                    pid >= 0 && pid < 2) {
                    if (evt == 0x2) {
                        g_hw_evt_media_gen[pid]++;
                        g_hw_need_idr[pid] = 1;
                    } else if (evt == 0x4 || evt == 0x7) {
                        g_hw_evt_ready_ms[pid] = now_ms();
                        g_hw_evt_gen[pid]++;
                        g_hw_need_idr[pid] = 0;
                        log_msg("HW pid=%d video ready (EVT=0x%x, +%llums)", pid, evt, dt);
                    } else if (evt == 0x5) {
                        log_msg("HW pid=%d open error (EVT=0x5, +%llums)", pid, dt);
                    }
                }
            }
            size_t rem = used - (size_t)(nl - buf + 1);
            memmove(buf, nl + 1, rem);
            used = rem;
            buf[used] = '\0';
        }
        if (used >= sizeof(buf) - 2) used = 0;
    }
    return NULL;
}

static int hw_player_start(const char *player_bin) {
    if (g_no_hw_player || g_fb.headless) return -1;
    if (access(player_bin, X_OK) != 0) {
        log_msg("WARN: HW helper not executable: %s", player_bin);
        return -1;
    }

    int pin[2], pout[2];
    if (pipe(pin) != 0) return -1;
    if (pipe(pout) != 0) { close(pin[0]); close(pin[1]); return -1; }

    pid_t pid = fork();
    if (pid < 0) {
        close(pin[0]); close(pin[1]);
        close(pout[0]); close(pout[1]);
        return -1;
    }

    if (pid == 0) {
        dup2(pin[0], STDIN_FILENO);
        dup2(pout[1], STDOUT_FILENO);
        close(pin[0]); close(pin[1]);
        close(pout[0]); close(pout[1]);

        int logfd = open("/ram/mag-player.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (logfd >= 0) {
            dup2(logfd, STDERR_FILENO);
            close(logfd);
        }
        setenv("LD_LIBRARY_PATH", "/home/default:/usr/lib:/lib", 1);
        if (chdir("/home/default") != 0) { }
        execl(player_bin, player_bin, "--quiet", (char *)NULL);
        _exit(127);
    }

    close(pin[0]);
    close(pout[1]);

    pthread_mutex_lock(&g_hw_mtx);
    g_hw_pid = pid;
    g_hw_in_fd = pin[1];
    g_hw_out_fd = pout[0];
    g_hw_cnt = 0;
    pthread_mutex_unlock(&g_hw_mtx);

    pthread_create(&g_hw_evt_tid, NULL, hw_evt_thread_fn, NULL);
    g_hw_evt_started = 1;

    /* Wait up to 5s for READY <cnt> */
    int64_t deadline = now_ms() + 5000;
    while (now_ms() < deadline) {
        pthread_mutex_lock(&g_hw_mtx);
        int c = g_hw_cnt;
        pthread_mutex_unlock(&g_hw_mtx);
        if (c > 0) return c;
        usleep(50000);
    }
    log_msg("WARN: timed out waiting for mag-hwplay READY");
    return 0;
}

static void hw_player_shutdown(void) {
    pthread_mutex_lock(&g_hw_mtx);
    pid_t pid = g_hw_pid;
    if (g_hw_in_fd >= 0) {
        hw_send_line_locked("quit\n");
        close(g_hw_in_fd);
        g_hw_in_fd = -1;
    }
    g_hw_port_cam[0] = -1;
    g_hw_port_cam[1] = -1;
    g_hw_cnt = 0;
    pthread_mutex_unlock(&g_hw_mtx);

    if (pid > 0) {
        /* Give mag-hwplay up to 4s to execute STB_ReleasePlayer cleanly */
        int reaped = 0;
        for (int i = 0; i < 80; i++) {
            int st = 0;
            if (waitpid(pid, &st, WNOHANG) > 0) { reaped = 1; break; }
            usleep(50000);
        }
        if (!reaped) {
            kill(pid, SIGTERM);
            for (int i = 0; i < 20; i++) {
                int st = 0;
                if (waitpid(pid, &st, WNOHANG) > 0) { reaped = 1; break; }
                usleep(50000);
            }
        }
        if (!reaped) {
            kill(pid, SIGKILL);
            waitpid(pid, NULL, 0);
        }
    }

    pthread_mutex_lock(&g_hw_mtx);
    if (g_hw_out_fd >= 0) { close(g_hw_out_fd); g_hw_out_fd = -1; }
    g_hw_pid = -1;
    pthread_mutex_unlock(&g_hw_mtx);

    if (g_hw_evt_started) {
        pthread_join(g_hw_evt_tid, NULL);
        g_hw_evt_started = 0;
    }
}

static void hw_set_vp_fb(int pid, int x, int y, int w, int h) {
    Rect vr = fb_to_vid_rect(x, y, w, h);
    char cmd[96];
    snprintf(cmd, sizeof(cmd), "vp %d %d %d %d %d\n", pid, vr.x, vr.y, vr.w, vr.h);
    pthread_mutex_lock(&g_hw_mtx);
    hw_send_line_locked(cmd);
    pthread_mutex_unlock(&g_hw_mtx);
}

static void hw_set_fullscreen(int pid) {
    char cmd[96];
    snprintf(cmd, sizeof(cmd), "fs %d\nvp %d 0 0 %d %d\n", pid, pid, g_vid_w, g_vid_h);
    pthread_mutex_lock(&g_hw_mtx);
    hw_send_line_locked(cmd);
    pthread_mutex_unlock(&g_hw_mtx);
}

static void hw_stop(int pid) {
    char cmd[32];
    snprintf(cmd, sizeof(cmd), "stop %d\n", pid);
    pthread_mutex_lock(&g_hw_mtx);
    g_hw_port_cam[pid] = -1;
    hw_send_line_locked(cmd);
    pthread_mutex_unlock(&g_hw_mtx);
}

static void hw_play_cam_sub(int pid, int cam_idx, int x, int y, int w, int h,
                            const char *sol, int bsize_ms) {
    if (pid < 0 || pid > 1) return;
    const char *use_sol = (sol && sol[0] && strcasecmp(sol, "ffmpeg") != 0) ? sol : "ffrt";
    if (bsize_ms < 20) bsize_ms = 50;

    Rect vr = fb_to_vid_rect(x, y, w, h);
    char cmd[256];
    pthread_mutex_lock(&g_hw_mtx);
    g_hw_port_cam[pid] = cam_idx;
    g_hw_need_idr[pid] = 1;
    uint32_t start_media_gen = g_hw_evt_media_gen[pid];
    uint32_t start_ready_gen = g_hw_evt_gen[pid];
    snprintf(cmd, sizeof(cmd), "vp %d %d %d %d %d\n", pid, vr.x, vr.y, vr.w, vr.h);
    hw_send_line_locked(cmd);
    /* Use PCR=0 (free-running STC, prevents STCLKRV/ffrt ES-buffer deadlock after 2+ min)
     * with >=250ms buffer + +200ms PTS lead in ts_mux.h for smooth jitter-free playback */
    int use_bsize = (bsize_ms < 250) ? 250 : bsize_ms;
    snprintf(cmd, sizeof(cmd), "play %d %s udp://127.0.0.1:%d %d 0 1\n",
             pid, use_sol, HW_UDP_PORT_BASE + pid, use_bsize);
    hw_send_line_locked(cmd);
    pthread_mutex_unlock(&g_hw_mtx);

    /* Keep re-sending cached PAT/PMT+SPS/PPS+IDR until ffrt binds the UDP socket (EVT=0x2)
     * AND once more right after EVT=0x2 so STVID locks without waiting for the next 2s DVR IDR! */
    int64_t t_end = now_ms() + 1200;
    int sent_after_media = 0;
    while (now_ms() < t_end && g_running) {
        if (g_hw_evt_gen[pid] != start_ready_gen) break;
        int got_media = (g_hw_evt_media_gen[pid] != start_media_gen);
        ts_burst_cached_gop(pid, cam_idx);
        if (got_media) {
            sent_after_media++;
            if (sent_after_media >= 1) break;
        }
        usleep(120000);
    }
}

/* ==================== Background Seamless HD Upgrade (main_url) ==================== */

typedef struct {
    int cam_idx;
    int target_pid;
    int sub_pid;
    int fs_gen;
    char url[DVR_STR_MAX];
    char transport[16];
    char sol[32];
    int bsize_ms;
} UpgradeJob;

static int upg_interrupt_cb(void *opaque) {
    int my_gen = *(int *)opaque;
    if (!g_running) return 1;
    pthread_mutex_lock(&g_state_mtx);
    int cur = g_fs_gen;
    pthread_mutex_unlock(&g_state_mtx);
    return (cur != my_gen);
}

static void *main_upgrade_thread_fn(void *arg) {
    UpgradeJob job = *(UpgradeJob *)arg;
    free(arg);

    /* Wait slightly so sub-stream burst gets full CPU & STVID lock first */
    usleep(250000);
    if (upg_interrupt_cb(&job.fs_gen)) return NULL;

    int is_dvrip = (strncmp(job.url, "dvrip://", 8) == 0);
    int64_t t0 = now_ms();

    DvripClient dvc;
    uint8_t *dv_buf = NULL;
    AVFormatContext *fmt = NULL;
    AVPacket *pkt = NULL;
    int vs = -1;
    uint8_t sps[SPS_MAX_BYTES];
    size_t sps_len = 0;

    if (is_dvrip) {
        if (dvrip_open(&dvc, job.url, upg_interrupt_cb, &job.fs_gen) != 0) {
            log_msg("HD upgrade cam %d DVRIP open failed", job.cam_idx + 1);
            return NULL;
        }
        dv_buf = malloc(384 * 1024);
        if (!dv_buf) { dvrip_close(&dvc); return NULL; }
        log_msg("HD upgrade cam %d DVRIP connected in %lldms",
                job.cam_idx + 1, (long long)(now_ms() - t0));
    } else {
        fmt = avformat_alloc_context();
        if (!fmt) return NULL;
        fmt->interrupt_callback.callback = upg_interrupt_cb;
        fmt->interrupt_callback.opaque = &job.fs_gen;

        AVDictionary *opts = NULL;
        av_dict_set(&opts, "rtsp_transport",
                    (strcasecmp(job.transport, "udp") == 0) ? "udp" : "tcp", 0);
        av_dict_set(&opts, "stimeout", "4000000", 0);
        av_dict_set(&opts, "rw_timeout", "4000000", 0);
        av_dict_set(&opts, "fflags", "nobuffer", 0);
        av_dict_set(&opts, "flags", "low_delay", 0);
        av_dict_set(&opts, "analyzeduration", "500000", 0);
        av_dict_set(&opts, "probesize", "65536", 0);

        int r = avformat_open_input(&fmt, job.url, NULL, &opts);
        av_dict_free(&opts);
        if (r < 0 || upg_interrupt_cb(&job.fs_gen)) {
            avformat_free_context(fmt);
            return NULL;
        }

        if (avformat_find_stream_info(fmt, NULL) < 0 || upg_interrupt_cb(&job.fs_gen)) {
            avformat_close_input(&fmt);
            return NULL;
        }

        vs = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
        if (vs < 0) { avformat_close_input(&fmt); return NULL; }
        AVCodecParameters *cp = fmt->streams[vs]->codecpar;
        if (cp->codec_id != AV_CODEC_ID_H264) {
            avformat_close_input(&fmt);
            return NULL;
        }
        if (cp->extradata && cp->extradata_size > 0 && cp->extradata_size <= (int)sizeof(sps) &&
            cp->extradata[0] == 0 && cp->extradata[1] == 0) {
            memcpy(sps, cp->extradata, (size_t)cp->extradata_size);
            sps_len = (size_t)cp->extradata_size;
        }
        pkt = av_packet_alloc();
        log_msg("HD upgrade cam %d RTSP connected (%dx%d in %lldms), waiting for IDR...",
                job.cam_idx + 1, cp->width, cp->height, (long long)(now_ms() - t0));
    }

    /*
     * Clean zero-artifact 3-stage dual-HW HD upgrade:
     *   stage 0: Start 2nd HW decoder (target_pid) silently while 1st HW decoder (sub_pid) shows
     *            low-res fullscreen; send ONLY PAT/PMT+IDR (never P-frames) until EVT=0x2.
     *   stage 1: Wait for the NEXT fresh unbroken live IDR from DVR (discarding stale P-frames).
     *   stage 2: Stream unbroken live IDR -> P1 -> P2 -> P3...; once EVT=0x4 + 4 clean frames
     *            are decoded, switch 2nd HW decoder fullscreen and free 1st HW decoder!
     */
    int stage = 0;
    int stage2_frames = 0;
    int flipped = 0;
    uint32_t initial_evt_gen = 0;
    uint32_t start_media_gen = 0;
    uint8_t *probe_idr = NULL;
    size_t probe_idr_len = 0;
    int64_t last_probe_ms = 0;

    while (g_running && !upg_interrupt_cb(&job.fs_gen)) {
        const uint8_t *fdata = NULL;
        size_t flen = 0;
        int is_key = 0;

        if (is_dvrip) {
            int n = dvrip_read_frame(&dvc, dv_buf, 384 * 1024, &is_key, upg_interrupt_cb, &job.fs_gen);
            if (n <= 0) break;
            fdata = dv_buf;
            flen = (size_t)n;
        } else {
            if (av_read_frame(fmt, pkt) < 0) break;
            if (pkt->stream_index != vs) { av_packet_unref(pkt); continue; }
            is_key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
            fdata = pkt->data;
            flen = (size_t)pkt->size;
        }

        if (stage == 0) {
            if (!is_key) { if (!is_dvrip) av_packet_unref(pkt); continue; }
            if (flen > 0 && flen <= GOP_MAX_BYTES) {
                probe_idr = malloc(flen);
                if (probe_idr) {
                    memcpy(probe_idr, fdata, flen);
                    probe_idr_len = flen;
                }
            }
            const char *use_sol = (job.sol[0] && strcasecmp(job.sol, "ffmpeg") != 0) ? job.sol : "ffrt";
            char cmd[256];
            pthread_mutex_lock(&g_hw_mtx);
            g_hw_port_cam[job.target_pid] = 10 + job.cam_idx;
            initial_evt_gen = g_hw_evt_gen[job.target_pid];
            start_media_gen = g_hw_evt_media_gen[job.target_pid];
            /* CRITICAL: Set FULL output viewport (1920x1080) BEFORE play so STVID never enables
             * H/V hardware decimation (which caused blurry 320x180 output when pre-warmed at 16x16)! */
            snprintf(cmd, sizeof(cmd), "fs %d\nvp %d 0 0 %d %d\n",
                     job.target_pid, job.target_pid, g_vid_w, g_vid_h);
            hw_send_line_locked(cmd);
            /* Use PCR=0 (free-running STC, no STCLKRV deadlock) + 250ms buffer + +200ms PTS lead for smooth HD */
            int hd_bsize = (job.bsize_ms < 250) ? 250 : job.bsize_ms;
            snprintf(cmd, sizeof(cmd), "play %d %s udp://127.0.0.1:%d %d 0 1\n",
                     job.target_pid, use_sol, HW_UDP_PORT_BASE + job.target_pid, hd_bsize);
            hw_send_line_locked(cmd);
            pthread_mutex_unlock(&g_hw_mtx);
            ts_send_frame(job.target_pid, fdata, flen, sps, sps_len, 1);
            last_probe_ms = now_ms();
            stage = 1;
        } else if (stage == 1) {
            if (g_hw_evt_media_gen[job.target_pid] == start_media_gen) {
                if (probe_idr && now_ms() - last_probe_ms >= 150) {
                    ts_send_frame(job.target_pid, probe_idr, probe_idr_len, sps, sps_len, 1);
                    last_probe_ms = now_ms();
                }
                if (!is_dvrip) av_packet_unref(pkt);
                continue;
            }
            if (!is_key) {
                if (!is_dvrip) av_packet_unref(pkt);
                continue;
            }
            free(probe_idr); probe_idr = NULL;
            ts_send_frame(job.target_pid, fdata, flen, sps, sps_len, 1);
            stage = 2;
            stage2_frames = 1;
        } else {
            ts_send_frame(job.target_pid, fdata, flen, sps, sps_len, is_key);
            stage2_frames++;
            if (!flipped && stage2_frames >= 4 && g_hw_evt_gen[job.target_pid] != initial_evt_gen) {
                if (!upg_interrupt_cb(&job.fs_gen)) {
                    pthread_mutex_lock(&g_hw_mtx);
                    char cmd[128];
                    snprintf(cmd, sizeof(cmd), "fs %d\nvp %d 0 0 %d %d\n",
                             job.target_pid, job.target_pid, g_vid_w, g_vid_h);
                    hw_send_line_locked(cmd);
                    snprintf(cmd, sizeof(cmd), "stop %d\n", job.sub_pid);
                    hw_send_line_locked(cmd);
                    g_hw_port_cam[job.sub_pid] = -1;
                    g_hw_fs_pid = job.target_pid;
                    pthread_mutex_unlock(&g_hw_mtx);
                    log_msg("HD upgrade cam %d LIVE fullscreen %dx%d on pid=%d (%s, total %lldms)",
                            job.cam_idx + 1, g_vid_w, g_vid_h, job.target_pid,
                            is_dvrip ? "DVRIP" : "RTSP", (long long)(now_ms() - t0));
                }
                flipped = 1;
            }
        }
        if (!is_dvrip) av_packet_unref(pkt);
    }

    free(probe_idr);
    if (is_dvrip) {
        free(dv_buf);
        dvrip_close(&dvc);
    } else {
        av_packet_free(&pkt);
        avformat_close_input(&fmt);
    }
    return NULL;
}

static void cancel_main_upgrade(void) {
    pthread_mutex_lock(&g_upg_mtx);
    int was_active = g_upg_active;
    g_upg_active = 0;
    pthread_mutex_unlock(&g_upg_mtx);
    if (was_active) {
        pthread_join(g_upg_tid, NULL);
    }
}

static void start_main_upgrade(int cam_idx, int sub_pid, int my_fs_gen, const DvrConfig *cfg) {
    if (!cfg->cams[cam_idx].main_url[0]) return;
    if (strcmp(cfg->cams[cam_idx].main_url, cfg->cams[cam_idx].sub_url) == 0) return;

    pthread_mutex_lock(&g_hw_mtx);
    int cnt = g_hw_cnt;
    pthread_mutex_unlock(&g_hw_mtx);
    if (cnt < 2) return;

    UpgradeJob *job = calloc(1, sizeof(*job));
    if (!job) return;
    job->cam_idx = cam_idx;
    job->sub_pid = sub_pid;
    job->target_pid = 1 - sub_pid;
    job->fs_gen = my_fs_gen;
    snprintf(job->url, sizeof(job->url), "%s", cfg->cams[cam_idx].main_url);
    snprintf(job->transport, sizeof(job->transport), "%s", cfg->rtsp_transport);
    snprintf(job->sol, sizeof(job->sol), "%s", cfg->hw_solution);
    job->bsize_ms = cfg->hw_buffer_ms;

    pthread_mutex_lock(&g_upg_mtx);
    g_upg_active = 1;
    if (pthread_create(&g_upg_tid, NULL, main_upgrade_thread_fn, job) != 0) {
        g_upg_active = 0;
        free(job);
    }
    pthread_mutex_unlock(&g_upg_mtx);
}

/* ==================== Camera Role Helper ==================== */

/* Determine whether cam_idx should decode in SW right now (-1 = off, 0 = quad tile, 1 = full) */
static int cam_is_hw_assigned(int cam_idx, const DvrConfig *cfg) {
    if (g_no_hw_player || g_fb.headless) return 0;
    pthread_mutex_lock(&g_hw_mtx);
    int cnt = g_hw_cnt;
    pthread_mutex_unlock(&g_hw_mtx);
    if (strcasecmp(cfg->quad_decode_mode, "hybrid") != 0) return 0;
    return (cam_idx < cnt && cam_idx < 2);
}

static int cam_needs_sw_decode(int cam_idx, int *out_full) {
    pthread_mutex_lock(&g_state_mtx);
    int vm = g_view_mode;
    DvrConfig cfg = g_cfg;
    pthread_mutex_unlock(&g_state_mtx);

    if (vm == -1) {
        if (out_full) *out_full = 0;
        return !cam_is_hw_assigned(cam_idx, &cfg);
    }
    int use_hw_fs = (strcasecmp(cfg.fullscreen_backend, "hw") == 0) && !g_no_hw_player && !g_fb.headless;
    if (vm == cam_idx && !use_hw_fs) {
        if (out_full) *out_full = 1;
        return 1;
    }
    if (out_full) *out_full = 0;
    return 0;
}

static int avio_interrupt_cb(void *opaque) {
    CamRuntime *cam = (CamRuntime *)opaque;
    if (!g_running) return 1;
    pthread_mutex_lock(&g_state_mtx);
    int gen = g_generation;
    pthread_mutex_unlock(&g_state_mtx);
    if (gen != cam->local_gen) return 1;
    if (cam->io_deadline_ms > 0 && now_ms() > cam->io_deadline_ms) return 1;
    return 0;
}

static void cam_set_status(CamRuntime *cam, CamStatusEnum st, const char *err) {
    pthread_mutex_lock(&cam->mtx);
    cam->status = st;
    if (err) snprintf(cam->err_msg, sizeof(cam->err_msg), "%s", err);
    else cam->err_msg[0] = '\0';
    if (st != CAM_ST_LIVE && st != CAM_ST_HW_QUAD) cam->fps = 0.0;
    pthread_mutex_unlock(&cam->mtx);

    pthread_mutex_lock(&g_state_mtx);
    g_redraw_needed = 1;
    pthread_mutex_unlock(&g_state_mtx);
}

static char g_cached_ip[64] = "no-ip";

static void *cam_worker_thread(void *arg) {
    CamRuntime *cam = (CamRuntime *)arg;
    int idx = cam->index;

    while (g_running) {
        char url[DVR_STR_MAX];
        char transport[16];
        char qmode[32];
        int reconnect_sec = 3;
        int cur_gen = 0;

        pthread_mutex_lock(&g_state_mtx);
        cur_gen = g_generation;
        if (g_cams[idx].index == idx) {
            if (g_cfg.cams[idx].sub_url[0]) snprintf(url, sizeof(url), "%s", g_cfg.cams[idx].sub_url);
            else snprintf(url, sizeof(url), "%s", g_cfg.cams[idx].main_url);
        }
        snprintf(transport, sizeof(transport), "%s", g_cfg.rtsp_transport);
        snprintf(qmode, sizeof(qmode), "%s", g_cfg.quad_decode_mode);
        reconnect_sec = g_cfg.reconnect_sec;
        pthread_mutex_unlock(&g_state_mtx);

        cam->local_gen = cur_gen;

        if (!url[0]) {
            cam_set_status(cam, CAM_ST_ERROR, "URL not configured");
            sleep((unsigned int)reconnect_sec);
            continue;
        }

        cam_set_status(cam, CAM_ST_CONNECTING, NULL);

        int is_dvrip = (strncmp(url, "dvrip://", 8) == 0);
        DvripClient dvc;
        uint8_t *dv_buf = NULL;
        AVFormatContext *fmt = NULL;
        AVCodecParameters *cpar = NULL;
        const AVCodec *codec = NULL;
        int vstream = -1;

        if (is_dvrip) {
            cam->io_deadline_ms = now_ms() + 6000;
            if (dvrip_open(&dvc, url, avio_interrupt_cb, cam) != 0) {
                cam_set_status(cam, CAM_ST_ERROR, "DVRIP connect failed");
                pthread_mutex_lock(&cam->mtx); cam->reconnects++; pthread_mutex_unlock(&cam->mtx);
                goto wait_reconnect;
            }
            dv_buf = malloc(384 * 1024);
            codec = avcodec_find_decoder(AV_CODEC_ID_H264);
            if (!dv_buf || !codec) {
                free(dv_buf);
                dvrip_close(&dvc);
                goto wait_reconnect;
            }
            pthread_mutex_lock(&cam->mtx);
            snprintf(cam->codec_name, sizeof(cam->codec_name), "h264/dvrip");
            pthread_mutex_unlock(&cam->mtx);
        } else {
            fmt = avformat_alloc_context();
            if (!fmt) { usleep(500000); continue; }
            fmt->interrupt_callback.callback = avio_interrupt_cb;
            fmt->interrupt_callback.opaque = cam;
            cam->io_deadline_ms = now_ms() + 6000;

            AVDictionary *opts = NULL;
            av_dict_set(&opts, "rtsp_transport",
                        (strcasecmp(transport, "udp") == 0) ? "udp" : "tcp", 0);
            av_dict_set(&opts, "stimeout", "5000000", 0);
            av_dict_set(&opts, "rw_timeout", "5000000", 0);
            av_dict_set(&opts, "fflags", "nobuffer", 0);
            av_dict_set(&opts, "flags", "low_delay", 0);
            av_dict_set(&opts, "max_delay", "300000", 0);
            av_dict_set(&opts, "analyzeduration", "500000", 0);
            av_dict_set(&opts, "probesize", "65536", 0);

            int ret = avformat_open_input(&fmt, url, NULL, &opts);
            av_dict_free(&opts);
            if (ret < 0) {
                char ebuf[96];
                av_strerror(ret, ebuf, sizeof(ebuf));
                cam_set_status(cam, CAM_ST_ERROR, ebuf);
                avformat_free_context(fmt);
                pthread_mutex_lock(&cam->mtx); cam->reconnects++; pthread_mutex_unlock(&cam->mtx);
                goto wait_reconnect;
            }

            cam->io_deadline_ms = now_ms() + 6000;
            if (avformat_find_stream_info(fmt, NULL) < 0) {
                cam_set_status(cam, CAM_ST_ERROR, "stream_info failed");
                avformat_close_input(&fmt);
                pthread_mutex_lock(&cam->mtx); cam->reconnects++; pthread_mutex_unlock(&cam->mtx);
                goto wait_reconnect;
            }

            vstream = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
            if (vstream < 0) {
                cam_set_status(cam, CAM_ST_ERROR, "No video stream");
                avformat_close_input(&fmt);
                goto wait_reconnect;
            }

            cpar = fmt->streams[vstream]->codecpar;
            codec = avcodec_find_decoder(cpar->codec_id);
            if (!codec) {
                cam_set_status(cam, CAM_ST_ERROR, "Unsupported codec");
                avformat_close_input(&fmt);
                goto wait_reconnect;
            }

            pthread_mutex_lock(&cam->mtx);
            snprintf(cam->codec_name, sizeof(cam->codec_name), "%s", codec->name ? codec->name : "?");
            cam->src_w = cpar->width;
            cam->src_h = cpar->height;
            gop_set_extradata(&cam->gop, cpar->extradata, cpar->extradata_size);
            pthread_mutex_unlock(&cam->mtx);
        }

        /* Lazy SW decoder context (only allocated/opened when SW decode is actually needed) */
        AVCodecContext *cctx = NULL;
        AVPacket *pkt = av_packet_alloc();
        AVFrame *frame = av_frame_alloc();
        Rect tile = compute_tile_rect(idx);

        int64_t fps_t0 = now_ms();
        int fps_frames = 0;

        log_msg("Cam %d stream online (%s): %s tile=(%d,%d %dx%d)",
                idx + 1, is_dvrip ? "DVRIP" : "RTSP", codec->name,
                tile.x, tile.y, tile.w, tile.h);

        while (g_running) {
            pthread_mutex_lock(&g_state_mtx);
            int ng = g_generation;
            int vm = g_view_mode;
            int osd = g_osd_enabled;
            DvrConfig cfg_snap = g_cfg;
            pthread_mutex_unlock(&g_state_mtx);
            if (ng != cur_gen) break;

            cam->io_deadline_ms = now_ms() + 6000;
            const uint8_t *fdata = NULL;
            size_t flen = 0;
            int is_key = 0;

            if (is_dvrip) {
                int n = dvrip_read_frame(&dvc, dv_buf, 384 * 1024, &is_key, avio_interrupt_cb, cam);
                if (n <= 0) {
                    cam_set_status(cam, CAM_ST_ERROR, "DVRIP disconnected");
                    pthread_mutex_lock(&cam->mtx); cam->reconnects++; pthread_mutex_unlock(&cam->mtx);
                    break;
                }
                fdata = dv_buf;
                flen = (size_t)n;
                if (dvc.width > 0 && dvc.height > 0) {
                    pthread_mutex_lock(&cam->mtx);
                    cam->src_w = dvc.width;
                    cam->src_h = dvc.height;
                    pthread_mutex_unlock(&cam->mtx);
                }
            } else {
                int ret = av_read_frame(fmt, pkt);
                if (ret < 0) {
                    char ebuf[96];
                    if (ret == AVERROR_EOF) snprintf(ebuf, sizeof(ebuf), "Stream EOF");
                    else av_strerror(ret, ebuf, sizeof(ebuf));
                    cam_set_status(cam, CAM_ST_ERROR, ebuf);
                    pthread_mutex_lock(&cam->mtx); cam->reconnects++; pthread_mutex_unlock(&cam->mtx);
                    break;
                }
                if (pkt->stream_index != vstream) {
                    av_packet_unref(pkt);
                    continue;
                }
                is_key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
                fdata = pkt->data;
                flen = (size_t)pkt->size;
            }

            /* 1) Always update GOP cache for instant H.264 HW fullscreen switching */
            uint8_t sps_copy[SPS_MAX_BYTES];
            size_t sps_len = 0;
            if (codec->id == AV_CODEC_ID_H264) {
                pthread_mutex_lock(&cam->mtx);
                gop_push_pkt(&cam->gop, fdata, flen, is_key);
                if (is_key && cam->gop.sps_pps_len > 0) {
                    memcpy(sps_copy, cam->gop.sps_pps, cam->gop.sps_pps_len);
                    sps_len = cam->gop.sps_pps_len;
                }
                pthread_mutex_unlock(&cam->mtx);
            }

            /* 2) If this camera is currently feeding STVID[0] or STVID[1], push TS packet over UDP! */
            int hw_pid = -1;
            pthread_mutex_lock(&g_hw_mtx);
            if (g_hw_port_cam[0] == idx) hw_pid = 0;
            else if (g_hw_port_cam[1] == idx) hw_pid = 1;
            pthread_mutex_unlock(&g_hw_mtx);

            if (hw_pid >= 0 && codec->id == AV_CODEC_ID_H264) {
                /* Wait until initial burst/IDR completes before streaming live P-frames */
                if (!g_hw_need_idr[hw_pid] || is_key) {
                    if (is_key && g_hw_need_idr[hw_pid]) g_hw_need_idr[hw_pid] = 0;
                    ts_send_frame(hw_pid, fdata, flen, sps_copy, sps_len, is_key);
                }

                int64_t tnow = now_ms();
                fps_frames++;
                pthread_mutex_lock(&cam->mtx);
                double cur_fps = cam->fps;
                if (tnow - fps_t0 >= 1200) {
                    cur_fps = (double)fps_frames * 1000.0 / (double)(tnow - fps_t0);
                    fps_t0 = tnow;
                    fps_frames = 0;
                }
                cam->status = (vm == idx) ? CAM_ST_HW_FULLSCREEN : CAM_ST_HW_QUAD;
                cam->err_msg[0] = '\0';
                cam->fps = cur_fps;
                cam->frames_decoded++;
                cam->last_frame_ms = tnow;
                pthread_mutex_unlock(&cam->mtx);

                if (!is_dvrip) av_packet_unref(pkt);
                continue;
            }

            /* 3) Otherwise decode in SW only if visible on screen right now */
            int is_full = 0;
            if (!cam_needs_sw_decode(idx, &is_full)) {
                if (cctx) { avcodec_free_context(&cctx); }
                if (!is_dvrip) av_packet_unref(pkt);
                continue;
            }

            if (!is_full && strcasecmp(qmode, "keyframes") == 0 &&
                codec->id == AV_CODEC_ID_H264 && !is_key) {
                if (!is_dvrip) av_packet_unref(pkt);
                continue;
            }

            if (!cctx) {
                cctx = avcodec_alloc_context3(codec);
                if (!cctx || (cpar && avcodec_parameters_to_context(cctx, cpar) < 0)) {
                    if (cctx) avcodec_free_context(&cctx);
                    if (!is_dvrip) av_packet_unref(pkt);
                    continue;
                }
                cctx->thread_count = 1;
                cctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
                cctx->flags2 |= AV_CODEC_FLAG2_FAST;
                cctx->skip_loop_filter = AVDISCARD_ALL;
                cctx->skip_frame = (!is_full && strcasecmp(qmode, "keyframes") == 0)
                                 ? AVDISCARD_NONKEY : AVDISCARD_DEFAULT;
                if (avcodec_open2(cctx, codec, NULL) < 0) {
                    avcodec_free_context(&cctx);
                    if (!is_dvrip) av_packet_unref(pkt);
                    continue;
                }
            }

            if (is_dvrip) {
                av_packet_unref(pkt);
                pkt->data = dv_buf;
                pkt->size = (int)flen;
                pkt->flags = is_key ? AV_PKT_FLAG_KEY : 0;
            }

            if (avcodec_send_packet(cctx, pkt) == 0) {
                while (avcodec_receive_frame(cctx, frame) == 0) {
                    if (frame->width <= 0 || frame->height <= 0) continue;
                    int64_t tnow = now_ms();
                    fps_frames++;
                    double cur_fps;
                    pthread_mutex_lock(&cam->mtx);
                    cur_fps = cam->fps;
                    if (tnow - fps_t0 >= 1200) {
                        cur_fps = (double)fps_frames * 1000.0 / (double)(tnow - fps_t0);
                        fps_t0 = tnow;
                        fps_frames = 0;
                    }
                    cam->status = CAM_ST_LIVE;
                    cam->err_msg[0] = '\0';
                    cam->src_w = frame->width;
                    cam->src_h = frame->height;
                    cam->fps = cur_fps;
                    cam->frames_decoded++;
                    cam->last_frame_ms = tnow;
                    pthread_mutex_unlock(&cam->mtx);

                    Rect dst = is_full ? (Rect){0, 0, g_fb.width, g_fb.height} : tile;
                    pthread_mutex_lock(&g_state_mtx);
                    int vm_now = g_view_mode;
                    pthread_mutex_unlock(&g_state_mtx);
                    if ((is_full && vm_now == idx) || (!is_full && vm_now == -1)) {
                        yuv_blit_tile_to_fb(frame, &dst, idx, &cfg_snap,
                                            CAM_ST_LIVE, cur_fps, g_cached_ip, osd);
                    }
                }
            }
            if (is_dvrip) { pkt->data = NULL; pkt->size = 0; }
            else av_packet_unref(pkt);
        }

        if (cctx) avcodec_free_context(&cctx);
        av_frame_free(&frame);
        av_packet_free(&pkt);
        if (is_dvrip) {
            free(dv_buf);
            dvrip_close(&dvc);
        } else {
            avformat_close_input(&fmt);
        }

    wait_reconnect:
        for (int w = 0; w < reconnect_sec * 10 && g_running; w++) {
            pthread_mutex_lock(&g_state_mtx);
            int ng = g_generation;
            pthread_mutex_unlock(&g_state_mtx);
            if (ng != cur_gen) break;
            usleep(100000);
        }
    }

    return NULL;
}

/* ==================== Framebuffer Chrome / OSD Redraw ==================== */

static void draw_static_chrome(const char *ip_str, int full_redraw) {
    pthread_mutex_lock(&g_state_mtx);
    int vm = g_view_mode;
    int osd = g_osd_enabled;
    DvrConfig cfg = g_cfg;
    pthread_mutex_unlock(&g_state_mtx);

    int scale = get_scale();
    int bar_h = get_bar_h();

    pthread_mutex_lock(&g_fb.mtx);

    if (vm == -1) {
        if (full_redraw) {
            Rect t0 = compute_tile_rect(0);
            if (t0.x > 0) {
                fill_rect_locked(0, 0, t0.x, g_fb.height, COL_BG_DARK);
                fill_rect_locked(g_fb.width - t0.x, 0, t0.x, g_fb.height, COL_BG_DARK);
            }
            if (t0.y > 0) {
                fill_rect_locked(0, 0, g_fb.width, t0.y, COL_BG_DARK);
                fill_rect_locked(0, g_fb.height - t0.y, g_fb.width, t0.y, COL_BG_DARK);
            }
        }

        for (int i = 0; i < DVR_MAX_CAMS; i++) {
            Rect tr = compute_tile_rect(i);
            int is_hw = cam_is_hw_assigned(i, &cfg);

            pthread_mutex_lock(&g_cams[i].mtx);
            CamStatusEnum st = g_cams[i].status;
            int sw = g_cams[i].src_w, sh = g_cams[i].src_h;
            double fps = g_cams[i].fps;
            uint64_t fr = g_cams[i].frames_decoded;
            pthread_mutex_unlock(&g_cams[i].mtx);

            if (is_hw) {
                if (full_redraw) {
                    /* Punch transparent alpha=0 hole so STVID hardware video shines through! */
                    fill_rect_locked(tr.x, tr.y, tr.w, tr.h, COL_TRANSPARENT);
                }
                if (osd) draw_tile_osd_locked(i, &tr, &cfg, st, sw, sh, fps);
            } else if (full_redraw) {
                if (fr == 0) {
                    fill_rect_locked(tr.x, tr.y, tr.w, tr.h, COL_TILE_BG);
                    const char *msg = (st == CAM_ST_CONNECTING) ? "CONNECTING..." : "NO SIGNAL";
                    int tw = (int)strlen(msg) * 8 * scale;
                    draw_text_locked(tr.x + (tr.w - tw) / 2, tr.y + tr.h / 2 - 4 * scale,
                                     msg, scale, (st == CAM_ST_CONNECTING) ? COL_STATUS_CONN : COL_STATUS_ERR);
                }
                if (osd) draw_tile_osd_locked(i, &tr, &cfg, st, sw, sh, fps);
            }
        }
    } else {
        int use_hw = (strcasecmp(cfg.fullscreen_backend, "hw") == 0) && !g_no_hw_player && !g_fb.headless;
        if (use_hw && full_redraw) {
            fill_rect_locked(0, 0, g_fb.width, g_fb.height, COL_TRANSPARENT);
        }
        if (osd) {
            int top_h = (scale >= 2) ? 28 : 18;
            fill_rect_locked(6, 6, g_fb.width - 12, top_h, COL_HUD_BG);
            int badge_w = (scale >= 2) ? 84 : 46;
            fill_rect_locked(8, 8, badge_w, top_h - 4, CAM_BADGE_COLORS[vm]);
            char btxt[16];
            snprintf(btxt, sizeof(btxt), "[%s]", CAM_COLOR_TAG[vm]);
            draw_text_locked(11, 8 + (top_h - 4 - 8 * scale) / 2, btxt, scale,
                             (vm == 2) ? 0xFF101010u : COL_TEXT_WHITE);
            char title[128];
            snprintf(title, sizeof(title), "CAM %d: %.24s  (%s)",
                     vm + 1, cfg.cams[vm].name, use_hw ? "HW H.264" : "SW");
            draw_text_locked(badge_w + 16, 8 + (top_h - 4 - 8 * scale) / 2,
                             title, scale, COL_TEXT_WHITE);
            draw_bottom_bar_locked(ip_str, cfg.web_port, 1);
            (void)bar_h;
        }
    }

    pthread_mutex_unlock(&g_fb.mtx);
    if (g_fb.headless) fb_flush_headless();
}

/* ==================== View-Mode Switching (Instant!) ==================== */

static void apply_view_mode(int new_mode) {
    if (new_mode < -1 || new_mode >= DVR_MAX_CAMS) new_mode = -1;

    DvrConfig snap;
    int my_fs_gen;
    int use_hw;

    /* Bump g_fs_gen FIRST so any running main_upgrade_thread aborts immediately */
    pthread_mutex_lock(&g_state_mtx);
    g_view_mode = new_mode;
    g_fs_gen++;
    my_fs_gen = g_fs_gen;
    g_redraw_needed = 1;
    snap = g_cfg;
    use_hw = (strcasecmp(g_cfg.fullscreen_backend, "hw") == 0) && !g_no_hw_player && !g_fb.headless;
    pthread_mutex_unlock(&g_state_mtx);

    cancel_main_upgrade();

    pthread_mutex_lock(&g_hw_mtx);
    int hw_cnt = g_hw_cnt;
    int cur0 = g_hw_port_cam[0];
    int cur1 = g_hw_port_cam[1];
    pthread_mutex_unlock(&g_hw_mtx);

    if (new_mode == -1) {
        log_msg("View -> 2x2 QUAD (hybrid=%d hw_cnt=%d)",
                strcasecmp(snap.quad_decode_mode, "hybrid") == 0, hw_cnt);
        if (hw_cnt > 0 && strcasecmp(snap.quad_decode_mode, "hybrid") == 0) {
            Rect r0 = compute_tile_rect(0);
            if (cur0 == 0) {
                hw_set_vp_fb(0, r0.x, r0.y, r0.w, r0.h);
            } else {
                hw_play_cam_sub(0, 0, r0.x, r0.y, r0.w, r0.h, snap.hw_solution, snap.hw_buffer_ms);
            }
            if (hw_cnt >= 2) {
                Rect r1 = compute_tile_rect(1);
                if (cur1 == 1) {
                    hw_set_vp_fb(1, r1.x, r1.y, r1.w, r1.h);
                } else {
                    hw_play_cam_sub(1, 1, r1.x, r1.y, r1.w, r1.h, snap.hw_solution, snap.hw_buffer_ms);
                }
            }
        } else {
            if (hw_cnt >= 1) hw_stop(0);
            if (hw_cnt >= 2) hw_stop(1);
        }
        draw_static_chrome(g_cached_ip, 1);
        return;
    }

    /* Fullscreen camera new_mode */
    draw_static_chrome(g_cached_ip, 1);

    if (use_hw && hw_cnt > 0) {
        int active_pid = -1;
        if (hw_cnt == 1 && cur0 == new_mode) {
            /* Single-decoder fallback: instant 0.3ms resize on STVID[0] */
            log_msg("View -> FULLSCREEN CAM %d (INSTANT STVID[0] resize %dx%d!)", new_mode + 1, g_vid_w, g_vid_h);
            hw_set_fullscreen(0);
            active_pid = 0;
        } else if (hw_cnt >= 2 && cur1 == new_mode) {
            /* INSTANT 0.3ms resize! Cam is already live on AUX STVID[1], freeing primary STVID[0] for crisp HD */
            log_msg("View -> FULLSCREEN CAM %d (INSTANT STVID[1] resize %dx%d, HD -> STVID[0]!)", new_mode + 1, g_vid_w, g_vid_h);
            hw_stop(0);
            hw_set_fullscreen(1);
            active_pid = 1;
        } else {
            /* Always play SD preview on AUX STVID[1] so primary MAIN_VID STVID[0] is ALWAYS used for crisp 1280x720 HD (no AUX decimation)! */
            int sub_pid = (hw_cnt >= 2) ? 1 : 0;
            log_msg("View -> FULLSCREEN CAM %d (GOP burst into STVID[%d] %dx%d, HD -> STVID[%d])",
                    new_mode + 1, sub_pid, g_vid_w, g_vid_h, 1 - sub_pid);
            if (hw_cnt >= 2) hw_stop(1 - sub_pid);
            hw_play_cam_sub(sub_pid, new_mode, 0, 0, g_fb.width, g_fb.height,
                            snap.hw_solution, snap.hw_buffer_ms);
            hw_set_fullscreen(sub_pid);
            active_pid = sub_pid;
        }
        pthread_mutex_lock(&g_hw_mtx);
        g_hw_fs_pid = active_pid;
        pthread_mutex_unlock(&g_hw_mtx);

        /* Seamless background upgrade to main_url via idle STVID decoder */
        start_main_upgrade(new_mode, active_pid, my_fs_gen, &snap);
    } else {
        if (hw_cnt >= 1) hw_stop(0);
        if (hw_cnt >= 2) hw_stop(1);
    }
}

static void toggle_camera(int cam_idx) {
    pthread_mutex_lock(&g_state_mtx);
    int cur = g_view_mode;
    pthread_mutex_unlock(&g_state_mtx);
    apply_view_mode(cur == cam_idx ? -1 : cam_idx);
}

static void step_camera(int delta) {
    pthread_mutex_lock(&g_state_mtx);
    int cur = g_view_mode;
    pthread_mutex_unlock(&g_state_mtx);
    if (cur < 0) apply_view_mode(delta > 0 ? 0 : DVR_MAX_CAMS - 1);
    else apply_view_mode((cur + delta + DVR_MAX_CAMS) % DVR_MAX_CAMS);
}

static void reload_config_now(void) {
    DvrConfig new_cfg;
    dvr_config_load(g_cfg_path, &new_cfg);

    pthread_mutex_lock(&g_state_mtx);
    g_cfg = new_cfg;
    g_osd_enabled = new_cfg.osd_enabled;
    int vm = g_view_mode;
    g_generation++;
    g_redraw_needed = 1;
    pthread_mutex_unlock(&g_state_mtx);

    log_msg("Reloaded config from %s (quad=%s, fs=%s, sol=%s, bsize=%dms)",
            g_cfg_path, new_cfg.quad_decode_mode, new_cfg.fullscreen_backend,
            new_cfg.hw_solution, new_cfg.hw_buffer_ms);
    apply_view_mode(vm);
}

static void handle_command_str(const char *raw) {
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", raw);
    size_t len = strlen(buf);
    while (len > 0 && isspace((unsigned char)buf[len - 1])) buf[--len] = '\0';
    char *cmd = buf;
    while (*cmd && isspace((unsigned char)*cmd)) cmd++;
    if (!*cmd) return;

    log_msg("CMD: %s", cmd);
    if (strcasecmp(cmd, "quad") == 0 || strcasecmp(cmd, "grid") == 0) {
        apply_view_mode(-1);
    } else if (strncasecmp(cmd, "cam ", 4) == 0) {
        int n = atoi(cmd + 4);
        if (n >= 1 && n <= DVR_MAX_CAMS) apply_view_mode(n - 1);
    } else if (strncasecmp(cmd, "toggle ", 7) == 0) {
        int n = atoi(cmd + 7);
        if (n >= 1 && n <= DVR_MAX_CAMS) toggle_camera(n - 1);
    } else if (strcasecmp(cmd, "next") == 0) {
        step_camera(+1);
    } else if (strcasecmp(cmd, "prev") == 0) {
        step_camera(-1);
    } else if (strcasecmp(cmd, "osd") == 0) {
        pthread_mutex_lock(&g_state_mtx);
        g_osd_enabled = !g_osd_enabled;
        g_redraw_needed = 1;
        pthread_mutex_unlock(&g_state_mtx);
    } else if (strncasecmp(cmd, "osd ", 4) == 0) {
        pthread_mutex_lock(&g_state_mtx);
        g_osd_enabled = atoi(cmd + 4) ? 1 : 0;
        g_redraw_needed = 1;
        pthread_mutex_unlock(&g_state_mtx);
    } else if (strcasecmp(cmd, "reload") == 0) {
        reload_config_now();
    } else if (strcasecmp(cmd, "quit") == 0) {
        g_running = 0;
    }
}

/* ==================== LIRC IR Remote Thread ==================== */

static void handle_lirc_button(const char *btn, int repeat) {
    if (repeat != 0) return;
    log_msg("IR button: %s", btn);
    if (strcasecmp(btn, "red") == 0 || strcmp(btn, "1") == 0) {
        toggle_camera(0);
    } else if (strcasecmp(btn, "green") == 0 || strcmp(btn, "2") == 0) {
        toggle_camera(1);
    } else if (strcasecmp(btn, "yellow") == 0 || strcmp(btn, "3") == 0) {
        toggle_camera(2);
    } else if (strcasecmp(btn, "blue") == 0 || strcmp(btn, "4") == 0) {
        toggle_camera(3);
    } else if (strcasecmp(btn, "back") == 0 || strcasecmp(btn, "exit") == 0 ||
               strcasecmp(btn, "ok") == 0 || strcasecmp(btn, "menu") == 0 ||
               strcasecmp(btn, "stop") == 0 || strcmp(btn, "0") == 0) {
        apply_view_mode(-1);
    } else if (strcasecmp(btn, "left") == 0 || strcasecmp(btn, "ch-") == 0 || strcasecmp(btn, "page-") == 0) {
        step_camera(-1);
    } else if (strcasecmp(btn, "right") == 0 || strcasecmp(btn, "ch+") == 0 || strcasecmp(btn, "page+") == 0) {
        step_camera(+1);
    } else if (strcasecmp(btn, "info") == 0) {
        pthread_mutex_lock(&g_state_mtx);
        g_osd_enabled = !g_osd_enabled;
        g_redraw_needed = 1;
        pthread_mutex_unlock(&g_state_mtx);
    } else if (strcasecmp(btn, "refresh") == 0 || strcasecmp(btn, "play") == 0) {
        reload_config_now();
    }
}

static void *lirc_thread_fn(void *arg) {
    (void)arg;
    while (g_running) {
        char sock_path[64];
        pthread_mutex_lock(&g_state_mtx);
        snprintf(sock_path, sizeof(sock_path), "%s", g_cfg.lirc_socket);
        pthread_mutex_unlock(&g_state_mtx);

        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) { sleep(2); continue; }

        struct sockaddr_un sa;
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", sock_path);

        if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
            close(fd);
            usleep(500000);
            continue;
        }

        log_msg("Connected to LIRC socket: %s", sock_path);
        struct timeval tv = { 1, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        char buf[512];
        size_t used = 0;
        while (g_running) {
            ssize_t n = recv(fd, buf + used, sizeof(buf) - 1 - used, 0);
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
                break;
            }
            if (n == 0) break;
            used += (size_t)n;
            buf[used] = '\0';

            char *nl;
            while ((nl = strchr(buf, '\n')) != NULL) {
                *nl = '\0';
                char code[64], rep_str[16], btn[64], remote[64];
                if (sscanf(buf, "%63s %15s %63s %63s", code, rep_str, btn, remote) >= 3) {
                    int rep = (int)strtol(rep_str, NULL, 16);
                    handle_lirc_button(btn, rep);
                }
                size_t rem = used - (size_t)(nl - buf + 1);
                memmove(buf, nl + 1, rem);
                used = rem;
                buf[used] = '\0';
            }
            if (used >= sizeof(buf) - 2) used = 0;
        }
        close(fd);
        usleep(300000);
    }
    return NULL;
}

/* ==================== Control FIFO Thread ==================== */

static void *cmd_fifo_thread_fn(void *arg) {
    (void)arg;
    unlink(g_cmd_fifo);
    if (mkfifo(g_cmd_fifo, 0666) != 0 && errno != EEXIST) {
        log_msg("WARN: cannot create cmd FIFO %s: %s", g_cmd_fifo, strerror(errno));
        return NULL;
    }
    chmod(g_cmd_fifo, 0666);

    int fd = open(g_cmd_fifo, O_RDWR | O_NONBLOCK);
    if (fd < 0) return NULL;

    char line[256];
    size_t used = 0;
    while (g_running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        struct timeval tv = { 0, 250000 };
        int r = select(fd + 1, &rfds, NULL, NULL, &tv);
        if (r > 0 && FD_ISSET(fd, &rfds)) {
            ssize_t n = read(fd, line + used, sizeof(line) - 1 - used);
            if (n > 0) {
                used += (size_t)n;
                line[used] = '\0';
                char *nl;
                while ((nl = strchr(line, '\n')) != NULL) {
                    *nl = '\0';
                    handle_command_str(line);
                    size_t rem = used - (size_t)(nl - line + 1);
                    memmove(line, nl + 1, rem);
                    used = rem;
                    line[used] = '\0';
                }
                if (used >= sizeof(line) - 2) used = 0;
            }
        }
    }
    close(fd);
    unlink(g_cmd_fifo);
    return NULL;
}

/* ==================== Network IP & Status JSON ==================== */

static void get_primary_ip(char *out, size_t sz) {
    snprintf(out, sz, "no-ip");
    struct ifaddrs *ifa = NULL;
    if (getifaddrs(&ifa) != 0) return;
    for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
        if (p->ifa_flags & IFF_LOOPBACK) continue;
        struct sockaddr_in *sin = (struct sockaddr_in *)p->ifa_addr;
        if (inet_ntop(AF_INET, &sin->sin_addr, out, (socklen_t)sz)) break;
    }
    freeifaddrs(ifa);
}

static void json_escape(const char *src, char *dst, size_t sz) {
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 2 < sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            if (j + 3 >= sz) break;
            dst[j++] = '\\';
            dst[j++] = (char)c;
        } else if (c >= 32) {
            dst[j++] = (char)c;
        }
    }
    dst[j] = '\0';
}

static void write_status_json(const char *ip_str) {
    char tmp[300];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_status_path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;

    pthread_mutex_lock(&g_state_mtx);
    int vm = g_view_mode;
    int osd = g_osd_enabled;
    DvrConfig cfg = g_cfg;
    pthread_mutex_unlock(&g_state_mtx);

    pthread_mutex_lock(&g_hw_mtx);
    int hw_cnt = g_hw_cnt;
    pthread_mutex_unlock(&g_hw_mtx);

    int64_t up_sec = (now_ms() - g_start_ms) / 1000;
    fprintf(f, "{\n");
    fprintf(f, "  \"version\": \"2.1\",\n");
    fprintf(f, "  \"mode\": \"%s\",\n", (vm == -1) ? "quad" : "fullscreen");
    fprintf(f, "  \"active_cam\": %d,\n", (vm == -1) ? 0 : (vm + 1));
    fprintf(f, "  \"osd_enabled\": %d,\n", osd);
    fprintf(f, "  \"hw_decoders\": %d,\n", hw_cnt);
    fprintf(f, "  \"ip\": \"%s\",\n", ip_str);
    fprintf(f, "  \"web_port\": %d,\n", cfg.web_port);
    fprintf(f, "  \"fb_width\": %d,\n", g_fb.width);
    fprintf(f, "  \"fb_height\": %d,\n", g_fb.height);
    fprintf(f, "  \"uptime_sec\": %lld,\n", (long long)up_sec);
    fprintf(f, "  \"quad_decode_mode\": \"%s\",\n", cfg.quad_decode_mode);
    fprintf(f, "  \"fullscreen_backend\": \"%s\",\n", cfg.fullscreen_backend);
    fprintf(f, "  \"cameras\": [\n");

    for (int i = 0; i < DVR_MAX_CAMS; i++) {
        char ename[128], eerr[256], ecodec[64];
        pthread_mutex_lock(&g_cams[i].mtx);
        CamStatusEnum st = g_cams[i].status;
        int sw = g_cams[i].src_w, sh = g_cams[i].src_h;
        double fps = g_cams[i].fps;
        uint64_t fr = g_cams[i].frames_decoded;
        uint64_t rc = g_cams[i].reconnects;
        json_escape(g_cams[i].err_msg, eerr, sizeof(eerr));
        json_escape(g_cams[i].codec_name, ecodec, sizeof(ecodec));
        pthread_mutex_unlock(&g_cams[i].mtx);

        json_escape(cfg.cams[i].name, ename, sizeof(ename));
        fprintf(f, "    {\"id\": %d, \"color\": \"%s\", \"name\": \"%s\", \"status\": \"%s\", "
                   "\"codec\": \"%s\", \"width\": %d, \"height\": %d, \"fps\": %.2f, "
                   "\"frames\": %llu, \"reconnects\": %llu, \"error\": \"%s\"}%s\n",
                i + 1, CAM_COLOR_TAG[i], ename, cam_status_str(st),
                ecodec, sw, sh, fps,
                (unsigned long long)fr, (unsigned long long)rc, eerr,
                (i < DVR_MAX_CAMS - 1) ? "," : "");
    }
    fprintf(f, "  ]\n}\n");
    fclose(f);
    rename(tmp, g_status_path);
}

/* ==================== HW UDP Stall Watchdog (/proc/net/udp) ==================== */

static void tune_udp_rmem_default(void) {
    FILE *f = fopen("/proc/sys/net/core/rmem_default", "w");
    if (f) {
        fprintf(f, "524288\n");
        fclose(f);
    }
}

static void check_hw_udp_watchdog(int64_t now) {
    static unsigned int prev_drops[2] = { 0, 0 };
    static unsigned int prev_inode[2] = { 0, 0 };
    static int stall_ticks[2] = { 0, 0 };
    static int64_t last_recover_ms[2] = { 0, 0 };

    if (g_no_hw_player || g_fb.headless) return;
    pthread_mutex_lock(&g_hw_mtx);
    int hw_cnt = g_hw_cnt;
    int port_cam[2] = { g_hw_port_cam[0], g_hw_port_cam[1] };
    pthread_mutex_unlock(&g_hw_mtx);
    if (hw_cnt <= 0) return;

    FILE *f = fopen("/proc/net/udp", "r");
    if (!f) return;

    unsigned int rxq[2] = { 0, 0 };
    unsigned int drops[2] = { 0, 0 };
    unsigned int inode[2] = { 0, 0 };
    int found[2] = { 0, 0 };

    char line[256];
    while (fgets(line, sizeof(line), f)) {
        unsigned int laddr = 0, lport = 0, raddr = 0, rport = 0, st = 0;
        unsigned int txq = 0, rq = 0, tr = 0, tmw = 0, retx = 0, uid = 0, tmo = 0, ino = 0, ref = 0, drp = 0;
        unsigned long ptr = 0;
        if (sscanf(line, " %*d: %x:%x %x:%x %x %x:%x %x:%x %x %u %u %u %u %lx %u",
                   &laddr, &lport, &raddr, &rport, &st, &txq, &rq,
                   &tr, &tmw, &retx, &uid, &tmo, &ino, &ref, &ptr, &drp) >= 16) {
            if (lport == (unsigned int)HW_UDP_PORT_BASE) {
                rxq[0] = rq; drops[0] = drp; inode[0] = ino; found[0] = 1;
            } else if (lport == (unsigned int)(HW_UDP_PORT_BASE + 1)) {
                rxq[1] = rq; drops[1] = drp; inode[1] = ino; found[1] = 1;
            }
        }
    }
    fclose(f);

    int need_fs_recover = 0;
    for (int pid = 0; pid < 2 && pid < hw_cnt; pid++) {
        if (!found[pid] || port_cam[pid] < 0) {
            stall_ticks[pid] = 0;
            prev_inode[pid] = 0;
            prev_drops[pid] = 0;
            continue;
        }
        if (inode[pid] != prev_inode[pid]) {
            prev_inode[pid] = inode[pid];
            prev_drops[pid] = drops[pid];
            stall_ticks[pid] = 0;
            continue;
        }
        unsigned int ddrops = (drops[pid] >= prev_drops[pid]) ? (drops[pid] - prev_drops[pid]) : 0;
        prev_drops[pid] = drops[pid];

        if (rxq[pid] >= 0x18000u || ddrops >= 30u) {
            stall_ticks[pid]++;
        } else {
            stall_ticks[pid] = 0;
        }

        if (stall_ticks[pid] >= 2 && (now - last_recover_ms[pid] >= 10000)) {
            stall_ticks[pid] = 0;
            last_recover_ms[pid] = now;
            log_msg("WARN: HW pid=%d UDP stall detected (rxq=0x%x drops=+%u), auto-recovering!",
                    pid, rxq[pid], ddrops);

            pthread_mutex_lock(&g_state_mtx);
            int vm = g_view_mode;
            DvrConfig snap = g_cfg;
            pthread_mutex_unlock(&g_state_mtx);

            if (vm == -1) {
                if (strcasecmp(snap.quad_decode_mode, "hybrid") == 0) {
                    Rect r = compute_tile_rect(pid);
                    hw_play_cam_sub(pid, pid, r.x, r.y, r.w, r.h, snap.hw_solution, snap.hw_buffer_ms);
                }
            } else {
                need_fs_recover = 1;
            }
        }
    }

    if (need_fs_recover) {
        pthread_mutex_lock(&g_state_mtx);
        int vm = g_view_mode;
        pthread_mutex_unlock(&g_state_mtx);
        if (vm >= 0) apply_view_mode(vm);
    }
}

/* ==================== Main ==================== */

int main(int argc, char **argv) {
    int headless = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            snprintf(g_cfg_path, sizeof(g_cfg_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--status") == 0 && i + 1 < argc) {
            snprintf(g_status_path, sizeof(g_status_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--cmd-fifo") == 0 && i + 1 < argc) {
            snprintf(g_cmd_fifo, sizeof(g_cmd_fifo), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--headless-ppm") == 0 && i + 1 < argc) {
            headless = 1;
            snprintf(g_headless_ppm, sizeof(g_headless_ppm), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--no-hw-player") == 0) {
            g_no_hw_player = 1;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("MAG254-DVRd v2.0 Usage: %s [--config /etc/dvr.conf] [--status /ram/dvr_status.json] "
                   "[--cmd-fifo /var/run/mag-dvrd.cmd] [--headless-ppm out.ppm] [--no-hw-player]\n", argv[0]);
            return 0;
        }
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGPIPE, SIG_IGN);

    g_start_ms = now_ms();
    tune_udp_rmem_default();
    yuv_init_lut();
    avformat_network_init();
    av_log_set_level(AV_LOG_ERROR);

    g_ts[0].sock = -1;
    g_ts[1].sock = -1;

    if (dvr_config_load(g_cfg_path, &g_cfg) != 0) {
        log_msg("Config %s not found, using built-in v2.0 defaults", g_cfg_path);
    }
    g_osd_enabled = g_cfg.osd_enabled;

    if (!headless && !g_no_hw_player) {
        const char *bin = g_cfg.player_bin[0] ? g_cfg.player_bin : "/usr/local/bin/mag-hwplay";
        /* Prefer mag-hwplay if present even if legacy dvr.conf still points to /home/default/Player */
        if (access("/usr/local/bin/mag-hwplay", X_OK) == 0) bin = "/usr/local/bin/mag-hwplay";
        int hw_cnt = hw_player_start(bin);
        log_msg("HW decoder backend: %d STVID instance(s) from %s", hw_cnt, bin);
        for (int i = 0; i < 20 && access(g_cfg.fb_device, R_OK | W_OK) != 0; i++) {
            usleep(200000);
        }
    }

    if (fb_init(&g_fb, g_cfg.fb_device, headless) != 0) {
        log_msg("FATAL: framebuffer init failed");
        hw_player_shutdown();
        return 1;
    }
    detect_video_plane_size();

    for (int i = 0; i < DVR_MAX_CAMS; i++) {
        memset(&g_cams[i], 0, sizeof(g_cams[i]));
        g_cams[i].index = i;
        pthread_mutex_init(&g_cams[i].mtx, NULL);
    }

    get_primary_ip(g_cached_ip, sizeof(g_cached_ip));

    /* Start all 4 camera RTSP reader/cache/decoder threads */
    pthread_t cam_tids[DVR_MAX_CAMS];
    for (int i = 0; i < DVR_MAX_CAMS; i++) {
        pthread_create(&cam_tids[i], NULL, cam_worker_thread, &g_cams[i]);
    }

    pthread_t lirc_tid, cmd_tid;
    pthread_create(&lirc_tid, NULL, lirc_thread_fn, NULL);
    pthread_create(&cmd_tid, NULL, cmd_fifo_thread_fn, NULL);

    /* Activate initial 2x2 quad view (hybrid HW+SW if available) */
    apply_view_mode(-1);

    int64_t last_status_ms = 0;
    int64_t last_ip_ms = now_ms();
    int64_t last_chrome_ms = now_ms();
    int64_t last_wdog_ms = now_ms();

    log_msg("MAG254-DVRd v2.0 running (%dx%d, quad=%s, fs=%s, sol=%s, bsize=%dms)",
            g_fb.width, g_fb.height, g_cfg.quad_decode_mode, g_cfg.fullscreen_backend,
            g_cfg.hw_solution, g_cfg.hw_buffer_ms);

    while (g_running) {
        if (g_reload_req) {
            g_reload_req = 0;
            reload_config_now();
        }

        int64_t t = now_ms();
        if (t - last_ip_ms >= 5000) {
            get_primary_ip(g_cached_ip, sizeof(g_cached_ip));
            last_ip_ms = t;
        }

        int need = 0;
        pthread_mutex_lock(&g_state_mtx);
        need = g_redraw_needed;
        g_redraw_needed = 0;
        pthread_mutex_unlock(&g_state_mtx);

        /* Periodically refresh HW tile OSD badges (~1 Hz) without disturbing SW tiles */
        if (need || (t - last_chrome_ms >= 1000)) {
            draw_static_chrome(g_cached_ip, need);
            last_chrome_ms = t;
        }

        if (t - last_status_ms >= 1000) {
            write_status_json(g_cached_ip);
            last_status_ms = t;
        }

        if (t - last_wdog_ms >= 2000) {
            check_hw_udp_watchdog(t);
            last_wdog_ms = t;
        }

        usleep(100000);
    }

    log_msg("Shutting down MAG254-DVRd v2.0...");
    pthread_mutex_lock(&g_state_mtx);
    g_fs_gen++;
    pthread_mutex_unlock(&g_state_mtx);
    cancel_main_upgrade();
    hw_player_shutdown();

    for (int i = 0; i < 2; i++) {
        pthread_mutex_lock(&g_ts_mtx[i]);
        tsmux_close(&g_ts[i]);
        pthread_mutex_unlock(&g_ts_mtx[i]);
        pthread_mutex_destroy(&g_ts_mtx[i]);
    }

    for (int i = 0; i < DVR_MAX_CAMS; i++) {
        pthread_join(cam_tids[i], NULL);
        gop_free(&g_cams[i].gop);
        pthread_mutex_destroy(&g_cams[i].mtx);
    }
    pthread_join(lirc_tid, NULL);
    pthread_join(cmd_tid, NULL);

    fb_close(&g_fb);
    avformat_network_deinit();
    return 0;
}
