/*
 * test_codec.c — round-trip and robustness tests for g4codec.
 *
 * Renders a synthetic desktop (editor window full of "text", menubar,
 * gradient wallpaper), drives it through typing, scrolling (with and without
 * dirty-rect hints), smooth pixel scrolling, a photo-like region and full
 * screen changes. After every frame the decoder's framebuffer must equal the
 * encoder's current frame byte for byte. Then the decoder is fuzzed with
 * corrupted messages.
 */
#include "g4codec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>

#define W 1440
#define H 900
#define WX 160
#define WY 80
#define WW 1140
#define WH 740
#define LINE_H 18
#define NLINES 4000

static uint8_t bgra[W * H * 4];
static uint32_t lineseed[NLINES];
static int theme;
static uint32_t clk = 1000, clk_step = 150;   /* simulated wall clock */

static uint32_t rng_state = 12345;
static uint32_t rnd(void) { rng_state ^= rng_state << 13; rng_state ^= rng_state >> 17; rng_state ^= rng_state << 5; return rng_state; }

static void px(int x, int y, int r, int g, int b)
{
    uint8_t *p = bgra + ((size_t)y * W + x) * 4;
    p[0] = (uint8_t)b; p[1] = (uint8_t)g; p[2] = (uint8_t)r; p[3] = 255;
}

/* draw one text line: glyph cells 8x14 with pseudo-antialiased pixels */
static void draw_line(int lineno, int y0, int clipy0, int clipy1)
{
    uint32_t s = lineseed[lineno % NLINES] * 2654435761u + 1;
    int len = (int)(s % 110), c, gx, gy;
    int indent = (int)((s >> 8) % 6) * 2;
    for (c = 0; c < len; c++) {
        uint32_t gs = s ^ (uint32_t)(c * 0x9E3779B9u);
        if (c < indent) continue;
        if ((gs >> 3) % 7 == 0) continue;                 /* spaces */
        for (gy = 2; gy < 16; gy++) {
            int y = y0 + gy;
            if (y < clipy0 || y >= clipy1) continue;
            for (gx = 1; gx < 8; gx++) {
                uint32_t bit = (gs * (uint32_t)(gy * 31 + gx * 7)) >> 27;
                int x = WX + 48 + c * 8 + gx;
                if (x >= WX + WW) break;
                if (bit < 9) {
                    int v = 120 + (int)(bit * 15);
                    if (theme) px(x, y, 255 - v, 255 - v, 255 - v);
                    else       px(x, y, v, v + 10, (int)(v * 0.9));
                }
            }
        }
    }
}

/* render desktop with the editor scrolled to pixel offset `scroll` */
static void render(int scroll)
{
    int x, y, first, l;
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            if (y < 22) px(x, y, 236, 236, 236);
            else if (theme) px(x, y, 40 + x / 24, 60, 90 + y / 12);
            else px(x, y, 20 + y / 10, 30 + x / 30, 70);
        }
    /* window chrome + background */
    for (y = WY - 24; y < WY; y++) for (x = WX; x < WX + WW; x++) px(x, y, 210, 210, 210);
    for (y = WY; y < WY + WH; y++) for (x = WX; x < WX + WW; x++) {
        if (x < WX + 44) px(x, y, theme ? 230 : 37, theme ? 230 : 37, theme ? 230 : 40);
        else px(x, y, theme ? 250 : 30, theme ? 250 : 30, theme ? 250 : 32);
    }
    first = scroll / LINE_H;
    for (l = first; l <= first + WH / LINE_H + 1; l++)
        draw_line(l, WY + l * LINE_H - scroll, WY, WY + WH);
}

/* a browser-like page: render() plus a sticky header that doesn't scroll
   and an overlay scrollbar whose thumb moves with the page (macOS shows it
   while scrolling) — both change every row's right edge / top band */
#define HDR_H 44
#define SB_W 12
static void render_browser(int scroll)
{
    int x, y, ty;
    render(scroll);
    for (y = WY; y < WY + HDR_H; y++) for (x = WX; x < WX + WW; x++)
        px(x, y, 246, 246, 246);
    draw_line(7, WY + 14, WY, WY + HDR_H);                  /* header title text */
    ty = WY + HDR_H + (scroll / 6) % (WH - HDR_H - 120);
    for (y = WY + HDR_H; y < WY + WH; y++) for (x = WX + WW - SB_W - 2; x < WX + WW - 2; x++)
        if (y >= ty && y < ty + 120) px(x, y, 120, 120, 120);
        else px(x, y, 60, 60, 62);
}

/* wallpaper + a 600x400 window at (wx, wy) whose content is scrolled
   sideways by sx: dragging moves it rigidly, sx moves just the content */
static void render_window(int wx, int wy, int sx)
{
    int x, y;
    for (y = 0; y < H; y++) for (x = 0; x < W; x++) {
        if (y < 22) px(x, y, 236, 236, 236);
        else px(x, y, 20 + y / 10, 30 + x / 30, 70);
    }
    for (y = wy; y < wy + 400 && y < H; y++) for (x = wx; x < wx + 600 && x < W; x++) {
        int lx = x - wx, ly = y - wy;
        if (x < 0 || y < 0) continue;
        if (ly < 22) { px(x, y, 210, 210, 214); continue; }          /* title bar */
        {
            int cx = lx + sx, row = (ly - 22) / 18, gy = (ly - 22) % 18;
            uint32_t g = (uint32_t)(cx / 8) * 2654435761u ^ (uint32_t)row * 40503u;
            int ink = gy >= 3 && gy < 15 && ((g >> 7) % 5) && (((g >> ((cx & 7) + gy)) & 3) == 0);
            if (ink) px(x, y, 40, 40, 50); else px(x, y, 250, 250, 250);
        }
    }
}

static void photo(int x0, int y0, int w, int h)
{
    int x, y;
    for (y = y0; y < y0 + h; y++) for (x = x0; x < x0 + w; x++)
        px(x, y, (int)(rnd() & 255), (int)((x * 3 + rnd() % 40) & 255), (int)((y * 2 + rnd() % 40) & 255));
}

typedef struct { const char *name; int frames; double bytes, raw; int copies, hits, stores; double dec_ms; } scen;

static void menu(int x0, int y0, int w, int h)
{
    int x, y, l;
    for (y = y0; y < y0 + h; y++) for (x = x0; x < x0 + w; x++) px(x, y, 245, 245, 245);
    for (l = 0; l < h / 22; l++) for (y = y0 + l * 22 + 6; y < y0 + l * 22 + 16; y++)
        for (x = x0 + 12; x < x0 + 12 + (int)((l * 37) % 120) + 60; x++) if ((x * 7 + y) % 5) px(x, y, 30, 30, 30);
}

static void caret(int on)
{
    int y;
    if (on) for (y = WY + 12 * LINE_H; y < WY + 13 * LINE_H; y++) { px(WX + 300, y, 255, 255, 255); px(WX + 301, y, 255, 255, 255); }
}


static int run(int depth, int slots, int pal)
{
    g4_encoder *e = g4enc_create(W, H, depth);
    int bpp = depth == 16 ? 2 : 4;
    uint8_t *fb = (uint8_t *)calloc((size_t)W * H, bpp);
    g4_decoder d;
    uint32_t fid = 0;
    int scroll = 0, i, fails = 0, si = 0;
    scen sc[24];
    memset(sc, 0, sizeof sc);
    g4dec_init(&d, fb, W, H, depth);
    g4dec_enable_cache(&d, slots);
    g4enc_enable_cache(e, slots);
    g4enc_set_palette(e, pal);
    for (i = 0; i < NLINES; i++) lineseed[i] = (uint32_t)i * 7919u + 17;
    theme = 0;

#define STEP(hint) do {                                                          \
        const uint8_t *msg; size_t n; g4_enc_stats st; uint32_t got;             \
        clock_t t0; int rc;                                                       \
        g4enc_ingest_bgra(e, bgra, W * 4);                                        \
        clk += clk_step; g4enc_set_time(e, clk);                                  \
        if (hint == 1) g4enc_add_hint(e, WX, WY, WW, WH);                         \
        if (hint == 2) { g4enc_add_hint(e, WX, WY + HDR_H, WW - SB_W - 2, WH - HDR_H); \
                         g4enc_add_hint(e, WX + WW - SB_W - 2, WY, SB_W + 2, WH); }    \
        n = g4enc_encode(e, ++fid, &msg, &st);                                    \
        if (n) {                                                                  \
            t0 = clock();                                                         \
            rc = g4dec_frame(&d, msg + G4_HDR_SIZE, n - G4_HDR_SIZE, &got);       \
            sc[si].dec_ms += (double)(clock() - t0) * 1000.0 / CLOCKS_PER_SEC;    \
            if (rc || got != fid) { printf("  decode error %d\n", rc); fails++; } \
        }                                                                         \
        sc[si].frames++; sc[si].bytes += (double)n; sc[si].raw += st.raw_bytes;   \
        sc[si].copies += (int)st.copies; sc[si].hits += (int)st.cache_hits;      \
        sc[si].stores += (int)st.cache_stores;                                    \
        if (memcmp(fb, g4enc_current(e), (size_t)W * H * bpp)) {                  \
            printf("  MISMATCH in %s frame %d\n", sc[si].name, sc[si].frames);    \
            fails++;                                                              \
        }                                                                         \
        if (memcmp(g4enc_model(e), g4enc_current(e), (size_t)W * H * bpp)) {      \
            printf("  MODEL DRIFT in %s\n", sc[si].name); fails++;                \
        }                                                                         \
    } while (0)

    sc[si].name = "first full frame";        render(0); STEP(0); si++;

    sc[si].name = "typing (1 char/frame)";
    for (i = 0; i < 30; i++) { lineseed[12] += 1; render(0); STEP(1); }
    si++;

    sc[si].name = "scroll 3 lines + hint";
    for (i = 0; i < 30; i++) { scroll += 3 * LINE_H; render(scroll); STEP(1); }
    si++;

    sc[si].name = "scroll 1 line, no hint";
    for (i = 0; i < 30; i++) { scroll += LINE_H; render(scroll); STEP(0); }
    si++;

    sc[si].name = "smooth scroll 7px+hint";
    for (i = 0; i < 30; i++) { scroll += 7; render(scroll); STEP(1); }
    si++;

    sc[si].name = "scroll up 2 lines+hint";
    for (i = 0; i < 20; i++) { scroll -= 2 * LINE_H; render(scroll); STEP(1); }
    si++;

    sc[si].name = "browser 40px + hint";
    for (i = 0; i < 30; i++) { scroll += 40; render_browser(scroll); STEP(1); }
    si++;

    sc[si].name = "browser 40px split hints";
    for (i = 0; i < 30; i++) { scroll += 40; render_browser(scroll); STEP(2); }
    si++;

    sc[si].name = "browser 40px no hint";
    for (i = 0; i < 30; i++) { scroll += 40; render_browser(scroll); STEP(0); }
    si++;

    sc[si].name = "browser inertia + hint";
    {
        static const int dys[] = { 90, 70, 52, 38, 27, 19, 13, 9, 6, 4, 3, 2, 1, 1 };
        for (i = 0; i < (int)(sizeof dys / sizeof dys[0]); i++) { scroll += dys[i]; render_browser(scroll); STEP(1); }
    }
    si++;
    render(scroll); STEP(0);

    sc[si].name = "drag window, no hint";
    for (i = 0; i < 25; i++) { render_window(200 + i * 23, 150 + i * 9, 0); STEP(0); }
    si++;

    sc[si].name = "drag window + hint";
    for (i = 0; i < 25; i++) {
        render_window(775 - i * 17, 375 - i * 11, 0);
        g4enc_add_hint(e, 775 - i * 17, 375 - i * 11, 640, 420);
        STEP(0);
    }
    si++;

    sc[si].name = "sideways scroll";
    for (i = 0; i < 25; i++) { render_window(300, 200, i * 40); STEP(0); }
    si++;
    render(scroll); STEP(0);

    sc[si].name = "video 400x300 @30fps";
    clk_step = 33;
    for (i = 0; i < 10; i++) { render(scroll); photo(500, 300, 400, 300); STEP(0); }
    clk_step = 150;
    si++;

    sc[si].name = "full-screen change";
    for (i = 0; i < 6; i++) { theme ^= 1; render(scroll + i * 400); STEP(0); }
    si++;

    sc[si].name = "menu open/close x10";
    for (i = 0; i < 10; i++) {
        render(scroll); menu(300, 22, 260, 400); STEP(0);
        render(scroll); STEP(0);
    }
    si++;

    sc[si].name = "app switch A<->B x10";
    for (i = 0; i < 20; i++) { theme = i & 1; render(i & 1 ? 9000 : scroll); STEP(0); }
    theme = 0;
    si++;

    sc[si].name = "caret blink x20";
    for (i = 0; i < 20; i++) { render(scroll); caret(i & 1); STEP(0); }
    si++;

    printf("depth %d, cache %d slots%s:\n", depth, slots, pal ? ", palette" : "");
    for (i = 0; i < si; i++) {
        printf("  %-24s %3d fr  avg %7.1f KB wire  (%6.1f KB changed px)  copies %3d  hits %5d  stores %5d  dec %.2f ms\n",
               sc[i].name, sc[i].frames, sc[i].bytes / sc[i].frames / 1024.0,
               sc[i].raw / sc[i].frames / 1024.0,
               sc[i].copies, sc[i].hits, sc[i].stores, sc[i].dec_ms / sc[i].frames);
    }

    /* ---- fuzz: corrupt real frames, decoder must reject or survive ---- */
    {
        int k, rejected = 0;
        size_t cap = 0; uint8_t *buf = NULL;
        render(0); g4enc_force_full(e);
        for (k = 0; k < 3000; k++) {
            const uint8_t *msg; size_t n; g4_enc_stats st;
            if (k % 100 == 0) { theme ^= 1; render(k * 3); g4enc_ingest_bgra(e, bgra, W * 4); }
            else { lineseed[k % 50] += 3; render(k % 7 * LINE_H); g4enc_ingest_bgra(e, bgra, W * 4); }
            n = g4enc_encode(e, ++fid, &msg, &st);
            if (!n) continue;
            if (n > cap) { cap = n; buf = (uint8_t *)realloc(buf, cap); }
            memcpy(buf, msg, n);
            /* real decode keeps fb in sync; corrupted decode goes to a scratch decoder */
            g4dec_frame(&d, msg + G4_HDR_SIZE, n - G4_HDR_SIZE, NULL);
            {
                uint8_t *fb2 = (uint8_t *)malloc((size_t)W * H * bpp);
                g4_decoder d2; int flips = 1 + (int)(rnd() % 8), f;
                size_t len = n - G4_HDR_SIZE;
                g4dec_init(&d2, fb2, W, H, depth);
                g4dec_enable_cache(&d2, slots);
                for (f = 0; f < flips; f++) buf[G4_HDR_SIZE + rnd() % len] ^= (uint8_t)(1u << (rnd() % 8));
                if (rnd() % 4 == 0) len = rnd() % len;
                if (g4dec_frame(&d2, buf + G4_HDR_SIZE, len, NULL)) rejected++;
                g4dec_free(&d2); free(fb2);
            }
        }
        printf("  fuzz: 3000 corrupted frames survived (%d rejected as malformed)\n", rejected);
        free(buf);
    }

    g4dec_free(&d); free(fb); g4enc_destroy(e);
    return fails;
}

static int lz4_selftest(void)
{
    static uint8_t a[300000], c[310000], b[300000];
    int t, fails = 0;
    for (t = 0; t < 200; t++) {
        size_t n = rnd() % sizeof a, i, cl;
        int mode = t % 4;
        for (i = 0; i < n; i++)
            a[i] = mode == 0 ? (uint8_t)rnd() : mode == 1 ? (uint8_t)(i % 4 == 0 ? 255 : 30)
                 : mode == 2 ? (uint8_t)((i / 97) & 3) : (uint8_t)(rnd() % 3);
        cl = g4_lz4_compress(a, n, c, sizeof c);
        if (!cl || g4_lz4_decompress(c, cl, b, n) || memcmp(a, b, n)) { printf("lz4 fail n=%zu mode=%d\n", n, mode); fails++; }
    }
    printf("lz4: 200 round trips %s\n", fails ? "FAILED" : "ok");
    return fails;
}

/* 4:2:2 video path: the client must always equal the encoder's model, and
   once the video stops everything must become exact again */
static int one_yuv_d(int w, int h, int with_cache, int half, int depth)
{
    g4_encoder *e = g4enc_create(w, h, depth);
    int bpp = depth == 16 ? 2 : 4;
    uint8_t *fb = (uint8_t *)calloc((size_t)w * h, (size_t)bpp);
    uint8_t *src = (uint8_t *)malloc((size_t)w * h * 4);
    g4_decoder d;
    uint32_t fid = 0, t = 5000;
    int i, fails = 0, x, y, yuvs = 0, refreshes = 0, fuzzed = 0;
    double vbytes = 0;
    g4dec_init(&d, fb, w, h, depth);
    if (with_cache) { g4dec_enable_cache(&d, 512); g4enc_enable_cache(e, 512); }
    g4enc_set_yuv(e, 1);
    g4enc_set_yuv_half(e, half);

#define YSTEP(expect_exact) do {                                                     \
        const uint8_t *msg; size_t n; g4_enc_stats st;                                \
        g4enc_ingest_bgra(e, src, (size_t)w * 4); g4enc_set_time(e, t);               \
        n = g4enc_encode(e, ++fid, &msg, &st);                                        \
        yuvs += st.yuvs; refreshes += st.refreshes; if (st.yuvs) vbytes += n;         \
        if (n) {                                                                       \
            int rc = g4dec_frame(&d, msg + G4_HDR_SIZE, n - G4_HDR_SIZE, NULL);       \
            if (rc) { printf("yuv %dx%d: decode error %d\n", w, h, rc); fails++; }    \
            if (fuzzed < 300) {                                                        \
                uint8_t *buf = (uint8_t *)malloc(n), *fb2 = (uint8_t *)calloc((size_t)w * h, (size_t)bpp); \
                g4_decoder d2; int k;                                                  \
                memcpy(buf, msg, n);                                                   \
                for (k = 0; k < 6; k++) buf[G4_HDR_SIZE + rnd() % (n - G4_HDR_SIZE)] ^= (uint8_t)(1 + rnd() % 255); \
                g4dec_init(&d2, fb2, w, h, depth); if (with_cache) g4dec_enable_cache(&d2, 512); \
                g4dec_frame(&d2, buf + G4_HDR_SIZE, n - G4_HDR_SIZE, NULL);           \
                g4dec_free(&d2); free(fb2); free(buf); fuzzed++;                       \
            }                                                                          \
        }                                                                              \
        if (memcmp(fb, g4enc_model(e), (size_t)w * h * bpp)) {                         \
            printf("yuv %dx%d frame %u: client != model\n", w, h, fid); fails++; }    \
        if ((expect_exact) && memcmp(fb, g4enc_current(e), (size_t)w * h * bpp)) {    \
            printf("yuv %dx%d frame %u: not exact after refresh\n", w, h, fid); fails++; } \
    } while (0)

    /* desktop-ish background */
    for (y = 0; y < h; y++) for (x = 0; x < w; x++) {
        uint8_t *q = src + ((size_t)y * w + x) * 4;
        q[0] = (uint8_t)(x * 3); q[1] = (uint8_t)(y * 2); q[2] = (uint8_t)((x ^ y) & 255); q[3] = 255;
    }
    YSTEP(1);
    /* video in the middle at 30 fps, text changing elsewhere now and then */
    for (i = 0; i < 40; i++) {
        int vx = w / 5 + 1, vy = h / 5, vw = w * 3 / 5, vh = h * 3 / 5;
        for (y = vy; y < vy + vh; y++) for (x = vx; x < vx + vw; x++) {
            uint8_t *q = src + ((size_t)y * w + x) * 4;
            q[0] = (uint8_t)(rnd()); q[1] = (uint8_t)(x + i * 5); q[2] = (uint8_t)(y * 3 + i); q[3] = 255;
        }
        if (i % 7 == 0) { uint8_t *q = src + 4 * (size_t)(i % w); q[0] ^= 0x55; }   /* "caret" */
        t += 33;
        YSTEP(0);
    }
    /* video stops: within the refresh window nothing is resent, then it's exact */
    {
        int due = g4enc_refresh_due(e, t);
        if (due < 0) { printf("yuv %dx%d: no refresh pending after video\n", w, h); fails++; }
    }
    t += 100; YSTEP(0);
    t += 400; YSTEP(1);
    if (g4enc_refresh_due(e, t) >= 0) { printf("yuv %dx%d: refresh still pending\n", w, h); fails++; }
    if (!yuvs || !refreshes) { printf("yuv %dx%d: video path not exercised (yuv %d, refresh %d)\n", w, h, yuvs, refreshes); fails++; }

    /* off again: everything lossless */
    g4enc_set_yuv(e, 0);
    for (i = 0; i < 5; i++) { src[(size_t)(h / 2) * w * 4 + 4 * (size_t)i] ^= 0x33; t += 33; YSTEP(1); }

    printf("yuv %dx%d %d-bit%s%s: %d video rects, %d tiles refreshed, avg video frame %.0f KB, %s\n", w, h, depth,
           with_cache ? " +cache" : "", half ? " half-res" : "", yuvs, refreshes, yuvs ? vbytes / 1024 / 40 : 0.0, fails ? "FAILED" : "ok");
#undef YSTEP
    g4dec_free(&d); free(fb); free(src); g4enc_destroy(e);
    return fails;
}

/* dirty-rect ingestion: only the rects that changed are converted and
   compared; the client must still match the true screen exactly */
static int one_yuv(int w, int h, int with_cache, int half) { return one_yuv_d(w, h, with_cache, half, 32); }

/* video on a thousands-of-colours screen must look like the millions-of-
   colours result packed to 16 bits (it starts from 5-bit pixels, so not
   bit-identical): measured per channel in 5-bit steps */
static int yuv16_like_32(int half)
{
    int w = 320, h = 240, depth, i, x, y, fails = 0;
    uint8_t *src = (uint8_t *)malloc((size_t)w * h * 4), *fb32 = (uint8_t *)calloc((size_t)w * h, 4), *fb16 = (uint8_t *)calloc((size_t)w * h, 2);
    double sum = 0; long n = 0; int worst = 0, yuvs16 = 0;
    g4_encoder *e[2]; g4_decoder d[2];
    for (depth = 0; depth < 2; depth++) {
        e[depth] = g4enc_create(w, h, depth ? 16 : 32);
        g4dec_init(&d[depth], depth ? fb16 : fb32, w, h, depth ? 16 : 32);
        g4enc_set_yuv(e[depth], 1); g4enc_set_yuv_half(e[depth], half);
    }
    for (i = 0; i < 30; i++) {                                   /* a smooth moving picture */
        for (y = 0; y < h; y++) for (x = 0; x < w; x++) {
            uint8_t *q = src + ((size_t)y * w + x) * 4;
            q[0] = (uint8_t)(x + i * 7); q[1] = (uint8_t)(y * 2 + i * 3); q[2] = (uint8_t)((x + y) / 2 + i * 5); q[3] = 255;
        }
        for (depth = 0; depth < 2; depth++) {
            const uint8_t *msg; size_t len; g4_enc_stats st;
            g4enc_ingest_bgra(e[depth], src, (size_t)w * 4); g4enc_set_time(e[depth], (uint32_t)(5000 + i * 33));
            len = g4enc_encode(e[depth], (uint32_t)i + 1, &msg, &st);
            if (depth) yuvs16 += st.yuvs;
            if (len && g4dec_frame(&d[depth], msg + G4_HDR_SIZE, len - G4_HDR_SIZE, NULL)) { printf("yuv16: decode error\n"); fails++; }
        }
        if (memcmp(fb16, g4enc_model(e[1]), (size_t)w * h * 2)) { printf("yuv16: client != model\n"); fails++; break; }
    }
    for (i = 0; i < w * h; i++) {                                /* last frame: 16-bit vs 32-bit packed */
        unsigned v = ((unsigned)fb16[2 * i] << 8) | fb16[2 * i + 1], c;
        for (c = 0; c < 3; c++) {
            int a = (int)((v >> (10 - 5 * c)) & 31), b = fb32[4 * i + 1 + c] >> 3, dd = abs(a - b);
            sum += dd; n++; if (dd > worst) worst = dd;
        }
    }
    printf("16-bit video%s vs 32-bit: mean difference %.2f, worst %d (5-bit steps), %d video rects, %s\n",
           half ? " (half-res)" : "", sum / n, worst, yuvs16, (sum / n > 1.0 || worst > 6 || !yuvs16 || fails) ? "FAILED" : "ok");
    if (sum / n > 1.0 || worst > 6 || !yuvs16) fails++;
    for (depth = 0; depth < 2; depth++) { g4dec_free(&d[depth]); g4enc_destroy(e[depth]); }
    free(src); free(fb32); free(fb16);
    return fails;
}

static int run_rects(int depth, int yuv)
{
    g4_encoder *e = g4enc_create(W, H, depth), *ref = g4enc_create(W, H, depth);
    int bpp = depth == 16 ? 2 : 4, i, k, fails = 0;
    uint8_t *fb = (uint8_t *)calloc((size_t)W * H, bpp);
    g4_decoder d;
    uint32_t fid = 0, t = 1000;
    double bytes = 0;
    g4dec_init(&d, fb, W, H, depth);
    g4dec_enable_cache(&d, 1024); g4enc_enable_cache(e, 1024); g4enc_set_palette(e, 1);
    g4enc_set_yuv(e, yuv);
    for (i = 0; i < NLINES; i++) lineseed[i] = (uint32_t)i * 7919u + 17;
    theme = 0; render(0);
    g4enc_ingest_bgra(e, bgra, W * 4);                 /* first frame: everything */
    for (i = 0; i < 160; i++) {
        const uint8_t *msg; size_t n; g4_enc_stats st;
        int nr = 1 + (int)(rnd() % 4);
        if (i == 60) { render(3 * LINE_H); g4enc_ingest_bgra_rect(e, bgra, W * 4, 0, 0, W, H);   /* scroll (render repaints all) */
                       g4enc_add_hint(e, WX, WY, WW, WH); }
        for (k = 0; k < nr; k++) {
            int rx = (int)(rnd() % (W - 40)), ry = (int)(rnd() % (H - 40));
            int rw = 1 + (int)(rnd() % 300), rh = 1 + (int)(rnd() % 200);
            if (i >= 100 && i < 130 && k == 0) { rx = 300; ry = 200; rw = 320; rh = 240; photo(rx, ry, rw, rh); }  /* video */
            else {
                int x, y, c = (int)(rnd() & 255);
                if (rx + rw > W) rw = W - rx;
                if (ry + rh > H) rh = H - ry;
                for (y = ry; y < ry + rh; y++) for (x = rx; x < rx + rw; x++) if ((x ^ y) & 1) px(x, y, c, 255 - c, (c * 3) & 255);
            }
            g4enc_ingest_bgra_rect(e, bgra, W * 4, rx, ry, rw, rh);
        }
        if (i % 50 == 49) g4enc_ingest_bgra(e, bgra, W * 4);   /* periodic full check */
        t += 33; g4enc_set_time(e, t);
        n = g4enc_encode(e, ++fid, &msg, &st);
        bytes += n;
        if (n && g4dec_frame(&d, msg + G4_HDR_SIZE, n - G4_HDR_SIZE, NULL)) { printf("rects: decode error\n"); fails++; }
        g4enc_ingest_bgra(ref, bgra, W * 4);
        if (memcmp(g4enc_current(e), g4enc_current(ref), (size_t)W * H * bpp)) { printf("rects frame %d: current != screen\n", i); fails++; break; }
        if (memcmp(fb, g4enc_model(e), (size_t)W * H * bpp)) { printf("rects frame %d: client != model\n", i); fails++; break; }
    }
    /* video stopped: refresh makes it exact */
    { const uint8_t *msg; size_t n; g4_enc_stats st;
      t += 500; g4enc_set_time(e, t); n = g4enc_encode(e, ++fid, &msg, &st);
      if (n) g4dec_frame(&d, msg + G4_HDR_SIZE, n - G4_HDR_SIZE, NULL);
      if (memcmp(fb, g4enc_current(ref), (size_t)W * H * bpp)) { printf("rects: not exact at the end\n"); fails++; } }
    printf("dirty rects, depth %d%s: 160 frames, %.0f KB total, %s\n", depth, yuv ? " +video" : "", bytes / 1024, fails ? "FAILED" : "ok");
    g4dec_free(&d); free(fb); g4enc_destroy(e); g4enc_destroy(ref);
    return fails;
}

/* fast scrolling (60 fps) and window dragging with video modes on must
   stay lossless: they change every frame but aren't video */
static int scroll_not_video(void)
{
    g4_encoder *e = g4enc_create(W, H, 32);
    uint8_t *fb = (uint8_t *)calloc((size_t)W * H, 4);
    g4_decoder d;
    uint32_t fid = 0, t = 1000, yuvs = 0;
    int i, fails = 0, scroll = 0;
    g4dec_init(&d, fb, W, H, 32);
    g4enc_set_yuv(e, 1); g4enc_set_yuv_half(e, 1); g4enc_set_palette(e, 1);
    for (i = 0; i < NLINES; i++) lineseed[i] = (uint32_t)i * 7919u + 17;
    for (i = 0; i < 90; i++) {
        const uint8_t *msg; size_t n; g4_enc_stats st;
        if (i < 30) { scroll += 23; render_browser(scroll); }              /* scroll, hint below */
        else if (i < 60) { scroll += 11; render_browser(scroll); }         /* scroll, no hint */
        else render_window(100 + (i - 60) * 19, 120 + (i - 60) * 7, 0);   /* drag */
        g4enc_ingest_bgra(e, bgra, W * 4);
        t += 16; g4enc_set_time(e, t);
        if (i < 30) g4enc_add_hint(e, WX, WY, WW, WH);
        n = g4enc_encode(e, ++fid, &msg, &st);
        yuvs += st.yuvs;
        if (n && g4dec_frame(&d, msg + G4_HDR_SIZE, n - G4_HDR_SIZE, NULL)) { printf("scroll/video: decode error\n"); fails++; }
        if (memcmp(fb, g4enc_current(e), (size_t)W * H * 4)) { printf("scroll/video: frame %d not exact\n", i); fails++; break; }
    }
    printf("fast scroll + drag with video modes on: %u video rects (want 0), %s\n", yuvs, yuvs || fails ? "FAILED" : "ok");
    g4dec_free(&d); free(fb); g4enc_destroy(e);
    return fails + (yuvs != 0);
}

static int run_yuv(void)
{
    int fails = 0, k;
    /* the colour maths must round-trip greys exactly and stay close otherwise */
    for (k = 0; k < 256; k++) {
        uint8_t a[4] = { 255, (uint8_t)k, (uint8_t)k, (uint8_t)k }, o[4], r0[4], r1[4];
        g4_yuv_from_pair(a, a, o); g4_yuv_to_pair(o, r0, r1);
        if (abs(r0[1] - k) > 1 || abs(r0[2] - k) > 1 || abs(r0[3] - k) > 1) { printf("yuv grey %d -> %d,%d,%d\n", k, r0[1], r0[2], r0[3]); fails++; break; }
    }
    fails += scroll_not_video();
    fails += one_yuv(W, H, 1, 0);
    fails += one_yuv(W, H, 0, 0);
    fails += one_yuv(101, 67, 1, 0);     /* odd width: last pixel paired with itself */
    fails += one_yuv(W, H, 1, 1);        /* half-resolution video */
    fails += one_yuv(W, H, 0, 1);
    fails += one_yuv(101, 67, 1, 1);     /* odd sizes at half resolution */
    fails += one_yuv(103, 69, 0, 1);
    /* thousands of colours (0.15: a Twentieth Anniversary Mac) */
    fails += one_yuv_d(W, H, 1, 0, 16);
    fails += one_yuv_d(W, H, 0, 1, 16);
    fails += one_yuv_d(101, 67, 1, 1, 16);
    fails += one_yuv_d(103, 69, 0, 0, 16);
    fails += yuv16_like_32(0);
    fails += yuv16_like_32(1);
    return fails;
}

/* sound: 2 s of a chord with some noise, in 20 ms packets that each decode
   on their own; quality (signal to noise) and rejecting bad packets */
static int run_audio(void)
{
    enum { RATE = 48000, N = 960, PKTS = 100 };
    static int16_t in[N * 2], out[G4_AUDIO_MAX_FRAMES * 2];
    static uint8_t pkt[G4_AUDIO_HDR + 2 * (4 + N / 2)];
    g4_adpcm_state st[2] = { { 0, 0 }, { 0, 0 } };
    double sig = 0, err = 0;
    unsigned seed = 1, rate, ch, k, i;
    int fails = 0;
    FILE *dump = getenv("AUDIO_DUMP") ? fopen(getenv("AUDIO_DUMP"), "wb") : NULL;
    long t = 0;
    for (k = 0; k < PKTS; k++) {
        size_t bl;
        int f;
        for (i = 0; i < N; i++, t++) {
            double v = 6000 * sin(2 * M_PI * 220 * t / RATE) + 4000 * sin(2 * M_PI * 330 * t / RATE)
                     + 3000 * sin(2 * M_PI * 1760 * t / RATE);
            seed = seed * 1103515245u + 12345u;
            in[2 * i] = (int16_t)(v + (int)((seed >> 16) % 600) - 300);
            in[2 * i + 1] = (int16_t)(-v * 0.7);
        }
        g4_put32(pkt, k); g4_put32(pkt + 4, RATE); g4_put16(pkt + 8, N); pkt[10] = 2; pkt[11] = G4_AUDIO_ADPCM;
        bl = g4_adpcm_encode(st, in, N, 2, pkt + G4_AUDIO_HDR);
        if (bl != 2 * (4 + N / 2)) { printf("audio: encoded %u bytes, expected %u\n", (unsigned)bl, 2 * (4 + N / 2)); return 1; }
        if (dump) { fwrite(pkt, 1, sizeof pkt, dump); fwrite(in, sizeof in[0], N * 2, dump); }
        f = g4_audio_decode(pkt, sizeof pkt, out, G4_AUDIO_MAX_FRAMES, &rate, &ch);
        if (f != N || rate != RATE || ch != 2) { printf("audio: decode gave %d frames %u Hz %u ch\n", f, rate, ch); return 1; }
        for (i = 0; i < N * 2; i++) { double d = (double)in[i] - out[i]; sig += (double)in[i] * in[i]; err += d * d; }
    }
    if (dump) fclose(dump);
    {
        double snr = 10 * log10(sig / (err > 0 ? err : 1));
        printf("audio: %d packets of %d frames, %u bytes each (%.0f KB/s), SNR %.1f dB\n",
               PKTS, N, (unsigned)sizeof pkt, sizeof pkt * 50 / 1024.0, snr);
        if (snr < 25) { printf("audio: quality too low\n"); fails++; }
    }
    /* bad packets are refused, not crashed on */
    if (g4_audio_decode(pkt, sizeof pkt - 1, out, G4_AUDIO_MAX_FRAMES, &rate, &ch) != -1) { printf("audio: short packet accepted\n"); fails++; }
    pkt[11] = 9;
    if (g4_audio_decode(pkt, sizeof pkt, out, G4_AUDIO_MAX_FRAMES, &rate, &ch) != -1) { printf("audio: bad format accepted\n"); fails++; }
    pkt[11] = G4_AUDIO_ADPCM; pkt[G4_AUDIO_HDR + 2] = 120;
    if (g4_audio_decode(pkt, sizeof pkt, out, G4_AUDIO_MAX_FRAMES, &rate, &ch) != -1) { printf("audio: bad step index accepted\n"); fails++; }
    pkt[G4_AUDIO_HDR + 2] = 0;
    if (g4_audio_decode(pkt, sizeof pkt, out, N - 2, &rate, &ch) != -1) { printf("audio: too many frames accepted\n"); fails++; }
    return fails;
}

int main(int argc, char **argv)
{
    int fails = lz4_selftest();
    if (argc > 1 && !strcmp(argv[1], "audio")) {
        fails += run_audio();
        printf(fails ? "\nFAILED (%d)\n" : "\nALL TESTS PASSED\n", fails);
        return fails != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "yuv")) {          /* just the video path + dirty rects */
        fails += run_yuv();
        fails += run_rects(32, 0); fails += run_rects(32, 1); fails += run_rects(16, 0); fails += run_rects(16, 1);
        printf(fails ? "\nFAILED (%d)\n" : "\nALL TESTS PASSED\n", fails);
        return fails != 0;
    }
    fails += run(32, 0, 0);
    fails += run(32, 0, 1);
    fails += run(32, G4_DEFAULT_SLOTS, 1);
    fails += run(16, G4_DEFAULT_SLOTS, 0);
    fails += run(16, G4_DEFAULT_SLOTS, 1);
    fails += run_yuv();
    fails += run_rects(32, 0); fails += run_rects(32, 1); fails += run_rects(16, 0); fails += run_rects(16, 1);
    fails += run_audio();
    printf(fails ? "\nFAILED (%d)\n" : "\nALL TESTS PASSED\n", fails);
    return fails != 0;
}
