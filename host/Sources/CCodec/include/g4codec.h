/*
 * g4codec.h — wire protocol + codec shared by the M1 host and the iMac G4 client.
 *
 * Design rules (all chosen to keep the 800 MHz G4 doing as little as possible):
 *   - Every multi-byte header field is BIG-ENDIAN (the G4's native order).
 *   - Pixels travel in the exact layout Tiger's OpenGL fast path wants, so the
 *     G4 never converts a pixel:
 *       depth 32: bytes A,R,G,B  -> GL_BGRA + GL_UNSIGNED_INT_8_8_8_8_REV
 *       depth 16: u16 BE 1-5-5-5 -> GL_BGRA + GL_UNSIGNED_SHORT_1_5_5_5_REV
 *   - The host keeps an exact model of the client's framebuffer and only sends
 *     what differs from it, so skipped/coalesced frames cost nothing.
 *   - Compression is LZ4 (block format): expensive-ish to compress on the M1,
 *     very cheap to decompress on the G4.
 *
 * Plain C99, builds with gcc 4.0 on Mac OS X 10.4 and with clang on macOS 15+.
 */
#ifndef G4CODEC_H
#define G4CODEC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define G4_PORT            5960
#define G4_PROTO_VERSION   2   /* 2: pairing (HELLO v2 + AUTH), PING liveness */
#define G4_HDR_SIZE        8
#define G4_MAX_PAYLOAD     (32u * 1024u * 1024u)

/* message types (header byte 0) */
enum {
    G4_MSG_HELLO        = 1,  /* client -> host */
    G4_MSG_FRAME        = 2,  /* host -> client */
    G4_MSG_CURSOR_POS   = 3,  /* host -> client */
    G4_MSG_CURSOR_SHAPE = 4,  /* host -> client */
    G4_MSG_ACK          = 5,  /* client -> host: frame presented */
    G4_MSG_PING         = 6,  /* host -> client, about once a second */
    G4_MSG_PONG         = 7,
    G4_MSG_AUTH         = 8,  /* host -> client, right after HELLO      */
    G4_MSG_AUTH_OK      = 9,  /* client -> host                         */
    G4_MSG_AUTH_FAIL    = 10, /* client -> host: u32 reason             */
    G4_MSG_SLEEP        = 11, /* host -> client: I'm going to sleep (no payload);
                                 sleep too if set to, and expect Wake-on-LAN */
    /* updating the PowerPC app from the other Mac (app 0.11+) */
    G4_MSG_INFO         = 12, /* client -> host: its app version, ASCII ("0.12") */
    G4_MSG_UPDATE_OFFER = 13, /* host -> client: u32 size, 64-byte SHA-512, version */
    G4_MSG_UPDATE_REQ   = 14, /* client -> host: send it (no payload)            */
    G4_MSG_UPDATE_DATA  = 15, /* host -> client: u32 offset, then bytes          */
    G4_MSG_BRIGHTNESS   = 16, /* host -> client: u16 0..1000, or 0xFFFF = back to its own (0.12+) */
    /* keyboard, mouse and sound (0.13+) */
    G4_MSG_INPUT        = 17, /* client -> host: u32 sequence, events (8 bytes each),
                                 then a 16-byte MAC (g4_input_mac) over all before it */
    G4_MSG_INPUT_ON     = 18, /* host -> client: u8 1 = send me your keyboard and mouse
                                 while you show my screen, 0 = stop */
    G4_MSG_AUDIO        = 19, /* host -> client: a packet of sound (G4_AUDIO_*) */
    G4_MSG_STATS        = 20, /* client -> host: its performance, ASCII, every 5 s
                                 while showing (decode, GPU wait, upload ms...) */
    /* diagnostics (0.15+, only with clients that set G4_HELLO_FLAG_DIAG) */
    G4_MSG_LOG          = 21, /* client -> host: new lines of its log, UTF-8 (<= 16 KB) */
    G4_MSG_DIAG         = 22, /* host -> client: u8 G4_DIAG_* op, then its arguments */
    G4_MSG_SNAPSHOT     = 23  /* client -> host: what it holds (answer to G4_DIAG_SNAPSHOT):
                                 u32 request id, u16 w, u16 h, u8 step, u8 bpp, u16 0,
                                 then w*h pixels in wire format: the framebuffer
                                 pixel at (x*step, y*step) for each x < w, y < h */
};

/* G4_MSG_DIAG ops */
#define G4_DIAG_LOGS      1   /* + u8 on: send me your log (G4_MSG_LOG), or stop */
#define G4_DIAG_SNAPSHOT  2   /* + u32 request id, u8 step: send G4_MSG_SNAPSHOT */
#define G4_DIAG_BENCH     3   /* measure decoding and drawing here; results go to the log */
#define G4_LOG_MAX        16384
#define G4_SNAPSHOT_HDR   12

/* G4_MSG_INPUT events, 8 bytes: kind, then fields (big-endian, rest zero).
   Key codes are Mac virtual key codes, the same from Tiger to today. */
#define G4_INPUT_EVENT_LEN  8
#define G4_INPUT_MAC_LEN    16
#define G4_INPUT_MAX_EVENTS 64
enum {
    G4_IN_MOUSE  = 1,   /* [1] buttons (bit 0 left, 1 right, 2 middle), [2] i16 x, [4] i16 y:
                           the pointer in the client's pixels (0,0 = top left) */
    G4_IN_KEY    = 2,   /* [1] key code, [2] 1 = down, 0 = up */
    G4_IN_SCROLL = 3    /* [2] i16 dy, [4] i16 dx, in tenths of a line (+ = up / left) */
};

/* G4_MSG_AUDIO: u32 sequence, u32 sample rate, u16 frames (even), u8 channels
   (1 or 2), u8 format (G4_AUDIO_ADPCM); then per channel: i16 predictor,
   u8 step index, u8 0, frames/2 bytes of 4-bit IMA ADPCM codes (first
   sample in the low nibble). Each packet decodes on its own. */
#define G4_AUDIO_HDR        12
#define G4_AUDIO_ADPCM      1
#define G4_AUDIO_MAX_FRAMES 4096

/* AUTH_FAIL reasons */
#define G4_AUTH_UNKNOWN_HOST  1   /* not paired with this host (or bad proof) */
#define G4_AUTH_DECLINED      2   /* the user declined pairing on the PowerPC Mac */

/* AUTH modes */
#define G4_AUTH_KNOWN  1          /* + 32-byte host tag                     */
#define G4_AUTH_PAIR   2          /* + 32-byte host public key (pairing)    */
/* AUTH byte 1: flags (older PowerPC apps ignore it) */
#define G4_AUTH_FLAG_NOSCREEN 0x01 /* the host has no screen to show the code on:
                                      the person at the PowerPC Mac decides alone */

/* sizes of the v2 handshake messages' payloads */
#define G4_HELLO_V2_LEN  80
#define G4_AUTH_LEN      68
#define G4_AUTH_OK_LEN   32

/* rect kinds inside a FRAME */
enum {
    G4_RECT_FILL  = 1,  /* + u32 colour (depth16: low 16 bits)   */
    G4_RECT_RAW   = 2,  /* + w*h*bpp pixel bytes                  */
    G4_RECT_LZ4   = 3,  /* + u32 clen + clen bytes (LZ4 block)    */
    G4_RECT_COPY  = 4,  /* + u16 srcx, u16 srcy (dst = x,y)       */
    G4_RECT_CACHE = 5,  /* + u16 slot: paint cached tile at x,y   */
    G4_RECT_STORE = 6,  /* + u16 slot: save fb tile at x,y        */
    G4_RECT_YUV   = 7   /* + u32 clen, then 4:2:2 video data: LZ4 block
                           (clen > 0) or raw (clen == 0). Per row, pairs of
                           pixels as Cb,Y0,Cr,Y1 (an odd last pixel is paired
                           with itself). depth 32 only; both sides turn it back
                           into RGB with the same integer maths (g4_yuv_*). */
    ,G4_RECT_PAL  = 9   /* u8 bits (1, 2, 4 or 8), u8 colours-1, the colours
                           (bpp bytes each, as in RAW), u32 clen, then per row
                           ceil(w*bits/8) bytes of colour indices, high bits
                           first: LZ4 block (clen > 0) or raw (clen == 0).
                           Text and interface areas use few colours. Only
                           when the client set G4_HELLO_FLAG_PAL. */
    ,G4_RECT_YUVH = 8   /* + u32 clen, then a half-resolution 4:2:2 picture of
                           the rect, ((w+1)/2) x ((h+1)/2), laid out like
                           G4_RECT_YUV. The client doubles it back to w x h
                           (g4_yuvh_paint: in-between pixels are averages).
                           Video only, when the client set G4_HELLO_FLAG_YUVH. */
};

/* HELLO flags (byte 11), set by the client */
#define G4_HELLO_FLAG_YUV   0x01   /* client can decode G4_RECT_YUV */
#define G4_HELLO_FLAG_AUTH  0x02   /* HELLO v2: client id, nonce and key follow; AUTH required */
#define G4_HELLO_FLAG_YUVH  0x04   /* client can decode G4_RECT_YUVH (half-resolution video) */
#define G4_HELLO_FLAG_PAL   0x10   /* client can decode G4_RECT_PAL */
#define G4_HELLO_FLAG_SLEEP 0x08   /* client sleeps on G4_MSG_SLEEP; HELLO is 6 bytes longer:
                                      its Ethernet address (for Wake-on-LAN) at offset 80 */
#define G4_HELLO_MAC_LEN    (G4_HELLO_V2_LEN + 6)
#define G4_HELLO_FLAG_INPUT 0x20   /* client can send its keyboard and mouse (G4_MSG_INPUT) */
#define G4_HELLO_FLAG_AUDIO 0x40   /* client can play sound (G4_MSG_AUDIO) */
#define G4_HELLO_FLAG_DIAG  0x80   /* client understands G4_MSG_DIAG (0.15+) */

/* tile cache: 32x32 tiles the client keeps so content it has seen before
   (menus closing, switching apps back, caret blink) costs 12 bytes */
#define G4_TILE             32
#define G4_DEFAULT_SLOTS    2048
#define G4_MAX_SLOTS        8192

/*
 * Message header: u8 type, u8 0, u16 0, u32 payload length (BE).
 *
 * HELLO   : 'G','4','D','P', u16 version, u16 width, u16 height,
 *           u8 depth (16|32), u8 flags, u16 cache slots,
 *           u16 physical width in mm (0 = unknown)              (16 bytes)
 *           v2 (flag AUTH): + client id[16], client nonce[16],
 *           client X25519 public key[32] (used only when pairing) (80 bytes)
 * AUTH    : u8 mode, u8 0, u16 0, host id[16], host nonce[16],
 *           mode KNOWN: host tag[32]; mode PAIR: host public key[32]  (68 bytes)
 * AUTH_OK : client tag[32]. The host sends nothing else (no FRAME) before it
 *           has verified AUTH_OK; the client accepts nothing else before AUTH.
 * FRAME   : u32 frame_id, u16 nrects, u16 0, then rects:
 *           u8 kind, u8 0, u16 x, u16 y, u16 w, u16 h, <kind data>
 *           Rects are applied in order (COPYs always come first).
 * CURSOR_POS  : i16 x, i16 y, u8 visible, u8 0, u16 0      (8 bytes)
 * CURSOR_SHAPE: u16 w, u16 h, u16 hotx, u16 hoty, then w*h*4 bytes of
 *               premultiplied A,R,G,B
 * ACK     : u32 frame_id
 * PING/PONG: u32 token
 */

/* ---------- byte helpers (endian-independent) ---------- */
static inline void g4_put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void g4_put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static inline uint32_t g4_get16(const uint8_t *p) { return ((uint32_t)p[0] << 8) | p[1]; }
static inline uint32_t g4_get32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline void g4_put_header(uint8_t *p, int type, uint32_t len) {
    p[0] = (uint8_t)type; p[1] = 0; p[2] = 0; p[3] = 0; g4_put32(p + 4, len);
}

/* ---------- LZ4 block format ---------- */
size_t g4_lz4_bound(size_t n);
/* returns compressed size, or 0 if it would not fit in cap */
size_t g4_lz4_compress(const uint8_t *src, size_t n, uint8_t *dst, size_t cap);
/* returns 0 on success (exactly dlen bytes produced), -1 on malformed input */
int    g4_lz4_decompress(const uint8_t *src, size_t slen, uint8_t *dst, size_t dlen);

/* ---------- encoder (host side) ---------- */
typedef struct g4_encoder g4_encoder;

typedef struct {
    uint32_t rects, fills, raws, lz4s, copies, cache_hits, cache_stores;
    uint32_t yuvs;           /* video rects sent as 4:2:2               */
    uint32_t refreshes;      /* tiles resent losslessly after video stopped */
    uint32_t raw_bytes;      /* uncompressed size of changed pixels */
    uint32_t wire_bytes;     /* size of the FRAME message           */
    int32_t  scroll_dy;      /* last detected scroll (0 = none)     */
    uint32_t pals;           /* rects sent as palette + indices     */
    uint32_t video_tiles;    /* changed tiles that are video (sent as 4:2:2 or not) */
} g4_enc_stats;

g4_encoder *g4enc_create(int width, int height, int depth);
void        g4enc_destroy(g4_encoder *e);
/* client state unknown (new connection): next encode sends everything and
   the tile cache starts empty */
void        g4enc_force_full(g4_encoder *e);
/* wall-clock milliseconds before each encode; lets the cache skip tiles that
   change at video rate. Optional. */
void        g4enc_set_time(g4_encoder *e, uint32_t ms);
/* Send regions that change at video rate as 4:2:2 YCbCr (half the data,
   slightly softer colour). Only when the client advertised
   G4_HELLO_FLAG_YUV and depth is 32. Such tiles are resent losslessly once
   they have been still for a moment (see g4enc_refresh_due). */
void        g4enc_set_yuv(g4_encoder *e, int on);
/* With 4:2:2 on: send video regions at half width and height (a quarter of
   the data; softer while moving). Only if the client set G4_HELLO_FLAG_YUVH.
   Still video sharpens back to lossless the same way. */
void        g4enc_set_yuv_half(g4_encoder *e, int on);
/* send areas with few colours (text, interface) as palette + indices; only
   if the client set G4_HELLO_FLAG_PAL */
void        g4enc_set_palette(g4_encoder *e, int on);
/* ms until a lossless refresh of still video tiles is due (0 = now), or -1
   if none is pending. The host should call g4enc_encode again by then even
   if the screen hasn't changed. */
int         g4enc_refresh_due(const g4_encoder *e, uint32_t now_ms);
/* use a tile cache of `slots` tiles (as advertised by the client); 0 = off */
int         g4enc_enable_cache(g4_encoder *e, int slots);
/* convert a BGRA8888 frame (ScreenCaptureKit layout) into the current frame */
void        g4enc_ingest_bgra(g4_encoder *e, const uint8_t *src, size_t stride);
/* convert only one changed rectangle of the frame at src (same layout as
   above, full-frame pointer). The next encode then compares only the tiles
   touched by ingested rects (plus video tiles due a refresh) instead of the
   whole screen. Call g4enc_ingest_bgra now and then as a safety net. */
void        g4enc_ingest_bgra_rect(g4_encoder *e, const uint8_t *src, size_t stride,
                                   int x, int y, int w, int h);
/* dirty-rect hint (pixels) used for scroll detection; accumulates until encode */
void        g4enc_add_hint(g4_encoder *e, int x, int y, int w, int h);
/*
 * Encode everything that differs between the current frame and the client
 * model. Returns the size of a complete FRAME message (header included) at
 * *out, or 0 if nothing changed. The model is updated as if the client had
 * applied the message. *out stays valid until the next call.
 */
size_t      g4enc_encode(g4_encoder *e, uint32_t frame_id, const uint8_t **out, g4_enc_stats *st);
const uint8_t *g4enc_current(const g4_encoder *e);   /* wire-format current frame */
const uint8_t *g4enc_model(const g4_encoder *e);     /* what the client should hold */

/* pixel helpers for cursor images etc. */
void g4_bgra_to_wire32(const uint8_t *src, uint8_t *dst, size_t npix);

/* ---------- decoder (G4 side) ---------- */
typedef struct {
    uint8_t *fb;            /* width*height*bpp, row-major, top row first */
    int      width, height, bpp;
    size_t   stride;
    uint8_t *scratch;
    size_t   scratch_cap;
    int      dirty_y0, dirty_y1;   /* rows touched since last reset; y1 exclusive */
    uint8_t *dirty_bands;          /* per G4_DIRTY_BAND rows: touched since reset */
    int      nbands;
    uint8_t *cache;                /* slots * 32*32*bpp */
    int      cache_slots;
    /* per band: the columns decoded rects touched, x1 exclusive. A band
       marked dirty some other way can have x1 <= x0: treat it as whole rows. */
    uint16_t *dirty_x0, *dirty_x1;
} g4_decoder;

#define G4_DIRTY_BAND 16

/* 4:2:2 conversion shared by encoder and decoder (exact integer maths) */
void g4_yuv_from_pair(const uint8_t *argb0, const uint8_t *argb1, uint8_t *out4);
void g4_yuv_to_pair(const uint8_t *in4, uint8_t *argb0, uint8_t *argb1);
/* a whole row of w pixels (AltiVec on G4/G5 builds; identical results) */
void g4_yuv_row(const uint8_t *in, uint8_t *out, unsigned w);
/* paint a half-resolution 4:2:2 picture (G4_RECT_YUVH payload) at full size
   w x h into dst (A,R,G,B, row stride `stride`). rows: scratch for two
   ((w+1)/2)-pixel rows (8 * ((w+1)/2) bytes, 4-byte aligned). Encoder and
   decoder both use this, so the encoder's model stays exact. */
void g4_yuvh_paint(const uint8_t *src, unsigned w, unsigned h, uint8_t *dst, size_t stride, uint8_t *rows);
/* the same at 4 (A,R,G,B) or 2 (16-bit wire) bytes per pixel; rows also
   needs 4*w bytes more at 2 */
void g4_yuvh_paint_bpp(const uint8_t *src, unsigned w, unsigned h, uint8_t *dst, size_t stride, uint8_t *rows, int bpp);
int  g4_yuv_simd_available(void);   /* 1 if built with AltiVec */
void g4_yuv_set_simd(int on);       /* default on; for speed comparisons */
int  g4_yuv_get_simd(void);

int  g4dec_init(g4_decoder *d, uint8_t *fb, int width, int height, int depth);   /* 0 ok, -1 bad args / no memory */
int  g4dec_enable_cache(g4_decoder *d, int slots);   /* 0 ok, -1 out of memory */
void g4dec_free(g4_decoder *d);
void g4dec_reset_dirty(g4_decoder *d);
/* apply a FRAME payload (header stripped). 0 = ok, <0 = malformed */
int  g4dec_frame(g4_decoder *d, const uint8_t *p, size_t len, uint32_t *frame_id);

/* IMA ADPCM sound (4 bits a sample). The encoder keeps one state per
   channel across packets; each packet records the state it starts from. */
typedef struct { int pred, index; } g4_adpcm_state;
/* interleaved 16-bit samples -> the per-channel blocks of a G4_MSG_AUDIO
   packet (after its header). frames must be even. Returns bytes written:
   channels * (4 + frames / 2). */
size_t g4_adpcm_encode(g4_adpcm_state *st, const int16_t *in, unsigned frames,
                       unsigned channels, uint8_t *out);
/* a whole G4_MSG_AUDIO payload -> interleaved 16-bit samples (up to
   max_frames). Returns frames decoded, -1 = malformed. rate/channels: out. */
int    g4_audio_decode(const uint8_t *p, size_t len, int16_t *out, unsigned max_frames,
                       unsigned *rate, unsigned *channels);

#ifdef __cplusplus
}
#endif
#endif
