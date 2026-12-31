/* gx.h - interface between the GX command decoder (gx.c, runs on guest threads) and the
 * renderer (video.c, runs on its own thread with the window and OpenGL context). */
#ifndef GX_H
#define GX_H

#include <stdint.h>

#define EFB_WIDTH 640
#define EFB_HEIGHT 528

/* One vertex after CPU transform: clip-space position, both color channels, eight texcoords. */
typedef struct {
    float x, y, z, w;
    float c0[4], c1[4];
    float uv[8][2];
} GxVertex;

typedef enum { GX_PRIM_TRIANGLES, GX_PRIM_LINES, GX_PRIM_POINTS } GxPrimKind;

/* The TEV configuration: everything that decides the generated fragment shader. The renderer
 * caches one GL program per distinct value (compared bytewise, so keep unused fields zeroed). */
typedef struct {
    uint32_t color_env[16]; /* BP 0xC0 + 2i: d, c, b, a, bias, sub, clamp, scale, dest */
    uint32_t alpha_env[16]; /* BP 0xC1 + 2i: swaps, d, c, b, a, bias, sub, clamp, scale, dest */
    uint32_t tref[8];       /* BP 0x28-0x2F: per stage pair texmap, texcoord, enable, channel */
    uint32_t ksel[8];       /* BP 0xF6-0xFD: swap tables and konst selectors */
    uint32_t alpha_cmp;     /* BP 0xF3 compare functions and logic (refs are uniforms) */
    uint8_t nstages;
    uint8_t pad[3];
} GxTevConfig;

/* Render state for one batch. */
typedef struct {
    GxTevConfig tev;
    float konst[4][4];       /* konst colors K0-K3 */
    float reg[4][4];         /* TEV registers PREV, C0, C1, C2 (initial values) */
    float alpha_ref[2];
    uint32_t texture[8];     /* GxTexture id per texture map, 0 = none */
    uint8_t wrap_s[8], wrap_t[8], linear[8];
    uint8_t blend_enable, blend_src, blend_dst, blend_sub, logic_op;
    uint8_t color_update, alpha_update;
    uint8_t z_enable, z_func, z_update;
    uint8_t cull;            /* 0 none, 1 front (cw), 2 back (ccw), 3 all */
    uint16_t scissor[4];     /* x0, y0, x1, y1 in EFB pixels (inclusive) */
} GxState;

typedef struct {
    GxState state;
    GxPrimKind kind;
    uint32_t serial;        /* render-state serial (gx.c): equal serial means equal state */
    uint32_t first, count;  /* into the frame's vertex array */
    uint8_t skip;           /* not shown (another player's view, gx_hide) */
} GxBatch;

typedef struct {
    uint32_t id, width, height;
    uint8_t *rgba;           /* width*height*4, owned by the frame until uploaded */
} GxTextureUpload;

/* EFB clears requested by copies: applied before batches with index >= at_batch. */
typedef struct {
    uint32_t at_batch, seq;  /* seq orders clears and copies at the same batch */
    float color[4];
    float depth;
    uint8_t clear_color, clear_depth;
    uint8_t skip;            /* (as GxBatch.skip) */
} GxClear;

/* EFB copies to texture done on the GPU: before batch at_batch, the renderer converts the EFB
 * rectangle into texture `id` (out_w x out_h), as the GX texture the copy format stores would
 * decode. The pixels never go through guest memory. */
typedef struct {
    uint32_t at_batch, seq, id;
    uint16_t x, y, w, h;     /* EFB source rectangle */
    uint16_t out_w, out_h;
    uint8_t fmt, half, intensity;
} GxEfbCopy;

typedef struct GxFrame {
    GxVertex *verts;
    uint32_t nverts, cap_verts;
    GxBatch *batches;
    uint32_t nbatches, cap_batches;
    GxTextureUpload *uploads;
    uint32_t nuploads, cap_uploads;
    GxClear *clears;
    uint32_t nclears, cap_clears;
    GxEfbCopy *efb_copies;
    uint32_t nefb_copies, cap_efb_copies;
    uint32_t nevents;        /* next clear/copy seq */
    uint16_t copy_rect[4];   /* EFB source rectangle of the XFB copy: x, y, w, h */
    uint32_t number;
    uint8_t drop;            /* not shown: only its texture uploads count (gx_hide(3)) */
    struct GxCopyRequest *copy; /* non-NULL: a mid-frame segment ending in an EFB-to-texture copy */
} GxFrame;

/* An EFB copy to texture: the renderer draws the segment, reads back the rectangle (RGBA8, top
 * row first) into rgba and sets done; the guest thread then encodes it into guest memory. */
typedef struct GxCopyRequest {
    uint32_t x, y, w, h;
    uint8_t *rgba;
    volatile int done;
} GxCopyRequest;
void video_copy_segment(GxFrame *frame); /* takes ownership of frame; returns when copy->done */

/* video.c */
/* Controller state in PADStatus layout (button bits as in the SDK: A 0x100, B 0x200, X 0x400,
 * Y 0x800, START 0x1000, Z 0x10, R 0x20, L 0x40, D-pad left/right/down/up 0x1/0x2/0x4/0x8). */
typedef struct {
    uint16_t buttons;
    int8_t stick_x, stick_y, substick_x, substick_y;
    uint8_t trigger_l, trigger_r;
    int connected;
} PadState;
void video_get_pad(int port, PadState *out);
/* bots.c: computer players in VS matches (SFA_BOTS) */
int bots_active(int port);
int bots_pad(int port, PadState *out, uint32_t now_ms);
void bots_human_input(int port, PadState *in, uint32_t now_ms); /* may clear in (choosing for a bot) */
void video_set_auto_press(int on);
void video_set_auto_keys(const char *list); /* --auto-keys=a,down,start,w,... */
void video_set_auto_play(int on); /* with --auto-press: in a stage, fire and move instead of tapping START */
void video_set_window(int fullscreen, int w, int h); /* before video_start; w, h <= 0 keep the size */
void video_start(int dump_frames);
/* Story pilot picker (video.c): waits for the player's choice; returns the character (0-3), *choice = the
 * highlighted entry in (4 = Random) and the confirmed one out. */
int video_pick_pilot(int mission, int *choice);
int video_pick_pilot_for(int mission, int *choice, int player); /* story co-op: player 1 or 2 picks on their controller */
int video_story_lobby(int mission, int on_foot, int coop, int *choice1, int *choice2); /* before a story mission: join, pilots, ready */
void video_set_keyboard_split(int on); /* keyboard + one controller as two players: 1 keyboard is player 1, 2 the controller is */
void video_menu_hint(const char *msg); /* a line of help over the picture while not empty */
int video_port_buttons(int port);
int video_kbd_or_ctl_press(void); /* keyboard + one controller: 1 the keyboard holds A/START, 2 the controller */
int video_pad_connected(int port);
extern int g_widescreen;
extern int g_tex_upscale; /* automatic texture upscaling: 0/1 off, 2 or 4 (xBR, texscale.c) */ /* 16:9: wider 3D views, shown 4/3 as wide (gx.c, video.c) */
void video_set_msaa(int samples); /* anti-aliasing: 0 off, 2, 4 or 8 samples; before video_start */
void video_set_res_scale(int s); /* internal resolution: 1-6 times, 0 from the window; before video_start */
void video_toast(const char *msg); /* a notice at the top of the window for a few seconds */
void video_submit(GxFrame *frame);  /* takes ownership */
GxFrame *video_new_frame(uint32_t number); /* empty frame, reusing a finished one's arrays */
int video_quit_requested(void);

/* gx.c */
void gx_fifo_write(uint32_t value, int size);  /* a write to the 0xCC008000 pipe */
void gx_sync(void);  /* wait until the GX thread has run everything queued (GXDrawDone) */
void gx_init(void);
void gx_pi_wptr_write(uint32_t v);   /* PI FIFO write pointer (0xCC003014) */
uint32_t gx_pi_wptr_read(void);
void gx_profile_report(void);

/* gx.c: show only view `index` (0-based, in player order) of the `count` views a VS frame draws (netplay, bots.c);
 * index -1 shows all */
/* Instant aim (aim.c): the 3D drawn from here on (until NULL, or the end of the frame) is moved in the view by this */
typedef struct {
    float m[3][4];
    int nmove; /* flat pictures that move with the turned view (the crosshair, markers on other players): those the game wrote */
    struct { uint32_t lo, hi; float dx, dy; } move[20]; /* to lo <= address < hi, moved by dx, dy pixels (of 640 x 448) */
} GxTurn;
void gx_turn(const GxTurn *t);
void gx_hide(int on); /* what's drawn from here on (until 0, or the end of the frame) is not shown */

#endif
