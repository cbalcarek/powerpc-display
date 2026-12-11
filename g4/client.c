/*
 * PowerPC Display — the PowerPC Mac side (Mac OS X 10.4 Tiger; G3, G4 or G5).
 *
 * Receives the Apple Silicon Mac's screen and shows it full screen. When the
 * other Mac disconnects, this Mac's own desktop comes back. Command+Escape
 * quits (in the app: pauses and returns to the PowerPC Display window).
 *
 * Performance notes:
 *   - Pixels arrive in this Mac's native big-endian format: no conversion.
 *   - The decode buffer is the OpenGL texture's backing store (Apple client
 *     storage + texture range), so changed rows go to the GPU by DMA.
 *   - Only the rows that changed are re-uploaded; a fence keeps the CPU from
 *     overwriting memory the GPU is still reading.
 *   - A tile cache lets content seen before (menus closing, switching apps
 *     back) arrive as 12-byte references instead of pixels. Its size follows
 *     the installed RAM.
 *   - The colour depth is picked for the machine: 16-bit on a G3 (no AltiVec,
 *     slower bus) or with little video memory, 32-bit otherwise.
 *   - Without usable OpenGL (old ATI Rage chips, very large screens, or an
 *     emulator) it draws straight into the framebuffer with 8-byte stores,
 *     which is safe for video memory.
 *   - Advertised with Bonjour as _g4display._tcp, so the other Mac finds it
 *     without IP addresses (works over a direct cable).
 *   - Keeps the display from sleeping while it is showing the other Mac.
 *
 * Build: double-click "Build PowerPC Display.command" (needs Xcode 2.5). It
 *        makes one app with code tuned for G3, G4 (7400 and 7450) and G5;
 *        the system picks the right one at launch.
 * Run:   ./ppcdisplay  (-16/-32: colour depth, -c N: cache tiles, -v: stats,
 *                       -t: test mode without drawing, for emulators)
 */
#include "g4codec.h"
#include "g4auth.h"
#include "g4client.h"

#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <ApplicationServices/ApplicationServices.h>
#include <Carbon/Carbon.h>
#include <AudioUnit/AudioUnit.h>
#include <libkern/OSAtomic.h>

#include <arpa/inet.h>
#include <dns_sd.h>
#ifndef DNSSD_API
#define DNSSD_API     /* older dns_sd.h headers don't define it */
#endif
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <ifaddrs.h>
#include <net/if.h>
#ifdef __APPLE__
#include <net/if_dl.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <IOKit/graphics/IOGraphicsLib.h>
#endif
#include <sys/sysctl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

static int  opt_depth   = 0;    /* 0 = automatic */
static int  opt_verbose = 0;
static int  opt_port    = G4_PORT;
static int  opt_slots   = -1;   /* -1 = automatic (from RAM) */
static int  opt_test    = 0;   /* -t: no OpenGL, decode only, save PNG snapshots */
static volatile int quit_requested = 0;
static int app_mode = 0;   /* set by the Tiger app (app.m) */
static int opt_sleep_with_host = 1;
static char log_path[1024];                /* the app's log file (its stderr), for G4_DIAG_LOGS */
static char app_version[32];               /* set by the app: offered updates are compared with it */
static char ready_version[32];             /* an update already downloaded this run */
static g4c_update_fn update_hook = NULL;   /* sleep when the other Mac does */
static int opt_always_gl = 0;  /* app: use OpenGL even on Rage 128-class GPUs */
static const char *render_name = "none";
static int opt_hwcursor = 1;   /* app: show the pointer as the real (hardware) cursor */
static g4c_cursor_fn cursor_hook = NULL;
static volatile int g_paused = 0;
static void report(int state, const char *text);
static void stats_line(char *out, size_t n, double secs, double frames, double draws, double bytes,
                       double decode_ms, double wait_ms, double upload_ms, double upload_kb, double flush_ms);
static void set_stats_text(const char *head, const char *line);
static int local_mac(int fd, uint8_t mac[6]);
static void sleep_with_host(void);

/* ------------------------------------------------------------------ */

static double now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec * 1000.0 + tv.tv_usec / 1000.0;
}

static int read_full(int fd, void *buf, size_t n)
{
    uint8_t *p = (uint8_t *)buf;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r == 0) return -1;
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        p += r; n -= (size_t)r;
    }
    return 0;
}

/* the engine and input threads both send: one whole message at a time */
static pthread_mutex_t write_lock = PTHREAD_MUTEX_INITIALIZER;

static int write_full(int fd, const void *buf, size_t n)
{
    const uint8_t *p = (const uint8_t *)buf;
    int rc = 0;
    pthread_mutex_lock(&write_lock);
    while (n) {
        ssize_t r = write(fd, p, n);
        if (r < 0) { if (errno == EINTR) continue; rc = -1; break; }
        p += r; n -= (size_t)r;
    }
    pthread_mutex_unlock(&write_lock);
    return rc;
}

static int send_u32_msg(int fd, int type, uint32_t v)
{
    uint8_t m[G4_HDR_SIZE + 4];
    g4_put_header(m, type, 4);
    g4_put32(m + G4_HDR_SIZE, v);
    return write_full(fd, m, sizeof m);
}

/* Command (55) + Escape (53) held down */
static int quit_keys_down(void)
{
    KeyMap km;
    const unsigned char *k = (const unsigned char *)km;
    GetKeys(km);
    return ((k[53 >> 3] >> (53 & 7)) & 1) && ((k[55 >> 3] >> (55 & 7)) & 1);
}

static int has_ext(const char *name)
{
    const char *exts = (const char *)glGetString(GL_EXTENSIONS);
    size_t n = strlen(name);
    while (exts && (exts = strstr(exts, name)) != NULL) {
        if (exts[n] == ' ' || exts[n] == '\0') return 1;
        exts += n;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* what kind of PowerPC Mac this is */

static struct {
    int done;
    int gen;            /* 3 = G3, 4 = G4, 5 = G5 */
    int altivec;
    int subtype;
    double mem_mb;
    double vram_mb;     /* largest accelerated renderer on the main display, 0 = unknown */
} mach;

static void probe_machine(void)
{
    int v = 0;
    size_t n;
    unsigned long long mem = 0;

    if (mach.done) return;
    mach.done = 1;
    n = sizeof v;
    if (sysctlbyname("hw.optional.altivec", &v, &n, NULL, 0) == 0) mach.altivec = v != 0;
    else { n = sizeof v; if (sysctlbyname("hw.vectorunit", &v, &n, NULL, 0) == 0) mach.altivec = v != 0; }
    n = sizeof v; v = 0;
    if (sysctlbyname("hw.cpusubtype", &v, &n, NULL, 0) == 0) mach.subtype = v;
    switch (mach.subtype) {
    case 9:   mach.gen = 3; break;                 /* CPU_SUBTYPE_POWERPC_750  */
    case 10: case 11: mach.gen = 4; break;         /* 7400 / 7450              */
    case 100: mach.gen = 5; break;                 /* 970                      */
    default:  mach.gen = mach.altivec ? 4 : 3; break;
    }
    n = sizeof mem;
    if (sysctlbyname("hw.memsize", &mem, &n, NULL, 0) == 0) {
        mach.mem_mb = (double)mem / (1024.0 * 1024.0);
    }

    {
        CGLRendererInfoObj ri = NULL;
        GLint nr = 0, i;
        if (CGLQueryRendererInfo(CGDisplayIDToOpenGLDisplayMask(CGMainDisplayID()), &ri, &nr) == kCGLNoError && ri) {
            for (i = 0; i < nr; i++) {
                GLint acc = 0, vram = 0;
                CGLDescribeRenderer(ri, i, kCGLRPAccelerated, &acc);
                CGLDescribeRenderer(ri, i, kCGLRPVideoMemory, &vram);
                if (acc && vram / 1048576.0 > mach.vram_mb) mach.vram_mb = vram / 1048576.0;
            }
            CGLDestroyRendererInfo(ri);
        }
    }
}

/* colour depth to use when the user hasn't chosen one */
static int auto_depth(int W, int H)
{
    double need_mb = (double)W * H * 4 * 3 / 1048576.0 + 4;   /* 2 screen buffers + texture */
    probe_machine();
    if ((int)CGDisplayBitsPerPixel(CGMainDisplayID()) == 16) return 16;   /* screen is in Thousands */
    if (mach.gen == 3) return 16;                                         /* G3: half the memory traffic */
    if (mach.vram_mb > 0 && mach.vram_mb < need_mb) return 16;            /* not enough VRAM for 32-bit */
    return 32;
}

/* tile cache size that fits comfortably in RAM */
static int auto_slots(void)
{
    probe_machine();
    if (mach.mem_mb <= 0)   return G4_DEFAULT_SLOTS;
    if (mach.mem_mb <= 256) return 512;
    if (mach.mem_mb <= 512) return 1024;
    if (mach.mem_mb <= 1024) return 2048;
    return 4096;
}

int g4c_auto_depth(void)
{
    CGDirectDisplayID d = CGMainDisplayID();
    return auto_depth((int)CGDisplayPixelsWide(d), (int)CGDisplayPixelsHigh(d));
}

const char *g4c_machine_summary(void)
{
    static char buf[160];
    const char *cpu;
    probe_machine();
    switch (mach.subtype) {
    case 9:   cpu = "PowerPC G3"; break;
    case 10:  cpu = "PowerPC G4 (7400)"; break;
    case 11:  cpu = "PowerPC G4 (7450)"; break;
    case 100: cpu = "PowerPC G5"; break;
    default:  cpu = mach.gen == 3 ? "PowerPC G3" : "PowerPC G4"; break;
    }
    if (mach.vram_mb > 0)
        snprintf(buf, sizeof buf, "%s, %.0f MB RAM, %.0f MB video memory", cpu, mach.mem_mb, mach.vram_mb);
    else
        snprintf(buf, sizeof buf, "%s, %.0f MB RAM", cpu, mach.mem_mb);
    return buf;
}

/* ------------------------------------------------------------------ */

typedef struct {
    int fd;
    int W, H, depth, bpp;
    CGDirectDisplayID display;
    CGLContextObj ctx;
    GLuint fbtex, curtex;
    GLenum fmt_type;
    GLenum target;             /* GL_TEXTURE_RECTANGLE_EXT, or GL_TEXTURE_2D on
                                  older GPUs (Rage 128): power-of-two textures */
    int tex_w, tex_h;          /* GL_TEXTURE_2D: texture size (>= W, H) */
    int cur_tw, cur_th;        /* GL_TEXTURE_2D: cursor texture size */
    uint8_t *fb;
    size_t fbsize;
    g4_decoder dec;
    int fence;
    int gl_tried, got_frame;   /* screen is only taken over once a frame arrives */
    int render;                /* 0 not yet, 1 OpenGL, 2 direct framebuffer (fallback) */
    uint8_t *raw_base; size_t raw_rowbytes;
    int raw_bpp;               /* the screen's bytes per pixel (may differ from ours) */
    int oc_x, oc_y, oc_w, oc_h; /* where the cursor was last painted (direct mode) */
    uint8_t *cur_px;           /* cursor image, A,R,G,B premultiplied */

    int cur_x, cur_y, cur_vis, cur_w, cur_h, cur_hx, cur_hy;

    uint8_t *msg; size_t msg_cap;

    /* stats */
    double stat_t0;
    unsigned stat_frames, stat_draws;
    double stat_bytes, stat_decode_ms;
    double stat_wait_ms, stat_upload_ms, stat_flush_ms, stat_upload_kb;
    /* whole-session totals (performance stats) */
    double tot_secs, tot_frames, tot_draws, tot_bytes, tot_decode_ms;
    double tot_wait_ms, tot_upload_ms, tot_flush_ms, tot_upload_kb;

    /* liveness: once the other Mac has sent a PING it pings every second;
       if it goes quiet (cable pulled, Mac asleep or crashed) give the
       screen back instead of freezing on the last picture */
    double last_rx;
    int got_ping;
    /* update from the other Mac, being received */
    uint8_t *upd; uint32_t upd_size, upd_got; uint8_t upd_hash[64]; char upd_version[32];

    /* hardware cursor (app): moving the pointer is one call, no redraw and
       no wait for the display refresh, so frames never queue behind it */
    int hw, hw_shown;
    int host_sleeping;         /* the other Mac said it's going to sleep */

    /* keyboard and mouse to the other Mac (when it asks: G4_MSG_INPUT_ON) */
    uint8_t ikey[G4_TAG_BYTES];      /* signs them; from the pairing key, per connection */
    volatile int input_on;           /* the other Mac wants them */
    volatile int input_stop;         /* the session is ending: input thread, finish */
    int input_thread_up;
    pthread_t input_thread;
    uint32_t input_seq;
    volatile double local_move_ms;   /* this Mac's mouse last moved (don't warp it then) */
    /* sound from the other Mac */
    struct g4_audio *audio;
    float own_brightness;      /* this screen's brightness before the other Mac set it (<0: untouched) */
    /* diagnostics (G4_MSG_DIAG): the other Mac reads our log while it's on */
    int diag;
    long log_off;              /* how much of the log file it has */
    double last_logfwd;
    unsigned snd_packets, snd_dry, snd_dropped;   /* sound counters at the last report */
} session;

static void diag_msg(session *s, const uint8_t *p, uint32_t len);
static void draw(session *s);
static void raw_draw(session *s);

static int  update_offer(session *s, const uint8_t *p, uint32_t len);
static void input_set(session *s, int on);
static void audio_packet(session *s, const uint8_t *p, uint32_t len);
static void brightness_msg(session *s, const uint8_t *p, uint32_t len);
static void set_brightness(CGDirectDisplayID d, float v);
static void update_data(session *s, const uint8_t *p, uint32_t len);

/* Call fn for each run of consecutive changed bands (rows y0..y1). Only the
   bands that changed are uploaded: a menu-bar clock and a line of typing at
   the bottom no longer mean re-sending the whole screen in between. */
typedef void (*band_fn)(session *s, int y0, int y1);
static void for_each_dirty_run(session *s, band_fn fn)
{
    const g4_decoder *d = &s->dec;
    int b = 0;
    while (b < d->nbands) {
        int b0;
        if (!d->dirty_bands[b]) { b++; continue; }
        b0 = b;
        while (b < d->nbands && d->dirty_bands[b]) b++;
        {
            int y0 = b0 * G4_DIRTY_BAND, y1 = b * G4_DIRTY_BAND;
            if (y1 > s->H) y1 = s->H;
            fn(s, y0, y1);
        }
    }
}

static void hw_cursor_sync(session *s)
{
    int want = s->render && s->cur_vis && s->cur_w > 0;
    if (want) {
        /* the mouse here is driving it: the other Mac's echo of where it is
           arrives a moment late, so moving it there would make it jitter */
        if (!s->input_on || now_ms() - s->local_move_ms > 300)
            CGDisplayMoveCursorToPoint(s->display, CGPointMake((float)s->cur_x, (float)s->cur_y));
        if (!s->hw_shown) { CGDisplayShowCursor(s->display); s->hw_shown = 1; }
    } else if (s->hw_shown) {
        CGDisplayHideCursor(s->display);
        s->hw_shown = 0;
    }
}

static void mark_rows(session *s, int y, int h)
{
    int b;
    if (y < 0) { h += y; y = 0; }
    if (y + h > s->H) h = s->H - y;
    for (b = y / G4_DIRTY_BAND; h > 0 && b * G4_DIRTY_BAND < y + h; b++) s->dec.dirty_bands[b] = 1;
}

/* Captured, the screen's colour depth may be changed; it's restored when
   the display is released. A G3's GPU (8-16 MB) is much happier drawing a
   16-bit picture on a 16-bit screen. Returns the screen's bits per pixel. */
static int match_display_depth(session *s)
{
    CGDirectDisplayID d = s->display;
    int bpp = (int)CGDisplayBitsPerPixel(d);
    if (bpp != s->depth) {
        boolean_t exact = 0;
        CFDictionaryRef mode = CGDisplayBestModeForParameters(d, (size_t)(s->depth == 16 ? 16 : 32),
                                                              (size_t)s->W, (size_t)s->H, &exact);
        if (mode && exact && CGDisplaySwitchToMode(d, mode) == kCGErrorSuccess) {
            bpp = (int)CGDisplayBitsPerPixel(d);
            fprintf(stderr, "screen switched to %d bits per pixel for this session\n", bpp);
        }
    }
    return bpp;
}

static int pow2_at_least(int n)
{
    int p = 1;
    while (p < n) p <<= 1;
    return p;
}

/* texture coordinate for pixel (x, y) of a texture tw x th: pixels for
   rectangle textures, 0..1 for GL_TEXTURE_2D */
static void texc(const session *s, int x, int y, int tw, int th)
{
    if (s->target == GL_TEXTURE_2D) glTexCoord2f((float)x / (float)tw, (float)y / (float)th);
    else glTexCoord2i(x, y);
}

static int gl_setup(session *s, int allow_soft)
{
    CGLPixelFormatAttribute attrs[] = {
        kCGLPFAFullScreen,
        kCGLPFADisplayMask, (CGLPixelFormatAttribute)CGDisplayIDToOpenGLDisplayMask(s->display),
        kCGLPFADoubleBuffer,
        kCGLPFAAccelerated,
        kCGLPFANoRecovery,
        kCGLPFAColorSize, (CGLPixelFormatAttribute)24,
        (CGLPixelFormatAttribute)0
    };
    CGLPixelFormatObj pf = NULL;
    GLint npf = 0, one = 1;

    if (CGDisplayCapture(s->display) != kCGErrorSuccess) { fprintf(stderr, "cannot capture display\n"); return -1; }
    CGDisplayHideCursor(s->display);
    if (mach.gen == 3 && match_display_depth(s) == 16)
        attrs[7] = (CGLPixelFormatAttribute)16;     /* kCGLPFAColorSize value: match the screen */

    if (CGLChoosePixelFormat(attrs, &pf, &npf) != kCGLNoError || !pf) {
        if (!allow_soft) { fprintf(stderr, "no accelerated OpenGL renderer\n"); return -1; }
        /* no accelerated GPU (e.g. an emulated Mac in UTM/QEMU): fall back to
           Apple's software renderer — slow, but enough to see that it works */
        CGLPixelFormatAttribute soft[] = {
            kCGLPFAFullScreen,
            kCGLPFADisplayMask, (CGLPixelFormatAttribute)CGDisplayIDToOpenGLDisplayMask(s->display),
            kCGLPFADoubleBuffer,
            kCGLPFAColorSize, attrs[7],
            (CGLPixelFormatAttribute)0
        };
        pf = NULL;
        if (CGLChoosePixelFormat(soft, &pf, &npf) != kCGLNoError || !pf) {
            fprintf(stderr, "no OpenGL full-screen renderer on this Mac; try ./g4display -t (test mode)\n");
            return -1;
        }
        fprintf(stderr, "no accelerated OpenGL: using the software renderer (slow)\n");
    }
    if (CGLCreateContext(pf, NULL, &s->ctx) != kCGLNoError) { CGLDestroyPixelFormat(pf); return -1; }
    CGLDestroyPixelFormat(pf);
    CGLSetCurrentContext(s->ctx);
    if (CGLSetFullScreen(s->ctx) != kCGLNoError) { fprintf(stderr, "cannot go full screen\n"); return -1; }
    CGLSetParameter(s->ctx, kCGLCPSwapInterval, &one);   /* sync to refresh: no tearing */

    glViewport(0, 0, s->W, s->H);
    glMatrixMode(GL_PROJECTION); glLoadIdentity();
    glOrtho(0, s->W, s->H, 0, -1, 1);                     /* y down, 1 unit = 1 pixel */
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glDisable(GL_DEPTH_TEST); glDisable(GL_DITHER); glDisable(GL_LIGHTING);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glClearColor(0, 0, 0, 1);

    s->fence = has_ext("GL_APPLE_fence");
    if (opt_verbose)
        fprintf(stderr, "GL: %s / %s, fence=%d\n", glGetString(GL_RENDERER), glGetString(GL_VERSION), s->fence);

    /* The screen is one texture. Rectangle textures (Radeon and newer)
       take the framebuffer as it is, straight from our memory. Older GPUs
       such as the Rage 128 (G3 iMacs and iBooks) only do power-of-two
       sizes: use the next one up (1024x1024 for 1024x768) and copy the
       changed rows into it. */
    s->fmt_type = s->depth == 16 ? GL_UNSIGNED_SHORT_1_5_5_5_REV : GL_UNSIGNED_INT_8_8_8_8_REV;
    if (has_ext("GL_EXT_texture_rectangle") || has_ext("GL_ARB_texture_rectangle") ||
        has_ext("GL_NV_texture_rectangle")) {
        GLint maxrect = 0;
        s->target = GL_TEXTURE_RECTANGLE_EXT;
        glGetIntegerv(GL_MAX_RECTANGLE_TEXTURE_SIZE_EXT, &maxrect);
        if (maxrect < s->W || maxrect < s->H) {
            fprintf(stderr, "screen %dx%d is larger than the GPU's textures (%d)\n", s->W, s->H, (int)maxrect);
            return -1;
        }
    } else {
        GLint max2d = 0;
        s->target = GL_TEXTURE_2D;
        s->tex_w = pow2_at_least(s->W); s->tex_h = pow2_at_least(s->H);
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max2d);
        if (max2d < s->tex_w || max2d < s->tex_h) {
            fprintf(stderr, "screen %dx%d needs a %dx%d texture; this GPU's limit is %d\n",
                    s->W, s->H, s->tex_w, s->tex_h, (int)max2d);
            return -1;
        }
        if (opt_verbose) fprintf(stderr, "no rectangle textures: using a %dx%d texture\n", s->tex_w, s->tex_h);
    }
    glEnable(s->target);
    glGenTextures(1, &s->fbtex);
    glBindTexture(s->target, s->fbtex);
    glTexParameteri(s->target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(s->target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(s->target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(s->target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    while (glGetError() != GL_NO_ERROR) {}
    if (s->target == GL_TEXTURE_RECTANGLE_EXT) {
        /* backed directly by our memory (zero-copy uploads) */
        if (has_ext("GL_APPLE_texture_range"))
            glTextureRangeAPPLE(GL_TEXTURE_RECTANGLE_EXT, (GLsizei)s->fbsize, s->fb);
        /* CACHED, not SHARED: the texture is redrawn on every cursor move, and
           SHARED would make the GPU re-read it from system memory each time */
        glTexParameteri(GL_TEXTURE_RECTANGLE_EXT, GL_TEXTURE_STORAGE_HINT_APPLE, GL_STORAGE_CACHED_APPLE);
        glPixelStorei(GL_UNPACK_CLIENT_STORAGE_APPLE, GL_TRUE);
        glTexImage2D(GL_TEXTURE_RECTANGLE_EXT, 0, s->depth == 16 ? GL_RGB5_A1 : GL_RGBA,
                     s->W, s->H, 0, GL_BGRA, s->fmt_type, s->fb);
    } else {
        /* the texture is bigger than the screen: GL keeps its own copy */
        glPixelStorei(GL_UNPACK_CLIENT_STORAGE_APPLE, GL_FALSE);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)(s->dec.stride / s->bpp));
        glTexImage2D(GL_TEXTURE_2D, 0, s->depth == 16 ? GL_RGB5_A1 : GL_RGBA,
                     s->tex_w, s->tex_h, 0, GL_BGRA, s->fmt_type, NULL);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, s->W, s->H, GL_BGRA, s->fmt_type, s->fb);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    }
    if (glGetError() != GL_NO_ERROR) {
        fprintf(stderr, "GPU refused the %dx%d screen texture\n",
                s->target == GL_TEXTURE_2D ? s->tex_w : s->W, s->target == GL_TEXTURE_2D ? s->tex_h : s->H);
        return -1;
    }

    /* small ordinary texture for the cursor */
    glPixelStorei(GL_UNPACK_CLIENT_STORAGE_APPLE, GL_FALSE);
    glGenTextures(1, &s->curtex);
    glBindTexture(s->target, s->curtex);
    glTexParameteri(s->target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(s->target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(s->target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(s->target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    s->cur_tw = s->cur_th = 0;
    glPixelStorei(GL_UNPACK_CLIENT_STORAGE_APPLE, s->target == GL_TEXTURE_RECTANGLE_EXT ? GL_TRUE : GL_FALSE);
    return 0;
}

static void gl_teardown(session *s)
{
    if (s->ctx) {
        glDeleteTextures(1, &s->fbtex);
        glDeleteTextures(1, &s->curtex);
        CGLSetCurrentContext(NULL);
        CGLClearDrawable(s->ctx);
        CGLDestroyContext(s->ctx);
        s->ctx = NULL;
    }
    if (!s->hw_shown) CGDisplayShowCursor(s->display);   /* balance the hide at setup */
    s->hw_shown = 0;
    CGReleaseAllDisplays();
}

/* GPU may still be reading the framebuffer memory: wait before overwriting it */
static void wait_fb_idle(session *s)
{
    double t0 = now_ms();
    if (s->target == GL_TEXTURE_2D) return;      /* GL has its own copy */
    if (s->fence) glFinishObjectAPPLE(GL_TEXTURE, s->fbtex);
    else glFinish();
    s->stat_wait_ms += now_ms() - t0;
}

static void upload_rows(session *s, int y0, int y1)
{
    if (s->target == GL_TEXTURE_2D) glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)(s->dec.stride / s->bpp));
    glTexSubImage2D(s->target, 0, 0, y0, s->W, y1 - y0, GL_BGRA, s->fmt_type,
                    s->fb + (size_t)y0 * s->dec.stride);
    if (s->target == GL_TEXTURE_2D) glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    s->stat_upload_kb += (double)(y1 - y0) * s->dec.stride / 1024.0;
}

static void draw(session *s)
{
    double t0 = now_ms(), t1;
    glBindTexture(s->target, s->fbtex);
    if (s->dec.dirty_y1 > s->dec.dirty_y0) {
        glPixelStorei(GL_UNPACK_CLIENT_STORAGE_APPLE, s->target == GL_TEXTURE_RECTANGLE_EXT ? GL_TRUE : GL_FALSE);
        for_each_dirty_run(s, upload_rows);
        g4dec_reset_dirty(&s->dec);
    }
    glDisable(GL_BLEND);
    glBegin(GL_QUADS);
    texc(s, 0, 0, s->tex_w, s->tex_h);         glVertex2i(0, 0);
    texc(s, s->W, 0, s->tex_w, s->tex_h);      glVertex2i(s->W, 0);
    texc(s, s->W, s->H, s->tex_w, s->tex_h);   glVertex2i(s->W, s->H);
    texc(s, 0, s->H, s->tex_w, s->tex_h);      glVertex2i(0, s->H);
    glEnd();

    if (!s->hw && s->cur_vis && s->cur_w > 0) {
        int x = s->cur_x - s->cur_hx, y = s->cur_y - s->cur_hy;
        glBindTexture(s->target, s->curtex);
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);         /* premultiplied */
        glBegin(GL_QUADS);
        texc(s, 0, 0, s->cur_tw, s->cur_th);               glVertex2i(x, y);
        texc(s, s->cur_w, 0, s->cur_tw, s->cur_th);        glVertex2i(x + s->cur_w, y);
        texc(s, s->cur_w, s->cur_h, s->cur_tw, s->cur_th); glVertex2i(x + s->cur_w, y + s->cur_h);
        texc(s, 0, s->cur_h, s->cur_tw, s->cur_th);        glVertex2i(x, y + s->cur_h);
        glEnd();
    }
    t1 = now_ms();
    s->stat_upload_ms += t1 - t0;
    CGLFlushDrawable(s->ctx);          /* may wait for the display's refresh */
    s->stat_flush_ms += now_ms() - t1;
    s->stat_draws++;
}

static void upload_cursor(session *s)
{
    if (!s->cur_px || s->cur_w <= 0) return;
    glBindTexture(s->target, s->curtex);
    glPixelStorei(GL_UNPACK_CLIENT_STORAGE_APPLE, GL_FALSE);
    if (s->target == GL_TEXTURE_2D) {
        int tw = pow2_at_least(s->cur_w), th = pow2_at_least(s->cur_h);
        if (tw != s->cur_tw || th != s->cur_th) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tw, th, 0, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, NULL);
            s->cur_tw = tw; s->cur_th = th;
        }
        /* clear the unused part so it blends as transparent */
        {
            uint8_t *z = (uint8_t *)calloc((size_t)tw * th, 4);
            if (z) {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tw, th, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, z);
                free(z);
            }
        }
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)s->cur_w, (GLsizei)s->cur_h,
                        GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, s->cur_px);
        return;
    }
    glTexImage2D(GL_TEXTURE_RECTANGLE_EXT, 0, GL_RGBA, (GLsizei)s->cur_w, (GLsizei)s->cur_h, 0,
                 GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, s->cur_px);
    glPixelStorei(GL_UNPACK_CLIENT_STORAGE_APPLE, GL_TRUE);
}

/* ---- fallback renderer: no usable OpenGL (e.g. an emulated Mac), so write
   straight into the captured display's framebuffer. The wire formats are
   the framebuffer formats (big-endian xRGB8888 / x1555), so rows are memcpy'd. */
/* Copy into video memory. The system memcpy uses dcbz, which on uncached
   video memory traps on every cache line (very slow on real hardware), so
   use plain 8-byte floating-point loads/stores, which copy bits exactly. */
static void vram_copy(uint8_t *dst, const uint8_t *src, size_t n)
{
    if ((((unsigned long)dst | (unsigned long)src) & 7) == 0) {
        double *d = (double *)dst;
        const double *p = (const double *)src;
        size_t k = n >> 3, i = 0;
        for (; i + 4 <= k; i += 4) {
            double a = p[i], b = p[i + 1], c = p[i + 2], e = p[i + 3];
            d[i] = a; d[i + 1] = b; d[i + 2] = c; d[i + 3] = e;
        }
        for (; i < k; i++) d[i] = p[i];
        dst += k << 3; src += k << 3; n &= 7;
    } else if ((((unsigned long)dst | (unsigned long)src) & 3) == 0) {
        uint32_t *d = (uint32_t *)dst;
        const uint32_t *p = (const uint32_t *)src;
        size_t k = n >> 2, i;
        for (i = 0; i < k; i++) d[i] = p[i];
        dst += k << 2; src += k << 2; n &= 3;
    }
    while (n--) *dst++ = *src++;
}

static int raw_setup(session *s)
{
    CGDirectDisplayID d = s->display;
    if (CGDisplayCapture(d) != kCGErrorSuccess) return -1;
    CGDisplayHideCursor(d);
    {
        int bpp = match_display_depth(s);
        s->raw_bpp = bpp / 8;
    }
    s->raw_base = (uint8_t *)CGDisplayBaseAddress(d);
    s->raw_rowbytes = CGDisplayBytesPerRow(d);
    /* 16- and 32-bit screens both work: a different depth is converted */
    if (!s->raw_base || (s->raw_bpp != 2 && s->raw_bpp != 4) ||
        (int)CGDisplayPixelsWide(d) != s->W || (int)CGDisplayPixelsHigh(d) != s->H) {
        fprintf(stderr, "direct framebuffer not usable (%dx%d, %d bits per pixel)\n",
                (int)CGDisplayPixelsWide(d), (int)CGDisplayPixelsHigh(d), (int)CGDisplayBitsPerPixel(d));
        s->raw_base = NULL;
        return -1;
    }
    if (s->raw_bpp != s->bpp)
        fprintf(stderr, "converting %d-bit pictures for the %d-bit screen\n", s->depth, s->raw_bpp * 8);
    s->oc_w = 0;
    s->dec.dirty_y0 = 0; s->dec.dirty_y1 = s->H;    /* paint everything once */
    mark_rows(s, 0, s->H);
    fprintf(stderr, "drawing directly to the framebuffer (no suitable OpenGL)\n");
    return 0;
}

/* one row from our format to the screen's when they differ, through a
   small buffer so video memory gets whole 8-byte writes */
static void raw_convert_row(session *s, uint8_t *dst, const uint8_t *src)
{
    double bufd[128];                        /* 256 pixels at 32-bit, 512 at 16-bit; */
    uint8_t *buf = (uint8_t *)bufd;          /* 8-byte aligned for vram_copy */
    int x = 0, n, i;
    while (x < s->W) {
        n = s->W - x;
        if (s->raw_bpp == 4) {                         /* x1555 -> xRGB8888 (big-endian bytes) */
            if (n > 256) n = 256;
            for (i = 0; i < n; i++) {
                unsigned v = ((unsigned)src[2 * (x + i)] << 8) | src[2 * (x + i) + 1];
                unsigned r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
                buf[4 * i] = 0xFF;
                buf[4 * i + 1] = (uint8_t)(r << 3 | r >> 2);
                buf[4 * i + 2] = (uint8_t)(g << 3 | g >> 2);
                buf[4 * i + 3] = (uint8_t)(b << 3 | b >> 2);
            }
            vram_copy(dst + (size_t)x * 4, buf, (size_t)n * 4);
        } else {                                       /* xRGB8888 -> x1555 */
            if (n > 512) n = 512;
            for (i = 0; i < n; i++) {
                const uint8_t *p = src + 4 * (x + i);
                unsigned v = 0x8000u | ((unsigned)(p[1] >> 3) << 10) | ((unsigned)(p[2] >> 3) << 5) | (p[3] >> 3);
                buf[2 * i] = (uint8_t)(v >> 8);
                buf[2 * i + 1] = (uint8_t)v;
            }
            vram_copy(dst + (size_t)x * 2, buf, (size_t)n * 2);
        }
        x += n;
    }
}

static void raw_copy_rows(session *s, int y0, int y1)
{
    size_t rowb = (size_t)s->W * s->bpp;
    int y;
    for (y = y0; y < y1; y++) {
        uint8_t *dst = s->raw_base + (size_t)y * s->raw_rowbytes;
        const uint8_t *src = s->fb + (size_t)y * s->dec.stride;
        if (s->raw_bpp == s->bpp) vram_copy(dst, src, rowb);
        else raw_convert_row(s, dst, src);
    }
    s->stat_upload_kb += (double)(y1 - y0) * rowb / 1024.0;
}

static void raw_draw(session *s)
{
    int nx = s->cur_x - s->cur_hx, ny = s->cur_y - s->cur_hy;
    int show = !s->hw && s->cur_vis && s->cur_px && s->cur_w > 0;
    double t0 = now_ms();

    /* rows under the old and new cursor are refreshed from the clean frame */
    if (s->oc_w) mark_rows(s, s->oc_y, s->oc_h);
    if (show) mark_rows(s, ny, s->cur_h);
    for_each_dirty_run(s, raw_copy_rows);
    g4dec_reset_dirty(&s->dec);
    s->oc_w = 0;

    if (show) {
        int cx, cy;
        for (cy = 0; cy < s->cur_h; cy++) {
            int sy = ny + cy;
            if (sy < 0 || sy >= s->H) continue;
            for (cx = 0; cx < s->cur_w; cx++) {
                int sx = nx + cx;
                const uint8_t *src = s->cur_px + ((size_t)cy * s->cur_w + cx) * 4;
                unsigned a = src[0];
                if (sx < 0 || sx >= s->W || a == 0) continue;
                if (s->raw_bpp == 4) {
                    uint8_t *d = s->raw_base + (size_t)sy * s->raw_rowbytes + (size_t)sx * 4;
                    d[1] = (uint8_t)(src[1] + d[1] * (255 - a) / 255);
                    d[2] = (uint8_t)(src[2] + d[2] * (255 - a) / 255);
                    d[3] = (uint8_t)(src[3] + d[3] * (255 - a) / 255);
                } else if (a >= 128) {
                    uint8_t *d = s->raw_base + (size_t)sy * s->raw_rowbytes + (size_t)sx * 2;
                    unsigned v = 0x8000u | ((unsigned)(src[1] >> 3) << 10) | ((unsigned)(src[2] >> 3) << 5) | (src[3] >> 3);
                    d[0] = (uint8_t)(v >> 8); d[1] = (uint8_t)v;
                }
            }
        }
        s->oc_x = nx; s->oc_y = ny; s->oc_w = s->cur_w; s->oc_h = s->cur_h;
    }
    s->stat_upload_ms += now_ms() - t0;
    s->stat_draws++;
}

static void set_cursor_shape(session *s, const uint8_t *p, size_t len)
{
    unsigned w, h;
    if (len < 8) return;
    w = g4_get16(p); h = g4_get16(p + 2);
    if (w == 0 || h == 0 || w > 256 || h > 256 || len < 8 + (size_t)w * h * 4) return;
    s->cur_w = (int)w; s->cur_h = (int)h;
    s->cur_hx = (int)g4_get16(p + 4); s->cur_hy = (int)g4_get16(p + 6);
    {
        uint8_t *np = (uint8_t *)realloc(s->cur_px, (size_t)w * h * 4);
        if (!np) { s->cur_w = 0; return; }
        memcpy(np, p + 8, (size_t)w * h * 4);
        s->cur_px = np;
    }
    if (s->render == 1) upload_cursor(s);
}

/* ---- test mode: write the decoded framebuffer as a PNG (ImageIO, 10.4+) ---- */
static const char *snapshot_path(void)
{
    static char path[1024];
    const char *home = getenv("HOME");
    snprintf(path, sizeof path, "%s/Desktop/ppcdisplay-test.png", home ? home : "/tmp");
    return path;
}

static void save_snapshot(session *s)
{
    const char *path = snapshot_path();
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, s->fb, s->fbsize, NULL);
    /* wire formats are big-endian xRGB 8888 / x1555, i.e. "skip first" */
    CGImageRef img = CGImageCreate((size_t)s->W, (size_t)s->H,
                                   s->depth == 16 ? 5 : 8, s->depth == 16 ? 16 : 32,
                                   s->dec.stride, cs, kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrderDefault,
                                   dp, NULL, false, kCGRenderingIntentDefault);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, (CFIndex)strlen(path), false);
    CGImageDestinationRef dst = url ? CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL) : NULL;
    if (img && dst) {
        CGImageDestinationAddImage(dst, img, NULL);
        if (CGImageDestinationFinalize(dst)) fprintf(stderr, "snapshot saved: %s\n", path);
    }
    if (dst) CFRelease(dst);
    if (url) CFRelease(url);
    if (img) CGImageRelease(img);
    CGDataProviderRelease(dp);
    CGColorSpaceRelease(cs);
}

/* read and handle exactly one message. returns 0, or -1 on disconnect/error */
static int handle_message(session *s, int *need_draw, uint32_t *frame_to_ack)
{
    uint8_t hdr[G4_HDR_SIZE];
    uint32_t len;
    int type;

    if (read_full(s->fd, hdr, sizeof hdr)) return -1;
    type = hdr[0];
    len = g4_get32(hdr + 4);
    if (len > G4_MAX_PAYLOAD) { fprintf(stderr, "oversized message\n"); return -1; }
    if (len > s->msg_cap) {
        uint8_t *nb = (uint8_t *)realloc(s->msg, len);
        if (!nb) return -1;
        s->msg = nb; s->msg_cap = len;
    }
    if (len && read_full(s->fd, s->msg, len)) return -1;
    s->stat_bytes += len + G4_HDR_SIZE;
    s->last_rx = now_ms();

    switch (type) {
    case G4_MSG_FRAME: {
        double t0 = now_ms();
        uint32_t fid = 0;
        int rc;
        if (s->render == 1) wait_fb_idle(s);
        s->got_frame = 1;
        rc = g4dec_frame(&s->dec, s->msg, len, &fid);
        if (rc) { fprintf(stderr, "bad frame (%d)\n", rc); return -1; }
        s->stat_decode_ms += now_ms() - t0;
        s->stat_frames++;
        *frame_to_ack = fid;
        *need_draw = 1;
        break;
    }
    case G4_MSG_CURSOR_POS:
        if (len >= 5) {
            int x = (int16_t)g4_get16(s->msg), y = (int16_t)g4_get16(s->msg + 2), v = s->msg[4];
            if (x != s->cur_x || y != s->cur_y || v != s->cur_vis) {
                s->cur_x = x; s->cur_y = y; s->cur_vis = v;
                if (s->hw) hw_cursor_sync(s);      /* no redraw needed */
                else *need_draw = 1;
            }
        }
        break;
    case G4_MSG_CURSOR_SHAPE:
        set_cursor_shape(s, s->msg, len);
        if (s->hw) {
            if (s->cur_w > 0) cursor_hook(s->cur_px, s->cur_w, s->cur_h, s->cur_hx, s->cur_hy);
            hw_cursor_sync(s);
        } else *need_draw = 1;
        break;
    case G4_MSG_UPDATE_OFFER:
        if (update_offer(s, s->msg, len)) return -1;
        break;
    case G4_MSG_UPDATE_DATA:
        update_data(s, s->msg, len);
        break;
    case G4_MSG_BRIGHTNESS:
        brightness_msg(s, s->msg, len);
        break;
    case G4_MSG_INPUT_ON:
        if (len >= 1) input_set(s, s->msg[0] != 0);
        break;
    case G4_MSG_AUDIO:
        audio_packet(s, s->msg, len);
        break;
    case G4_MSG_SLEEP:
        s->host_sleeping = 1;
        return -1;                  /* end the session; see sleep_with_host() */
    case G4_MSG_DIAG:
        diag_msg(s, s->msg, len);
        break;
    case G4_MSG_PING:
        s->got_ping = 1;
        if (len >= 4 && send_u32_msg(s->fd, G4_MSG_PONG, g4_get32(s->msg))) return -1;
        break;
    default:
        break;   /* unknown: ignore (payload already consumed) */
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* diagnostics, for troubleshooting from the other Mac (G4_MSG_DIAG)   */

/* Send the log lines the other Mac doesn't have yet (whole lines only).
   backlog: just switched on, so start with the last few KB for context. */
static void log_forward(session *s, int backlog)
{
    uint8_t m[G4_HDR_SIZE + G4_LOG_MAX];
    char *buf = (char *)m + G4_HDR_SIZE;
    FILE *f;
    long end, want;
    size_t n, start = 0, use;

    if (!log_path[0]) return;
    fflush(stderr);
    f = fopen(log_path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    end = ftell(f);
    if (backlog) s->log_off = end > 8192 ? end - 8192 : 0;
    if (end < s->log_off) s->log_off = 0;            /* the log was started again */
    want = end - s->log_off;
    if (want > G4_LOG_MAX) want = G4_LOG_MAX;
    if (want <= 0 || fseek(f, s->log_off, SEEK_SET)) { fclose(f); return; }
    n = fread(buf, 1, (size_t)want, f);
    fclose(f);
    if (backlog && s->log_off > 0) {                 /* skip the partial first line */
        while (start < n && buf[start] != '\n') start++;
        if (start < n) start++;
    }
    use = n;
    while (use > start && buf[use - 1] != '\n') use--;   /* whole lines only */
    if (use == start && n == (size_t)G4_LOG_MAX) use = n;  /* one huge line: send it anyway */
    s->log_off += (long)use;
    if (use <= start) return;
    if (start) memmove(buf, buf + start, use - start);
    g4_put_header(m, G4_MSG_LOG, (uint32_t)(use - start));
    write_full(s->fd, m, G4_HDR_SIZE + (use - start));
}

/* what we hold, every step-th pixel, so the other Mac can compare it with
   what it believes we hold */
static void diag_snapshot(session *s, uint32_t id, int step)
{
    int w, h, x, y, bpp = s->bpp;
    size_t n;
    uint8_t *m, *d;
    if (step < 1) step = 1;
    while (step < 16 && (size_t)(s->W / step) * (size_t)(s->H / step) * (size_t)bpp > (3u << 20)) step *= 2;
    w = s->W / step; h = s->H / step;
    n = G4_SNAPSHOT_HDR + (size_t)w * h * bpp;
    m = (uint8_t *)malloc(G4_HDR_SIZE + n);
    if (!m) { fprintf(stderr, "diagnostics: no memory for a snapshot\n"); return; }
    g4_put_header(m, G4_MSG_SNAPSHOT, (uint32_t)n);
    g4_put32(m + G4_HDR_SIZE, id);
    g4_put16(m + G4_HDR_SIZE + 4, (uint32_t)w);
    g4_put16(m + G4_HDR_SIZE + 6, (uint32_t)h);
    m[G4_HDR_SIZE + 8] = (uint8_t)step;
    m[G4_HDR_SIZE + 9] = (uint8_t)bpp;
    m[G4_HDR_SIZE + 10] = m[G4_HDR_SIZE + 11] = 0;
    d = m + G4_HDR_SIZE + G4_SNAPSHOT_HDR;
    for (y = 0; y < h; y++) {
        const uint8_t *row = s->fb + (size_t)y * step * s->W * bpp;
        if (step == 1) { memcpy(d, row, (size_t)w * bpp); d += (size_t)w * bpp; continue; }
        for (x = 0; x < w; x++, d += bpp) memcpy(d, row + (size_t)x * step * bpp, (size_t)bpp);
    }
    write_full(s->fd, m, G4_HDR_SIZE + n);
    free(m);
}

/* test pictures for the benchmark, BGRA like a screen capture */
static uint32_t bench_rand(uint32_t *st) { *st = *st * 1664525u + 1013904223u; return *st >> 8; }

static void bench_fill(uint8_t *img, int W, int H, int kind, int frame)
{
    int x, y;
    uint32_t r = 12345u + (uint32_t)frame * 7919u;
    if (kind == 0) {                       /* text: dark words on white lines */
        for (y = 0; y < H; y++) {
            uint8_t *p = img + (size_t)y * W * 4;
            int ly = y % 18, inline_ = ly >= 4 && ly < 15;
            for (x = 0; x < W; x++, p += 4) {
                int word = ((x / 7) * 13 + (y / 18) * 7) % 11 < 8;
                int dark = inline_ && word && (bench_rand(&r) & 3) == 0;
                p[0] = p[1] = p[2] = dark ? 20 : 255; p[3] = 255;
            }
        }
    } else if (kind == 1) {                /* photo: smooth colour with a little grain */
        for (y = 0; y < H; y++) {
            uint8_t *p = img + (size_t)y * W * 4;
            for (x = 0; x < W; x++, p += 4) {
                int g = (int)(bench_rand(&r) & 7);
                p[0] = (uint8_t)((x * 255 / W + g) & 255);
                p[1] = (uint8_t)((y * 255 / H + g) & 255);
                p[2] = (uint8_t)(((x + y) * 127 / (W + H) + 64 + g) & 255);
                p[3] = 255;
            }
        }
    } else {                               /* video: a moving 854x480 picture on grey */
        int vw = W < 854 ? W : 854, vh = H < 480 ? H : 480;
        int x0 = (W - vw) / 2, y0 = (H - vh) / 2;
        if (frame == 0) for (y = 0; y < H; y++) memset(img + (size_t)y * W * 4, 128, (size_t)W * 4);
        for (y = 0; y < vh; y++) {
            uint8_t *p = img + ((size_t)(y + y0) * W + x0) * 4;
            for (x = 0; x < vw; x++, p += 4) {
                int g = (int)(bench_rand(&r) & 31);
                p[0] = (uint8_t)(((x + frame * 9) & 255) ^ g);
                p[1] = (uint8_t)(((y + frame * 5) & 255) ^ g);
                p[2] = (uint8_t)((((x + y) / 2 + frame * 3) & 255) ^ g);
                p[3] = 255;
            }
        }
    }
}

/* How fast this Mac decodes and draws, without the network: test pictures
   are made and encoded here, then decoded (timed) into a scratch copy of
   the screen; drawing is timed by redrawing the whole screen. Blocks the
   session for a few seconds (the other Mac expects that). */
static void diag_bench(session *s)
{
    int W = s->W, H = s->H, kind, i, mode;
    g4_encoder *e = g4enc_create(W, H, s->depth);
    uint8_t *img = (uint8_t *)malloc((size_t)W * H * 4);
    uint8_t *fb2 = (uint8_t *)malloc(s->fbsize);
    g4_decoder d;
    const uint8_t *out;
    size_t sz;
    uint32_t fid = 0;
    double t0, ms;
    static const char *names[] = { "text", "photo" };

    memset(&d, 0, sizeof d);
    if (!e || !img || !fb2 || g4dec_init(&d, fb2, W, H, s->depth)) {
        fprintf(stderr, "benchmark: not enough memory\n");
        if (e) g4enc_destroy(e);
        free(img); free(fb2);
        return;
    }
    fprintf(stderr, "benchmark: %dx%d, %d-bit, AltiVec %s\n", W, H, s->depth,
            g4_yuv_simd_available() && mach.altivec ? "on" : "off");
    g4enc_set_palette(e, 1);
    /* whole screens of text and of photo, sent as a new connection would */
    for (kind = 0; kind < 2; kind++) {
        g4_enc_stats fst;
        bench_fill(img, W, H, kind, 0);
        g4enc_ingest_bgra(e, img, (size_t)W * 4);
        g4enc_force_full(e);
        sz = g4enc_encode(e, ++fid, &out, &fst);
        if (!sz) continue;
        t0 = now_ms();
        for (i = 0; i < 3; i++) g4dec_frame(&d, out + G4_HDR_SIZE, sz - G4_HDR_SIZE, &fid);
        ms = (now_ms() - t0) / 3;
        fprintf(stderr, "benchmark: full screen of %s: %.0f KB, decode %.1f ms\n", names[kind], sz / 1024.0, ms);
    }
    /* video: 4:2:2 at full and at half resolution (32-bit only) */
    for (mode = 0; s->depth == 32 && mode < 2; mode++) {
        double total = 0, bytes = 0;
        int nvid = 0;
        g4enc_set_yuv(e, 1);
        g4enc_set_yuv_half(e, mode);
        for (i = 0; i < 24; i++) {
            g4_enc_stats st;
            memset(&st, 0, sizeof st);
            bench_fill(img, W, H, 2, i);
            g4enc_set_time(e, (uint32_t)(1000 + i * 33));
            g4enc_ingest_bgra(e, img, (size_t)W * 4);
            sz = g4enc_encode(e, ++fid, &out, &st);
            if (!sz) continue;
            t0 = now_ms();
            g4dec_frame(&d, out + G4_HDR_SIZE, sz - G4_HDR_SIZE, &fid);
            if (st.yuvs > 0) { total += now_ms() - t0; bytes += sz; nvid++; }
        }
        if (nvid) fprintf(stderr, "benchmark: %dx%d video (%s): %.0f KB/frame, decode %.1f ms/frame (%d frames)\n",
                          W < 854 ? W : 854, H < 480 ? H : 480, mode ? "half resolution" : "4:2:2",
                          bytes / nvid / 1024.0, total / nvid, nvid);
        else fprintf(stderr, "benchmark: video (%s): the encoder didn't use video mode\n", mode ? "half" : "4:2:2");
    }
    g4enc_destroy(e);
    g4dec_free(&d);
    free(img); free(fb2);

    /* drawing the whole screen, the way pictures reach it now */
    if (s->render) {
        double up = s->stat_upload_ms, wt = s->stat_wait_ms, fl = s->stat_flush_ms, kb = s->stat_upload_kb;
        unsigned dr = s->stat_draws;
        t0 = now_ms();
        for (i = 0; i < 5; i++) {
            s->dec.dirty_y0 = 0; s->dec.dirty_y1 = s->H;
            mark_rows(s, 0, s->H);
            if (s->render == 1) draw(s); else raw_draw(s);
        }
        if (s->render == 1) glFinish();
        ms = (now_ms() - t0) / 5;
        fprintf(stderr, "benchmark: drawing the whole screen (%s): %.1f ms (%.0f MB/s)\n",
                s->render == 2 ? "direct to screen" : "OpenGL", ms,
                ms > 0 ? (double)s->fbsize / (1024.0 * 1024.0) / (ms / 1000.0) : 0.0);
        s->stat_upload_ms = up; s->stat_wait_ms = wt; s->stat_flush_ms = fl; s->stat_upload_kb = kb; s->stat_draws = dr;
    }
    fprintf(stderr, "benchmark: done\n");
    s->last_rx = now_ms();                 /* we weren't listening meanwhile */
}

static void diag_msg(session *s, const uint8_t *p, uint32_t len)
{
    if (len < 1) return;
    switch (p[0]) {
    case G4_DIAG_LOGS:
        if (len >= 2) {
            int on = p[1] != 0;
            if (on && !s->diag) {
                s->diag = 1;
                fprintf(stderr, "diagnostics on: your Mac gets this log while connected\n");
                log_forward(s, 1);
                s->last_logfwd = now_ms();
            } else if (!on && s->diag) {
                log_forward(s, 0);
                s->diag = 0;
            }
        }
        break;
    case G4_DIAG_SNAPSHOT:
        if (len >= 6) diag_snapshot(s, g4_get32(p + 1), p[5]);
        break;
    case G4_DIAG_BENCH:
        diag_bench(s);
        if (s->diag) { log_forward(s, 0); s->last_logfwd = now_ms(); }
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* pairing: which Apple Silicon Macs may use this display              */

#define MAX_PAIRS 16
static uint8_t my_id[G4_ID_BYTES];
static int     my_id_ok = 0;
static struct { uint8_t host[G4_ID_BYTES]; uint8_t key[G4_KEY_BYTES]; } pairs[MAX_PAIRS];
static int     npairs = 0;
static volatile int pair_answer = -1;     /* while pairing: -1 waiting, 0 no, 1 yes */

/* ~/Library/Application Support/PowerPC Display/pairing (mode 600) */
static const char *pairing_path(int create_dir)
{
    static char path[1100];
    const char *home = getenv("HOME");
    char dir[1024];
    if (!home) home = "/tmp";
    if (create_dir) {                      /* make each level; existing ones are fine */
        snprintf(dir, sizeof dir, "%s/Library", home); mkdir(dir, 0700);
        snprintf(dir, sizeof dir, "%s/Library/Application Support", home); mkdir(dir, 0700);
    }
    snprintf(dir, sizeof dir, "%s/Library/Application Support/PowerPC Display", home);
    if (create_dir) mkdir(dir, 0700);
    snprintf(path, sizeof path, "%s/pairing", dir);
    return path;
}

static void pairing_save(void)
{
    char tmp[1200], hx[2 * G4_KEY_BYTES + 1], hh[2 * G4_ID_BYTES + 1];
    const char *path = pairing_path(1);
    FILE *f;
    int i;
    snprintf(tmp, sizeof tmp, "%s.new", path);
    f = fopen(tmp, "w");
    if (!f) { fprintf(stderr, "can't save pairing (%s)\n", tmp); return; }
    fchmod(fileno(f), 0600);
    g4_hex(my_id, G4_ID_BYTES, hh);
    fprintf(f, "id %s\n", hh);
    for (i = 0; i < npairs; i++) {
        g4_hex(pairs[i].host, G4_ID_BYTES, hh);
        g4_hex(pairs[i].key, G4_KEY_BYTES, hx);
        fprintf(f, "host %s %s\n", hh, hx);
    }
    fclose(f);
    rename(tmp, path);
}

static void pairing_load(void)
{
    FILE *f = fopen(pairing_path(0), "r");
    char line[256];
    npairs = 0;
    if (f) {
        while (fgets(line, sizeof line, f)) {
            char a[80], b[80];
            if (sscanf(line, "id %64s", a) == 1 && strlen(a) == 2 * G4_ID_BYTES && !g4_unhex(a, my_id, G4_ID_BYTES))
                my_id_ok = 1;
            else if (npairs < MAX_PAIRS && sscanf(line, "host %64s %70s", a, b) == 2 &&
                     strlen(a) == 2 * G4_ID_BYTES && strlen(b) == 2 * G4_KEY_BYTES &&
                     !g4_unhex(a, pairs[npairs].host, G4_ID_BYTES) && !g4_unhex(b, pairs[npairs].key, G4_KEY_BYTES))
                npairs++;
        }
        fclose(f);
    }
    if (!my_id_ok && !g4_random(my_id, G4_ID_BYTES)) { my_id_ok = 1; pairing_save(); }
}

static int pairing_find(const uint8_t *host)
{
    int i;
    for (i = 0; i < npairs; i++) if (!memcmp(pairs[i].host, host, G4_ID_BYTES)) return i;
    return -1;
}

static void pairing_store(const uint8_t *host, const uint8_t *key)
{
    int i = pairing_find(host);
    if (i < 0) {
        if (npairs == MAX_PAIRS) { memmove(&pairs[0], &pairs[1], sizeof pairs[0] * (MAX_PAIRS - 1)); npairs--; }
        i = npairs++;
    }
    memcpy(pairs[i].host, host, G4_ID_BYTES);
    memcpy(pairs[i].key, key, G4_KEY_BYTES);
    pairing_save();
}

void g4c_forget_pairings(void) { pairing_load(); npairs = 0; pairing_save(); }
int  g4c_paired_count(void) { pairing_load(); return npairs; }
void g4c_pair_answer(int yes) { pair_answer = yes ? 1 : 0; }

/* read one small message, waiting at most timeout_ms. 0 = ok */
static int read_msg_timeout(int fd, int *type, uint8_t *buf, size_t cap, uint32_t *len, int timeout_ms)
{
    uint8_t hdr[G4_HDR_SIZE];
    fd_set rf;
    struct timeval tv;
    FD_ZERO(&rf); FD_SET(fd, &rf);
    tv.tv_sec = timeout_ms / 1000; tv.tv_usec = (timeout_ms % 1000) * 1000;
    if (select(fd + 1, &rf, NULL, NULL, &tv) <= 0) return -1;
    if (read_full(fd, hdr, sizeof hdr)) return -1;
    *type = hdr[0];
    *len = g4_get32(hdr + 4);
    if (*len > cap) return -1;
    return *len ? read_full(fd, buf, *len) : 0;
}

static int send_msg(int fd, int type, const uint8_t *payload, uint32_t len)
{
    uint8_t m[G4_HDR_SIZE + 64];
    if (len > 64) return -1;
    g4_put_header(m, type, len);
    if (len) memcpy(m + G4_HDR_SIZE, payload, len);
    return write_full(fd, m, G4_HDR_SIZE + len);
}

/* is the other end still there? (used while waiting for the user) */
static int peer_closed(int fd)
{
    fd_set rf;
    struct timeval tv = { 0, 0 };
    char c;
    FD_ZERO(&rf); FD_SET(fd, &rf);
    if (select(fd + 1, &rf, NULL, NULL, &tv) <= 0) return 0;
    return recv(fd, &c, 1, MSG_PEEK) <= 0;
}

/* ask the person at this Mac to compare the code; 1 = yes */
static int confirm_pairing(int fd, unsigned code, int noscreen)
{
    char msg[300];
    double deadline = now_ms() + 120000;
    if (noscreen)   /* a Mac with no monitor (a Mac mini, say): nothing to compare with */
        snprintf(msg, sizeof msg,
                 "A Mac with no screen of its own wants to use this Mac as its display. "
                 "Pair only if you're setting that Mac up to use this one.");
    else
        snprintf(msg, sizeof msg,
                 "Your Mac wants to use this Mac as a display. Pair only if your Mac shows the same code: %03u %03u",
                 code / 1000, code % 1000);
    pair_answer = -1;
    report(G4C_PAIRING, msg);
    if (!app_mode) {
        /* command line: answer on stdin */
        if (!isatty(0)) { fprintf(stderr, "not pairing: no one to ask (run in Terminal)\n"); return 0; }
        fprintf(stderr, "Pair with this Mac? Type y and Return: ");
        while (now_ms() < deadline && !quit_requested) {
            fd_set rf;
            struct timeval tv = { 0, 300000 };
            FD_ZERO(&rf); FD_SET(0, &rf);
            if (select(1, &rf, NULL, NULL, &tv) > 0) {
                char line[32];
                if (!fgets(line, sizeof line, stdin)) return 0;
                return line[0] == 'y' || line[0] == 'Y';
            }
            if (peer_closed(fd)) return 0;
        }
        return 0;
    }
    while (pair_answer < 0 && now_ms() < deadline && !quit_requested && !g_paused) {
        if (peer_closed(fd)) { report(G4C_WAITING, "Pairing cancelled on your Mac."); return 0; }
        usleep(100000);
    }
    return pair_answer == 1;
}

/* After HELLO: the other Mac must prove it's paired with us (or pair now).
   Nothing else is accepted before this succeeds. 0 = ok */
static int authenticate(int fd, const uint8_t *nc, const uint8_t *cpub, const uint8_t *cpriv,
                        uint8_t ikey[G4_TAG_BYTES])
{
    uint8_t p[128], key[G4_KEY_BYTES], tag[G4_TAG_BYTES], why[4];
    const uint8_t *hid, *nh, *rest;
    uint32_t len;
    int type, mode, i;

    if (read_msg_timeout(fd, &type, p, sizeof p, &len, 15000) || type != G4_MSG_AUTH || len < G4_AUTH_LEN) {
        fprintf(stderr, "the other Mac didn't authenticate (an older version of PowerPC Display?)\n");
        return -1;
    }
    mode = p[0]; hid = p + 4; nh = p + 20; rest = p + 36;

    if (mode == G4_AUTH_KNOWN) {
        i = pairing_find(hid);
        if (i >= 0) g4_auth_tag(tag, pairs[i].key, 'H', my_id, hid, nc, nh);
        if (i < 0 || !g4_equal(tag, rest, G4_TAG_BYTES)) {
            g4_put32(why, G4_AUTH_UNKNOWN_HOST);
            send_msg(fd, G4_MSG_AUTH_FAIL, why, 4);
            report(G4C_ERROR, "A Mac that isn't paired with this one tried to connect. It will ask to pair.");
            return -1;
        }
        g4_auth_tag(tag, pairs[i].key, 'C', my_id, hid, nc, nh);
        g4_auth_tag(ikey, pairs[i].key, 'I', my_id, hid, nc, nh);   /* signs our keyboard and mouse */
        return send_msg(fd, G4_MSG_AUTH_OK, tag, G4_TAG_BYTES);
    }
    if (mode == G4_AUTH_PAIR) {
        if (g4_pair_key(key, cpriv, rest, cpub, rest, my_id, hid)) return -1;
        if (!confirm_pairing(fd, g4_pair_code(key), (p[1] & G4_AUTH_FLAG_NOSCREEN) != 0)) {
            g4_put32(why, G4_AUTH_DECLINED);
            send_msg(fd, G4_MSG_AUTH_FAIL, why, 4);
            report(G4C_WAITING, "Not paired.");
            memset(key, 0, sizeof key);
            return -1;
        }
        pairing_store(hid, key);
        g4_auth_tag(tag, key, 'C', my_id, hid, nc, nh);
        g4_auth_tag(ikey, key, 'I', my_id, hid, nc, nh);
        memset(key, 0, sizeof key);
        fprintf(stderr, "paired with a new Mac\n");
        return send_msg(fd, G4_MSG_AUTH_OK, tag, G4_TAG_BYTES);
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* keyboard and mouse to the other Mac                                 */
/*
 * While the other Mac asks for them (G4_MSG_INPUT_ON) and its picture is
 * on screen, a thread polls this Mac's keys, pointer and buttons about 250
 * times a second and sends what changed, signed with the connection's input
 * key. Polling needs no permissions on Tiger and sees every key (GetKeys
 * already watches for Command-Escape). Scrolling only arrives as events, so
 * the app passes those in (g4c_input_scroll), and it swallows key events
 * meanwhile so Command-Q goes to the other Mac instead of quitting us.
 */

static pthread_mutex_t scroll_lock = PTHREAD_MUTEX_INITIALIZER;
static float scroll_dx, scroll_dy;
static volatile int input_active_flag = 0;
static volatile int event_buttons = 0;      /* from the app's mouse-down/up events */

int  g4c_input_active(void) { return input_active_flag; }
/* buttons as the app sees them in its events (bit 0 left, 1 right, 2 middle):
   polling the hardware state isn't reliable on every Mac, so both count */
void g4c_input_button(int button, int down)
{
    int bit = button == 0 ? 1 : button == 1 ? 2 : 4;
    pthread_mutex_lock(&scroll_lock);
    if (down) event_buttons |= bit; else event_buttons &= ~bit;
    pthread_mutex_unlock(&scroll_lock);
}

void g4c_input_scroll(float dx, float dy)
{
    pthread_mutex_lock(&scroll_lock);
    scroll_dx += dx; scroll_dy += dy;
    pthread_mutex_unlock(&scroll_lock);
}

static void put_event(uint8_t *e, int kind, int a, int b, int c)
{
    memset(e, 0, G4_INPUT_EVENT_LEN);
    e[0] = (uint8_t)kind; e[1] = (uint8_t)a;
    g4_put16(e + 2, (uint32_t)(uint16_t)(int16_t)b);
    g4_put16(e + 4, (uint32_t)(uint16_t)(int16_t)c);
}

static int send_input(session *s, const uint8_t *ev, int n)
{
    uint8_t m[G4_HDR_SIZE + 4 + G4_INPUT_MAX_EVENTS * G4_INPUT_EVENT_LEN + G4_INPUT_MAC_LEN];
    uint32_t body = 4 + (uint32_t)n * G4_INPUT_EVENT_LEN;
    g4_put_header(m, G4_MSG_INPUT, body + G4_INPUT_MAC_LEN);
    g4_put32(m + G4_HDR_SIZE, ++s->input_seq);
    memcpy(m + G4_HDR_SIZE + 4, ev, (size_t)n * G4_INPUT_EVENT_LEN);
    g4_input_mac(m + G4_HDR_SIZE + body, s->ikey, m + G4_HDR_SIZE, body);
    return write_full(s->fd, m, G4_HDR_SIZE + body + G4_INPUT_MAC_LEN);
}

static int key_bit(const unsigned char *k, int code) { return (k[code >> 3] >> (code & 7)) & 1; }
static int is_modifier(int code) { return code >= 54 && code <= 63; }   /* Command ... fn */

static void read_pointer(session *s, int *x, int *y, int *buttons)
{
    CGEventRef e = CGEventCreate(NULL);
    CGPoint pt = e ? CGEventGetLocation(e) : CGPointMake(0, 0);
    if (e) CFRelease(e);
    *x = (int)pt.x; *y = (int)pt.y;
    if (*x < 0) *x = 0; else if (*x >= s->W) *x = s->W - 1;
    if (*y < 0) *y = 0; else if (*y >= s->H) *y = s->H - 1;
    *buttons = (CGEventSourceButtonState(kCGEventSourceStateHIDSystemState, kCGMouseButtonLeft) ? 1 : 0)
             | (CGEventSourceButtonState(kCGEventSourceStateHIDSystemState, kCGMouseButtonRight) ? 2 : 0)
             | (CGEventSourceButtonState(kCGEventSourceStateHIDSystemState, kCGMouseButtonCenter) ? 4 : 0);
    {
        static int told = 0;
        int ev = event_buttons;
        if (!told && (*buttons || ev)) {   /* which way clicks are seen here (for the log) */
            told = 1;
            fprintf(stderr, "first click: polling sees %s, app events see %s\n",
                    *buttons ? "it" : "nothing", ev ? "it" : "nothing");
        }
        *buttons |= ev;
    }
}

static void *input_thread(void *arg)
{
    session *s = (session *)arg;
    unsigned char prev[16], cur[16];
    int px = 0, py = 0, pb = 0, active = 0;
    double last_mouse = 0;

    while (!s->input_stop) {
        uint8_t ev[G4_INPUT_MAX_EVENTS * G4_INPUT_EVENT_LEN];
        int n = 0, pass, k, x, y, b;
        KeyMap km;
        float sdx, sdy;

        if (!s->input_on || !s->render) {
            input_active_flag = 0;
            active = 0;
            usleep(20000);
            continue;
        }
        GetKeys(km);
        memcpy(cur, km, 16);
        /* Command-Escape returns to this Mac: never send that Escape */
        if (key_bit(cur, 55) || key_bit(cur, 54)) cur[53 >> 3] &= (unsigned char)~(1 << (53 & 7));
        read_pointer(s, &x, &y, &b);
        if (!active) {
            /* starting: what's already held stays here, and the other Mac's
               pointer only moves once this mouse does */
            memcpy(prev, cur, 16);
            px = x; py = y; pb = b;
            active = 1;
            event_buttons = 0;
            pthread_mutex_lock(&scroll_lock); scroll_dx = scroll_dy = 0; pthread_mutex_unlock(&scroll_lock);
            input_active_flag = 1;
        }

        /* keys: modifiers go down first and come up last */
        for (pass = 0; pass < 4; pass++) {
            for (k = 0; k < 128; k++) {
                int was = key_bit(prev, k), now = key_bit(cur, k), mod = is_modifier(k);
                if (was == now) continue;
                if ((pass == 0 && !(now && mod)) || (pass == 1 && !(now && !mod)) ||
                    (pass == 2 && !(!now && !mod)) || (pass == 3 && !(!now && mod))) continue;
                if (n == G4_INPUT_MAX_EVENTS) { if (send_input(s, ev, n)) return NULL; n = 0; }
                put_event(ev + n * G4_INPUT_EVENT_LEN, G4_IN_KEY, k, 0, 0);
                ev[n++ * G4_INPUT_EVENT_LEN + 2] = (uint8_t)now;     /* [2]: 1 = down */
            }
        }
        memcpy(prev, cur, 16);

        /* the pointer: buttons at once, movement at most every 8 ms */
        if (b != pb || ((x != px || y != py) && now_ms() - last_mouse >= 8)) {
            if (x != px || y != py) s->local_move_ms = now_ms();
            if (n == G4_INPUT_MAX_EVENTS) { if (send_input(s, ev, n)) return NULL; n = 0; }
            put_event(ev + n++ * G4_INPUT_EVENT_LEN, G4_IN_MOUSE, b, x, y);
            px = x; py = y; pb = b;
            last_mouse = now_ms();
        }

        pthread_mutex_lock(&scroll_lock);
        sdx = scroll_dx; sdy = scroll_dy; scroll_dx = scroll_dy = 0;
        pthread_mutex_unlock(&scroll_lock);
        if (sdx != 0 || sdy != 0) {
            int dy = (int)(sdy * 10 + (sdy < 0 ? -0.5f : 0.5f)), dx = (int)(sdx * 10 + (sdx < 0 ? -0.5f : 0.5f));
            if (dy > 32767) dy = 32767; else if (dy < -32767) dy = -32767;
            if (dx > 32767) dx = 32767; else if (dx < -32767) dx = -32767;
            if (dy || dx) {
                if (n == G4_INPUT_MAX_EVENTS) { if (send_input(s, ev, n)) return NULL; n = 0; }
                put_event(ev + n++ * G4_INPUT_EVENT_LEN, G4_IN_SCROLL, 0, dy, dx);
            }
        }

        if (n && send_input(s, ev, n)) break;
        usleep(4000);
    }
    input_active_flag = 0;
    return NULL;
}

static void input_set(session *s, int on)
{
    s->input_on = on;
    if (on && !s->input_thread_up && !opt_test && app_mode) {
        s->input_stop = 0;
        if (pthread_create(&s->input_thread, NULL, input_thread, s) == 0) {
            s->input_thread_up = 1;
            fprintf(stderr, "your Mac uses this keyboard and mouse while it's shown\n");
        }
    }
}

static void input_end(session *s)
{
    if (!s->input_thread_up) return;
    s->input_stop = 1;
    pthread_join(s->input_thread, NULL);
    s->input_thread_up = 0;
    input_active_flag = 0;
}

/* ------------------------------------------------------------------ */
/* sound from the other Mac                                            */
/*
 * Packets of IMA ADPCM arrive about every 20 ms. They're decoded into a
 * ring buffer that the default output unit plays from; Core Audio converts
 * the sample rate to the hardware's. About 60 ms is buffered before playing
 * (and again after running dry), so network hiccups don't click. If the
 * buffer gets too full (the two Macs' clocks drift a little), new packets
 * are dropped until it catches up.
 */

#define AUDIO_RING_FRAMES 32768u            /* a power of two; ~0.7 s at 48 kHz */

struct g4_audio {
    AudioUnit unit;
    int running;
    unsigned rate, ch;
    int16_t ring[AUDIO_RING_FRAMES * 2];
    volatile unsigned wr, rd;              /* frames, free running; wr: engine thread, rd: audio thread */
    volatile int priming;                  /* audio thread: wait for `target` frames */
    unsigned target, high;
    volatile unsigned dry;                 /* times the buffer ran dry (audio thread) */
    unsigned packets, dropped;             /* packets played / dropped (buffer too full) */
    int16_t pcm[G4_AUDIO_MAX_FRAMES * 2];
};

static OSStatus audio_render(void *ref, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *ts,
                             UInt32 bus, UInt32 frames, AudioBufferList *io)
{
    struct g4_audio *a = (struct g4_audio *)ref;
    int16_t *out = (int16_t *)io->mBuffers[0].mData;
    unsigned ch = a->ch, avail, n = 0, i;
    (void)flags; (void)ts; (void)bus;
    OSMemoryBarrier();
    avail = a->wr - a->rd;
    if (a->priming && avail >= a->target) a->priming = 0;
    if (!a->priming) {
        n = avail < frames ? avail : frames;
        for (i = 0; i < n; i++) {
            unsigned r = (a->rd + i) & (AUDIO_RING_FRAMES - 1);
            out[i * ch] = a->ring[r * 2];
            if (ch == 2) out[i * ch + 1] = a->ring[r * 2 + 1];
        }
        OSMemoryBarrier();
        a->rd += n;
        if (n < frames) { a->priming = 1; a->dry++; }   /* ran dry: buffer up again */
    }
    if (n < frames) memset(out + n * ch, 0, (frames - n) * ch * sizeof(int16_t));
    return noErr;
}

static void audio_stop(struct g4_audio *a)
{
    if (!a->running) return;
    AudioOutputUnitStop(a->unit);
    AudioUnitUninitialize(a->unit);
    CloseComponent(a->unit);
    a->running = 0;
}

static int audio_start(struct g4_audio *a, unsigned rate, unsigned ch)
{
    ComponentDescription d;
    Component c;
    AURenderCallbackStruct cb;
    AudioStreamBasicDescription f;

    memset(&d, 0, sizeof d);
    d.componentType = kAudioUnitType_Output;
    d.componentSubType = kAudioUnitSubType_DefaultOutput;
    d.componentManufacturer = kAudioUnitManufacturer_Apple;
    c = FindNextComponent(NULL, &d);
    if (!c || OpenAComponent(c, &a->unit) != noErr) return -1;

    memset(&f, 0, sizeof f);
    f.mSampleRate = rate;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked
#ifdef __BIG_ENDIAN__
                   | kLinearPCMFormatFlagIsBigEndian
#endif
                   ;
    f.mFramesPerPacket = 1;
    f.mChannelsPerFrame = ch;
    f.mBitsPerChannel = 16;
    f.mBytesPerFrame = f.mBytesPerPacket = 2 * ch;
    cb.inputProc = audio_render;
    cb.inputProcRefCon = a;
    if (AudioUnitSetProperty(a->unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof f) != noErr ||
        AudioUnitSetProperty(a->unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof cb) != noErr ||
        AudioUnitInitialize(a->unit) != noErr) {
        CloseComponent(a->unit);
        return -1;
    }
    a->rate = rate; a->ch = ch;
    a->rd = a->wr = 0;
    a->priming = 1;
    a->target = rate * 60 / 1000;          /* 60 ms before playing */
    a->high = rate * 250 / 1000;           /* above this, drop new packets */
    if (AudioOutputUnitStart(a->unit) != noErr) {
        AudioUnitUninitialize(a->unit);
        CloseComponent(a->unit);
        return -1;
    }
    a->running = 1;
    fprintf(stderr, "playing your Mac's sound (%u Hz, %u channel%s)\n", rate, ch, ch == 1 ? "" : "s");
    return 0;
}

static void audio_packet(session *s, const uint8_t *p, uint32_t len)
{
    struct g4_audio *a = s->audio;
    unsigned rate = 0, ch = 0, i, avail;
    int frames;
    if (!a) {
        a = s->audio = (struct g4_audio *)calloc(1, sizeof *a);
        if (!a) return;
    }
    frames = g4_audio_decode(p, len, a->pcm, G4_AUDIO_MAX_FRAMES, &rate, &ch);
    if (frames <= 0 || rate < 8000 || rate > 96000) return;
    if (a->running && (rate != a->rate || ch != a->ch)) audio_stop(a);
    if (!a->running && audio_start(a, rate, ch)) {
        free(s->audio); s->audio = NULL;     /* no sound output: ignore sound */
        return;
    }
    OSMemoryBarrier();
    avail = a->wr - a->rd;
    if (avail + (unsigned)frames > a->high || avail + (unsigned)frames > AUDIO_RING_FRAMES) { a->dropped++; return; }
    a->packets++;
    for (i = 0; i < (unsigned)frames; i++) {
        unsigned w = (a->wr + i) & (AUDIO_RING_FRAMES - 1);
        a->ring[w * 2] = a->pcm[i * ch];
        a->ring[w * 2 + 1] = ch == 2 ? a->pcm[i * ch + 1] : 0;
    }
    OSMemoryBarrier();
    a->wr += (unsigned)frames;
}

static void audio_end(session *s)
{
    if (!s->audio) return;
    audio_stop(s->audio);
    free(s->audio);
    s->audio = NULL;
}

static void run_session(int fd)
{
    session s;
    uint8_t hello[G4_HDR_SIZE + G4_HELLO_MAC_LEN];
    size_t hello_len = G4_HELLO_V2_LEN;
    uint8_t nonce[G4_NONCE_BYTES], cpub[G4_PUB_BYTES], cpriv[G4_PUB_BYTES];
    int one = 1, buf = 1 << 20;
    struct timeval sndto = { 3, 0 };
    double last_keys = 0, last_awake = 0;

    memset(&s, 0, sizeof s);
    s.own_brightness = -1;
    s.fd = fd;
    s.display = CGMainDisplayID();
    s.W = (int)CGDisplayPixelsWide(s.display);
    s.H = (int)CGDisplayPixelsHigh(s.display);
    s.depth = opt_depth ? opt_depth : auto_depth(s.W, s.H);
    s.bpp = s.depth == 16 ? 2 : 4;
    s.fbsize = (size_t)s.W * s.H * s.bpp;
    s.cur_vis = 0;
    s.hw = app_mode && cursor_hook && opt_hwcursor && !opt_test;

    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sndto, sizeof sndto);   /* never block forever on a dead link */

    pairing_load();
    if (!my_id_ok || g4_random(nonce, sizeof nonce) || g4_dh_keypair(cpub, cpriv)) {
        report(G4C_ERROR, "Can't read random numbers (/dev/urandom); can't pair securely.");
        return;
    }

    memset(hello, 0, sizeof hello);
    /* our Ethernet address, for waking us after we sleep with the other Mac */
    if (opt_sleep_with_host && local_mac(fd, hello + G4_HDR_SIZE + G4_HELLO_V2_LEN) == 0)
        hello_len = G4_HELLO_MAC_LEN;
    g4_put_header(hello, G4_MSG_HELLO, (uint32_t)hello_len);
    memcpy(hello + G4_HDR_SIZE, "G4DP", 4);
    g4_put16(hello + G4_HDR_SIZE + 4, G4_PROTO_VERSION);
    g4_put16(hello + G4_HDR_SIZE + 6, (uint32_t)s.W);
    g4_put16(hello + G4_HDR_SIZE + 8, (uint32_t)s.H);
    hello[G4_HDR_SIZE + 10] = (uint8_t)s.depth;
    /* 4:2:2 video regions: decoded on the CPU into the normal framebuffer,
       so every drawing path supports them (32-bit only) */
    hello[G4_HDR_SIZE + 11] = (uint8_t)((s.depth == 32 ? G4_HELLO_FLAG_YUV | G4_HELLO_FLAG_YUVH : 0) | G4_HELLO_FLAG_AUTH | G4_HELLO_FLAG_PAL |
                                        G4_HELLO_FLAG_AUDIO | G4_HELLO_FLAG_DIAG | (app_mode && !opt_test ? G4_HELLO_FLAG_INPUT : 0) |
                                        (hello_len == G4_HELLO_MAC_LEN ? G4_HELLO_FLAG_SLEEP : 0));
    memcpy(hello + G4_HDR_SIZE + 16, my_id, G4_ID_BYTES);
    memcpy(hello + G4_HDR_SIZE + 32, nonce, G4_NONCE_BYTES);
    memcpy(hello + G4_HDR_SIZE + 48, cpub, G4_PUB_BYTES);

    s.fb = (uint8_t *)valloc(s.fbsize);                       /* page aligned for DMA */
    if (!s.fb) return;
    memset(s.fb, 0, s.fbsize);
    if (g4dec_init(&s.dec, s.fb, s.W, s.H, s.depth)) { free(s.fb); return; }
    {
        int slots = opt_slots >= 0 ? opt_slots : auto_slots();
        if (slots > 0 && g4dec_enable_cache(&s.dec, slots))
            fprintf(stderr, "not enough memory for %d cache tiles; cache off\n", slots);
    }
    g4_put16(hello + G4_HDR_SIZE + 12, (uint32_t)s.dec.cache_slots);
    {
        /* physical width in mm, so the other Mac can pick sensible scaling */
        CGSize mm = CGDisplayScreenSize(s.display);
        unsigned wmm = (mm.width > 0 && mm.width < 65535) ? (unsigned)(mm.width + 0.5) : 0;
        g4_put16(hello + G4_HDR_SIZE + 14, wmm);
    }
    if (write_full(fd, hello, G4_HDR_SIZE + hello_len) || authenticate(fd, nonce, cpub, cpriv, s.ikey)) {
        memset(cpriv, 0, sizeof cpriv);
        g4dec_free(&s.dec); free(s.fb);
        return;
    }
    memset(cpriv, 0, sizeof cpriv);
    if (app_version[0]) {                       /* the app can be updated from the other Mac */
        uint8_t m[G4_HDR_SIZE + 32];
        size_t vl = strlen(app_version);
        g4_put_header(m, G4_MSG_INFO, (uint32_t)vl);
        memcpy(m + G4_HDR_SIZE, app_version, vl);
        write_full(fd, m, G4_HDR_SIZE + vl);
    }

    {
        char msg[256];
        snprintf(msg, sizeof msg, "Showing your Mac: %dx%d, %d-bit colour, %d cache tiles. Command-Escape returns here.",
                 s.W, s.H, s.depth, s.dec.cache_slots);
        report(G4C_CONNECTED, msg);
    }
    if (opt_test) fprintf(stderr, "TEST MODE: decoding without drawing; snapshot every 5 s to %s\n", snapshot_path());
    {
        int need_draw = 0, new_frames = 0;
        uint32_t ack = 0;
        double last_snap = now_ms();
        s.stat_t0 = now_ms();
        s.last_rx = now_ms();

        for (;;) {
            fd_set rf;
            struct timeval tv;
            double burst_start = now_ms();
            int alive = 1;

            /* drain everything that is already waiting (coalesces cursor
               moves and back-to-back frames), but never for longer than
               ~10 ms before putting something on screen */
            for (;;) {
                int n;
                FD_ZERO(&rf); FD_SET(fd, &rf);
                tv.tv_sec = 0;
                tv.tv_usec = need_draw ? 0 : 50000;
                n = select(fd + 1, &rf, NULL, NULL, &tv);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                if (handle_message(&s, &need_draw, &ack)) { alive = 0; break; }
                if (now_ms() - burst_start > 10.0) break;
            }
            if (!alive) break;
            if (s.got_ping && now_ms() - s.last_rx > 4000) {
                report(G4C_WAITING, "Your Mac stopped responding (cable unplugged, or it's asleep).");
                break;
            }

            /* take over the screen only once there is a picture to show, so a
               connection that fails early never blanks the G4 */
            if (need_draw && !opt_test && !s.render && s.got_frame) {
                s.gl_tried = 1;
                /* best first: GPU, then writing the framebuffer directly
                   (faster than Apple's software OpenGL), then software GL */
                int gl_ok = gl_setup(&s, 0) == 0;
                if (gl_ok && s.target == GL_TEXTURE_2D && !opt_always_gl) {
                    /* Rage 128-class GPU: its driver copies pictures in very
                       slowly (~20 MB/s), so writing the screen directly is
                       much faster. OpenGL stays the fallback. */
                    gl_teardown(&s);
                    if (raw_setup(&s) == 0) {
                        s.render = 2;
                        fprintf(stderr, "this GPU uploads slowly: drawing directly to the screen instead (Performance menu: Always Draw with OpenGL)\n");
                    } else {
                        gl_teardown(&s);
                        if (gl_setup(&s, 0) == 0) { s.render = 1; upload_cursor(&s); }
                        else { report(G4C_ERROR, "This Mac can't show the picture: no OpenGL and no usable framebuffer."); break; }
                    }
                    if (s.hw) hw_cursor_sync(&s);
                } else if (gl_ok) {
                    s.render = 1;
                    upload_cursor(&s);
                    if (s.hw) hw_cursor_sync(&s);
                } else {
                    gl_teardown(&s);
                    if (raw_setup(&s) == 0) { s.render = 2; if (s.hw) hw_cursor_sync(&s); }
                    else {
                        gl_teardown(&s);
                        if (gl_setup(&s, 1) == 0) { s.render = 1; upload_cursor(&s); if (s.hw) hw_cursor_sync(&s); }
                        else { report(G4C_ERROR, "This Mac can't show the picture: no OpenGL and no usable framebuffer."); break; }
                    }
                }
            }

            if (s.render)
                render_name = s.render == 2 ? "direct to screen" :
                              s.target == GL_TEXTURE_2D ? "OpenGL (2D texture)" : "OpenGL";

            /* G3-era graphics (Rage 128, the direct-framebuffer fallback, or a
               screen switched to 16-bit for the session): the system cursor
               flickers or vanishes over a full-screen picture there, so
               draw the pointer into the picture instead */
            if (s.render && s.hw && (s.render == 2 || s.target == GL_TEXTURE_2D || mach.gen == 3)) {
                cursor_hook(NULL, 0, 0, 0, 0);
                if (s.hw_shown) { CGDisplayHideCursor(s.display); s.hw_shown = 0; }
                s.hw = 0;
                if (s.render == 1) upload_cursor(&s);
                need_draw = 1;
                fprintf(stderr, "drawing the pointer in the picture (this Mac's graphics flicker the system cursor)\n");
            }

            if (need_draw) {
                if (opt_test) {
                    g4dec_reset_dirty(&s.dec);
                    s.stat_draws++;
                    if (ack) new_frames = 1;
                } else if (s.render == 1) {
                    draw(&s);
                } else if (s.render == 2) {
                    raw_draw(&s);
                }
                need_draw = 0;
                if (ack) {                                /* frame is on screen */
                    if (send_u32_msg(fd, G4_MSG_ACK, ack)) break;
                    ack = 0;
                }
            }

            if (opt_test && new_frames && now_ms() - last_snap > 5000) {
                last_snap = now_ms();
                new_frames = 0;
                save_snapshot(&s);
            }

            if (now_ms() - last_keys > 100) {
                last_keys = now_ms();
                if (quit_keys_down()) {
                    if (app_mode) g4c_set_paused(1);   /* back to the app window */
                    else quit_requested = 1;
                    break;
                }
                if (quit_requested) break;
            }

            /* the G4 sees no keyboard/mouse while the M1 is in use: tell the
               power manager the user is active so the display (and screen
               saver) never kicks in mid-session */
            if (now_ms() - last_awake > 20000) {
                last_awake = now_ms();
                UpdateSystemActivity(UsrActivity);
            }

            if (s.diag && now_ms() - s.last_logfwd > 1000) {   /* our new log lines to the other Mac */
                s.last_logfwd = now_ms();
                log_forward(&s, 0);
            }

            if (now_ms() - s.stat_t0 > 5000) {
                double secs = (now_ms() - s.stat_t0) / 1000.0;
                char line[300];
                s.tot_secs += secs; s.tot_frames += s.stat_frames; s.tot_draws += s.stat_draws;
                s.tot_bytes += s.stat_bytes; s.tot_decode_ms += s.stat_decode_ms;
                s.tot_wait_ms += s.stat_wait_ms; s.tot_upload_ms += s.stat_upload_ms;
                s.tot_flush_ms += s.stat_flush_ms; s.tot_upload_kb += s.stat_upload_kb;
                stats_line(line, sizeof line, secs, s.stat_frames, s.stat_draws, s.stat_bytes,
                           s.stat_decode_ms, s.stat_wait_ms, s.stat_upload_ms, s.stat_upload_kb, s.stat_flush_ms);
                if (opt_verbose || opt_test) fprintf(stderr, "%s\n", line);
                set_stats_text("Now: ", line);
                if (s.stat_frames > 0) {
                    /* also to the other Mac, so it can show and log how we're doing */
                    uint8_t m[G4_HDR_SIZE + 300];
                    size_t ln = strlen(line);
                    g4_put_header(m, G4_MSG_STATS, (uint32_t)ln);
                    memcpy(m + G4_HDR_SIZE, line, ln);
                    write_full(s.fd, m, G4_HDR_SIZE + ln);
                }
                if (s.diag && s.audio && s.audio->running) {
                    struct g4_audio *au = s.audio;
                    unsigned dry = au->dry;
                    fprintf(stderr, "sound: %u packets, ran dry %u times, dropped %u, %.0f ms buffered\n",
                            au->packets - s.snd_packets, dry - s.snd_dry, au->dropped - s.snd_dropped,
                            (au->wr - au->rd) * 1000.0 / (au->rate ? au->rate : 48000));
                    s.snd_packets = au->packets; s.snd_dry = dry; s.snd_dropped = au->dropped;
                }
                s.stat_t0 = now_ms(); s.stat_frames = s.stat_draws = 0;
                s.stat_bytes = s.stat_decode_ms = 0;
                s.stat_wait_ms = s.stat_upload_ms = s.stat_flush_ms = s.stat_upload_kb = 0;
            }
        }
    }
    if ((opt_verbose || opt_test) && s.tot_secs >= 4.5) {
        char line[300], head[80];
        stats_line(line, sizeof line, s.tot_secs, s.tot_frames, s.tot_draws, s.tot_bytes,
                   s.tot_decode_ms, s.tot_wait_ms, s.tot_upload_ms, s.tot_upload_kb, s.tot_flush_ms);
        snprintf(head, sizeof head, "Last session (%.0f s, average): ", s.tot_secs);
        fprintf(stderr, "%s%s\n", head, line);
        set_stats_text(head, line);
    }
    input_end(&s);
    audio_end(&s);
    if (s.own_brightness >= 0) set_brightness(s.display, s.own_brightness);   /* our own again */
    if (s.gl_tried) gl_teardown(&s);
    if (s.hw) cursor_hook(NULL, 0, 0, 0, 0);       /* back to the normal arrow */
    free(s.cur_px);
    g4dec_free(&s.dec);
    free(s.fb);
    free(s.msg);
    free(s.upd);
    fprintf(stderr, "host disconnected\n");
    if (s.host_sleeping) {
        /* only if we were showing the other Mac: nobody is using this one */
        if (opt_sleep_with_host && !opt_test && s.gl_tried) sleep_with_host();
        else report(G4C_WAITING, "Your Mac went to sleep.");
    }
}

/* ------------------------------------------------------------------ */
/* server loop: listen, advertise on Bonjour, run one session at a time */

static g4c_status_fn status_hook = NULL;
static int lfd = -1;
static DNSServiceRef bonjour = NULL;
static char bonjour_name[256];
/* Bonjour health: Tiger's mDNSResponder can stop answering for us (seen after
   replacing the app); we check ourselves and re-register, and as a last
   resort the app offers to restart mDNSResponder */
static double bonjour_reg_ms = 0, bonjour_next_check = 0;
static int bonjour_retried = 0, bonjour_stuck = 0;

void g4c_set_status_hook(g4c_status_fn fn) { status_hook = fn; }
void g4c_set_log_path(const char *path) { snprintf(log_path, sizeof log_path, "%s", path ? path : ""); }
void g4c_set_depth(int depth) { opt_depth = (depth == 16 || depth == 32) ? depth : 0; }
void g4c_set_paused(int paused) { g_paused = paused; }
int  g4c_is_paused(void) { return g_paused; }
void g4c_set_app_mode(int on) { app_mode = on; }
void g4c_stop(void) { quit_requested = 1; }
int  g4c_bonjour_stuck(void) { return bonjour_stuck; }
void g4c_set_cursor_hook(g4c_cursor_fn fn) { cursor_hook = fn; }
void g4c_set_hardware_cursor(int on) { opt_hwcursor = on != 0; }
void g4c_set_always_opengl(int on) { opt_always_gl = on != 0; }
int  g4c_always_opengl(void) { return opt_always_gl; }

/* Ethernet address of the interface this connection came in on, so the
   other Mac can wake us with Wake-on-LAN after we sleep. -1 if unknown. */
static int local_mac(int fd, uint8_t mac[6])
{
#ifdef AF_LINK
    struct sockaddr_in sa;
    socklen_t n = sizeof sa;
    struct ifaddrs *ifs, *i;
    char name[IFNAMSIZ];
    int rc = -1;
    if (getsockname(fd, (struct sockaddr *)&sa, &n) || sa.sin_family != AF_INET) return -1;
    if (getifaddrs(&ifs)) return -1;
    name[0] = 0;
    for (i = ifs; i; i = i->ifa_next)
        if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET &&
            ((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr == sa.sin_addr.s_addr) {
            strncpy(name, i->ifa_name, sizeof name - 1); name[sizeof name - 1] = 0;
            break;
        }
    for (i = ifs; name[0] && i; i = i->ifa_next)
        if (i->ifa_addr && i->ifa_addr->sa_family == AF_LINK && !strcmp(i->ifa_name, name)) {
            struct sockaddr_dl *dl = (struct sockaddr_dl *)i->ifa_addr;
            if (dl->sdl_alen == 6) { memcpy(mac, LLADDR(dl), 6); rc = 0; }
            break;
        }
    freeifaddrs(ifs);
    return rc;
#else
    (void)fd; (void)mac;
    return -1;
#endif
}

/* Brightness of this Mac's screen (built-in screens and Apple's flat
   panels; others just don't change). 0..1; -1 if it can't be read. */
static float get_brightness(CGDirectDisplayID d)
{
#ifdef __APPLE__
    float v = -1;
    io_service_t svc = CGDisplayIOServicePort(d);
    if (svc && IODisplayGetFloatParameter(svc, kNilOptions, CFSTR(kIODisplayBrightnessKey), &v) == kIOReturnSuccess) return v;
#endif
    (void)d;
    return -1;
}

static void set_brightness(CGDirectDisplayID d, float v)
{
#ifdef __APPLE__
    io_service_t svc = CGDisplayIOServicePort(d);
    if (svc) IODisplaySetFloatParameter(svc, kNilOptions, CFSTR(kIODisplayBrightnessKey), v);
#endif
    (void)d; (void)v;
}

/* the other Mac's brightness, to match it (0xFFFF: back to our own) */
static void brightness_msg(session *s, const uint8_t *p, uint32_t len)
{
    unsigned v;
    if (len < 2) return;
    v = g4_get16(p);
    if (v == 0xFFFF) {
        if (s->own_brightness >= 0) set_brightness(s->display, s->own_brightness);
        s->own_brightness = -1;
        return;
    }
    if (v > 1000) v = 1000;
    if (s->own_brightness < 0) {
        s->own_brightness = get_brightness(s->display);
        if (s->own_brightness < 0) return;            /* this screen has no brightness control */
        fprintf(stderr, "matching your Mac's brightness (this screen was at %.0f%%)\n", s->own_brightness * 100);
    }
    set_brightness(s->display, v < 20 ? 0.02f : (float)v / 1000.0f);   /* never fully dark */
}

/* The other Mac went to sleep while we were showing it: sleep too. Its
   app wakes us with Wake-on-LAN ("Wake for Ethernet network administrator
   access" in Energy Saver) and reconnects. */
static void sleep_with_host(void)
{
    fprintf(stderr, "your Mac is going to sleep: sleeping this Mac too\n");
    report(G4C_WAITING, "Your Mac went to sleep, so this Mac is sleeping too. It wakes when your Mac does.");
    sleep(2);                                   /* let the screen come back and the log flush */
#ifdef __APPLE__
    {
        io_connect_t pm = IOPMFindPowerManagement(MACH_PORT_NULL);
        if (pm) {
            IOReturn r = IOPMSleepSystem(pm);
            IOServiceClose(pm);
            if (r == kIOReturnSuccess) return;
            fprintf(stderr, "couldn't sleep (IOPMSleepSystem error 0x%x)\n", (unsigned)r);
        }
    }
#endif
}

/* "0.12" > "0.9": compare dot-separated numbers */
static int version_newer(const char *a, const char *b)
{
    while (*a || *b) {
        long x = strtol(a, (char **)&a, 10), y = strtol(b, (char **)&b, 10);
        if (x != y) return x > y;
        if (*a == '.') a++;
        if (*b == '.') b++;
        if ((*a && !(*a >= '0' && *a <= '9')) || (*b && !(*b >= '0' && *b <= '9'))) break;
    }
    return 0;
}

static void update_drop(session *s)
{
    free(s->upd); s->upd = NULL; s->upd_size = s->upd_got = 0;
}

/* the other Mac has a newer PowerPC Display: fetch it in the background */
static int update_offer(session *s, const uint8_t *p, uint32_t len)
{
    uint32_t size;
    size_t vl;
    if (len < 4 + 64 + 1 || !app_version[0] || s->upd) return 0;
    size = g4_get32(p);
    vl = len - 68 < sizeof s->upd_version - 1 ? len - 68 : sizeof s->upd_version - 1;
    memcpy(s->upd_version, p + 68, vl); s->upd_version[vl] = 0;
    if (!version_newer(s->upd_version, app_version) || !strcmp(s->upd_version, ready_version)) return 0;
    if (size == 0 || size > 64u * 1024 * 1024) return 0;
    s->upd = (uint8_t *)malloc(size);
    if (!s->upd) return 0;
    s->upd_size = size; s->upd_got = 0;
    memcpy(s->upd_hash, p + 4, 64);
    fprintf(stderr, "your Mac has PowerPC Display %s: downloading it (%u KB)\n", s->upd_version, (unsigned)(size / 1024));
    {
        uint8_t m[G4_HDR_SIZE];
        g4_put_header(m, G4_MSG_UPDATE_REQ, 0);
        return write_full(s->fd, m, sizeof m);
    }
}

static void update_data(session *s, const uint8_t *p, uint32_t len)
{
    uint32_t off;
    if (!s->upd || len < 4) return;
    off = g4_get32(p);
    if (off != s->upd_got || len - 4 > s->upd_size - off) { update_drop(s); return; }
    memcpy(s->upd + off, p + 4, len - 4);
    s->upd_got += len - 4;
    if (s->upd_got < s->upd_size) return;
    {
        uint8_t h[64];
        char dir[1024], path[1100];
        const char *home = getenv("HOME");
        FILE *f;
        g4_sha512(h, s->upd, s->upd_size);
        if (memcmp(h, s->upd_hash, 64) || !home) {
            fprintf(stderr, "update download was damaged; ignoring it\n");
            update_drop(s); return;
        }
        snprintf(dir, sizeof dir, "%s/Library/Application Support/PowerPC Display", home);
        mkdir(dir, 0700);
        snprintf(path, sizeof path, "%s/PowerPC-Display-PPC-%s.zip", dir, s->upd_version);
        f = fopen(path, "wb");
        if (!f || fwrite(s->upd, 1, s->upd_size, f) != s->upd_size) {
            fprintf(stderr, "couldn't save the update to %s\n", path);
            if (f) fclose(f);
            update_drop(s); return;
        }
        fclose(f);
        update_drop(s);
        snprintf(ready_version, sizeof ready_version, "%s", s->upd_version);
        fprintf(stderr, "PowerPC Display %s downloaded: %s\n", ready_version, path);
        if (update_hook) update_hook(ready_version, path);
    }
}

void g4c_set_app_version(const char *v) { snprintf(app_version, sizeof app_version, "%s", v ? v : ""); }
void g4c_set_update_hook(g4c_update_fn fn) { update_hook = fn; }

void g4c_set_sleep_with_host(int on) { opt_sleep_with_host = on != 0; }
int  g4c_sleep_with_host(void) { return opt_sleep_with_host; }

/* ---- performance stats (CLI -v, or the app's Performance menu) ---- */
static pthread_mutex_t stats_lock = PTHREAD_MUTEX_INITIALIZER;
static char stats_text[400];

static void stats_line(char *out, size_t n, double secs, double frames, double draws, double bytes,
                       double decode_ms, double wait_ms, double upload_ms, double upload_kb, double flush_ms)
{
    double nd = draws > 0 ? draws : 1.0, nf = frames > 0 ? frames : 1.0;
    if (secs <= 0) secs = 1;
    snprintf(out, n, "%.1f frames/s, %.1f draws/s, %.0f KB/s in, decode %.1f ms/frame, "
                     "GPU wait %.1f ms/frame, upload %.1f ms + %.0f KB/draw, flush %.1f ms/draw "
                     "[AltiVec %s, hardware cursor %s, drawing %s]",
             frames / secs, draws / secs, bytes / 1024.0 / secs, decode_ms / nf, wait_ms / nf,
             upload_ms / nd, upload_kb / nd, flush_ms / nd,
             g4_yuv_simd_available() ? (g4_yuv_get_simd() ? "on" : "off") : "n/a",
             (app_mode && cursor_hook && opt_hwcursor) ? "on" : "off", render_name);
}

static void set_stats_text(const char *head, const char *line)
{
    pthread_mutex_lock(&stats_lock);
    snprintf(stats_text, sizeof stats_text, "%s%s", head, line);
    pthread_mutex_unlock(&stats_lock);
}

void g4c_set_verbose(int on) { opt_verbose = on != 0; }
int  g4c_verbose(void) { return opt_verbose; }

void g4c_stats_text(char *buf, int n)
{
    if (n <= 0) return;
    pthread_mutex_lock(&stats_lock);
    snprintf(buf, (size_t)n, "%s", stats_text);
    pthread_mutex_unlock(&stats_lock);
}

/* report a state change (deduplicated) to the app, or to stderr */
static void report(int state, const char *text)
{
    static int last_state = -1;
    static char last_text[512];
    if (state == last_state && !strcmp(text, last_text)) return;
    last_state = state;
    snprintf(last_text, sizeof last_text, "%s", text);
    fprintf(stderr, "%s\n", text);
    if (status_hook) status_hook(state, text);
}

static void report_waiting(void)
{
    char msg[512];
    if (bonjour_stuck) {
        report(G4C_BONJOUR_STUCK,
               "Bonjour on this Mac isn't answering, so your Mac may not find it (it can still connect if it was "
               "connected before). Click Restart Bonjour to fix it.");
        return;
    }
    if (bonjour_name[0])
        snprintf(msg, sizeof msg, "Waiting for your Mac. Open PowerPC Display on it; this Mac shows up as \"%s\".", bonjour_name);
    else
        snprintf(msg, sizeof msg, "Waiting for your Mac on port %d.", opt_port);
    report(G4C_WAITING, msg);
}

static void DNSSD_API bonjour_cb(DNSServiceRef ref, DNSServiceFlags flags, DNSServiceErrorType err,
                                 const char *name, const char *type, const char *domain, void *ctx)
{
    (void)ref; (void)flags; (void)type; (void)domain; (void)ctx;
    if (err == kDNSServiceErr_NoError) snprintf(bonjour_name, sizeof bonjour_name, "%s", name);
    else fprintf(stderr, "Bonjour error %d\n", (int)err);
}

static void bonjour_register(void)
{
    if (bonjour) { DNSServiceRefDeallocate(bonjour); bonjour = NULL; }
    /* name NULL = this Mac's computer name (System Preferences › Sharing) */
    bonjour_name[0] = 0;
    bonjour_reg_ms = now_ms();
    if (DNSServiceRegister(&bonjour, 0, 0, NULL, "_g4display._tcp", NULL, NULL,
                           htons((unsigned short)opt_port), 0, NULL, bonjour_cb, NULL) != kDNSServiceErr_NoError) {
        fprintf(stderr, "Bonjour registration failed; your Mac can still connect by IP address\n");
        bonjour = NULL;
    }
}

static void DNSSD_API selfcheck_cb(DNSServiceRef ref, DNSServiceFlags flags, uint32_t ifindex,
                                   DNSServiceErrorType err, const char *fullname, const char *host,
                                   uint16_t port, uint16_t txtlen, const char *txt, void *ctx)   /* Tiger's dns_sd.h: const char * */
{
    (void)ref; (void)flags; (void)ifindex; (void)fullname; (void)host; (void)port; (void)txtlen; (void)txt;
    *(int *)ctx = err == kDNSServiceErr_NoError ? 1 : -1;
}

/* Ask our own Bonjour service where we are. 1 = it answered, 0 = it didn't. */
static int bonjour_self_check(void)
{
    DNSServiceRef r = NULL;
    int result = 0, fd;
    double deadline = now_ms() + 3000;
    if (!bonjour || !bonjour_name[0]) return 0;
    if (DNSServiceResolve(&r, 0, 0, bonjour_name, "_g4display._tcp", "local.", selfcheck_cb, &result)
        != kDNSServiceErr_NoError) return 0;
    fd = DNSServiceRefSockFD(r);
    while (fd >= 0 && result == 0 && now_ms() < deadline) {
        fd_set rf;
        struct timeval tv = { 0, 200000 };
        FD_ZERO(&rf); FD_SET(fd, &rf);
        if (select(fd + 1, &rf, NULL, NULL, &tv) > 0 && DNSServiceProcessResult(r) != kDNSServiceErr_NoError) break;
    }
    DNSServiceRefDeallocate(r);
    return result == 1;
}

/* while waiting: keep our Bonjour entry alive and answering */
static void bonjour_maintain(void)
{
    double t = now_ms();
    if (lfd < 0) return;
    if (!bonjour) {                                   /* lost (e.g. mDNSResponder restarted) */
        if (t - bonjour_reg_ms > 5000) { fprintf(stderr, "Bonjour: registering again\n"); bonjour_register(); bonjour_next_check = t + 8000; }
        return;
    }
    if (t < bonjour_next_check) return;
    if (bonjour_self_check()) {
        if (bonjour_stuck) fprintf(stderr, "Bonjour is answering again\n");
        bonjour_stuck = 0; bonjour_retried = 0;
        bonjour_next_check = t + 60000;
        /* refresh the announcement now and then, in case the network changed */
        if (t - bonjour_reg_ms > 10 * 60000) { bonjour_register(); bonjour_next_check = t + 8000; }
    } else if (!bonjour_retried) {
        fprintf(stderr, "Bonjour didn't answer for this Mac; registering again\n");
        bonjour_register();
        bonjour_retried = 1;
        bonjour_next_check = t + 8000;
    } else {
        if (!bonjour_stuck) fprintf(stderr, "Bonjour still isn't answering (try: sudo killall mDNSResponder)\n");
        bonjour_stuck = 1;
        bonjour_retried = 0;                          /* keep trying a re-register now and then */
        bonjour_next_check = t + 30000;
    }
}

static int open_listener(void)
{
    int one = 1;
    struct sockaddr_in sa;
    lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) return -1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)opt_port);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(lfd, (struct sockaddr *)&sa, sizeof sa) || listen(lfd, 1)) {
        close(lfd); lfd = -1;
        return -1;
    }
    bonjour_register();
    bonjour_next_check = now_ms() + 5000;      /* first self-check shortly after starting */
    bonjour_retried = 0; bonjour_stuck = 0;
    return 0;
}

static void close_listener(void)
{
    if (bonjour) { DNSServiceRefDeallocate(bonjour); bonjour = NULL; }
    if (lfd >= 0) { close(lfd); lfd = -1; }
    bonjour_name[0] = 0;
}

int g4c_server_run(void)
{
    signal(SIGPIPE, SIG_IGN);

    while (!quit_requested) {
        struct sockaddr_in peer;
        socklen_t pl = sizeof peer;
        fd_set rf;
        struct timeval tv;
        int fd, n, bfd, maxfd;

        if (g_paused) {
            close_listener();
            report(G4C_PAUSED, "Paused. Your Mac can't connect until you click Resume.");
            while (g_paused && !quit_requested) usleep(200000);
            continue;
        }
        if (lfd < 0 && open_listener()) {
            report(G4C_ERROR, "Can't listen for your Mac (is another copy of PowerPC Display running?)");
            sleep(3);
            continue;
        }
        bonjour_maintain();
        report_waiting();

        /* wait for a connection while servicing Bonjour; wake every 0.5 s
           to notice Pause/Quit */
        bfd = bonjour ? DNSServiceRefSockFD(bonjour) : -1;
        maxfd = lfd > bfd ? lfd : bfd;
        FD_ZERO(&rf); FD_SET(lfd, &rf);
        if (bfd >= 0) FD_SET(bfd, &rf);
        tv.tv_sec = 0; tv.tv_usec = 500000;
        n = select(maxfd + 1, &rf, NULL, NULL, &tv);
        if (n <= 0) continue;
        if (bfd >= 0 && FD_ISSET(bfd, &rf) && DNSServiceProcessResult(bonjour) != kDNSServiceErr_NoError) {
            DNSServiceRefDeallocate(bonjour);
            bonjour = NULL;
        }
        if (!FD_ISSET(lfd, &rf)) continue;

        fd = accept(lfd, (struct sockaddr *)&peer, &pl);
        if (fd < 0) continue;
        fprintf(stderr, "connection from %s\n", inet_ntoa(peer.sin_addr));
        run_session(fd);
        close(fd);
    }
    close_listener();
    return 0;
}

#ifndef G4_APP
int main(int argc, char **argv)
{
    int i;
    /* tests only: act like the app at this version (accept updates) */
    if (getenv("PPCDISPLAY_TEST_VERSION")) g4c_set_app_version(getenv("PPCDISPLAY_TEST_VERSION"));
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-16")) opt_depth = 16;
        else if (!strcmp(argv[i], "-32")) opt_depth = 32;
        else if (!strcmp(argv[i], "-v")) opt_verbose = 1;
        else if (!strcmp(argv[i], "-t")) opt_test = 1;
        else if (!strcmp(argv[i], "-p") && i + 1 < argc) opt_port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-c") && i + 1 < argc) opt_slots = atoi(argv[++i]);
        else {
            fprintf(stderr, "usage: %s [-16|-32] [-v] [-t] [-p port] [-c cache_tiles (0=off)]\n"
                            "  default: colour depth and cache size picked for this Mac\n", argv[0]);
            return 2;
        }
    }
    fprintf(stderr, "PowerPC Display on %s\n", g4c_machine_summary());
    fprintf(stderr, "automatic choices: %d-bit colour, %d cache tiles\n", g4c_auto_depth(), auto_slots());
    fprintf(stderr, "Cmd+Esc quits while showing the other Mac\n");
    return g4c_server_run();
}
#endif
