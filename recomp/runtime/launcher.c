/* launcher.c - the start screen: pick the game disc, choose window or fullscreen, and press Play.
 *
 * It draws with SDL's 2D renderer and needs no files of its own: text uses the system font compiled
 * into the program (Droid Sans, the replacement GameCube IPL font, decoded here into a texture atlas),
 * and shapes are built from a few generated textures. It works with a mouse, the keyboard or a game
 * controller (the Steam Deck).
 *
 * Browse opens the system's file dialog (Windows' Open dialog; on Linux kdialog or zenity). With a
 * controller, in the Deck's Game Mode, or when no dialog program exists, a built-in browser is used.
 *
 * Choices are remembered in user/launcher.cfg. The disc is checked when it's picked: the disc ID
 * must be GF7E01 and its main.dol must be the one this program was translated from.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <SDL.h>
#include <SDL_syswm.h>
#include "funcs.h"
#include "runtime.h"
#include "updater.h"
#include "controls.h"
#ifdef _WIN32
#include <windows.h>
#include <commdlg.h>
#include <objbase.h>
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#include <dirent.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#define MKDIR(p) mkdir(p, 0755)
#endif

/* UTF-8 for a few typographic characters the font has (at their Windows-1252 positions) */
#define ELLIPSIS "\xE2\x80\xA6"
#define BULLET "\xE2\x80\xA2"
#define LARROW "\xE2\x80\xB9"

/* ---- colors ------------------------------------------------------------------------------------ */
/* a cockpit display: deep blue-teal panels with cyan frames, amber for what's selected */
static const SDL_Color C_TEXT = {236, 246, 255, 255}, C_MUTED = {136, 168, 196, 255}, C_FAINT = {82, 112, 140, 255},
                       C_ACCENT = {14, 150, 214, 255}, C_ACCENT_HI = {70, 205, 250, 255},
                       C_CARD = {9, 24, 42, 238}, C_CARD_HI = {14, 38, 62, 245}, C_TRACK = {4, 12, 24, 255},
                       C_GREEN = {74, 222, 128, 255}, C_RED = {248, 113, 113, 255}, C_AMBER = {251, 191, 36, 255},
                       C_RING = {255, 186, 40, 255}, C_DARK = {4, 9, 20, 255},
                       C_FRAME = {38, 112, 150, 255}, C_FRAME_DIM = {24, 66, 94, 255};

static SDL_Color mix(SDL_Color a, SDL_Color b, float t) {
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    return (SDL_Color){(Uint8)(a.r + (b.r - a.r) * t), (Uint8)(a.g + (b.g - a.g) * t), (Uint8)(a.b + (b.b - a.b) * t),
                       (Uint8)(a.a + (b.a - a.a) * t)};
}
static SDL_Color alpha(SDL_Color c, float a) { c.a = (Uint8)(c.a * (a < 0 ? 0 : a > 1 ? 1 : a)); return c; }

/* ---- the font ------------------------------------------------------------------------------------
 * The IPL font is Yay0-compressed: an OSFontHeader, a width table and a 2-bit sheet (four gray levels,
 * tiled like an I4 texture: 8x8 pixels per tile). 224 glyphs (0x20-0xFF, Windows-1252) in 24x24 cells.
 * The atlas copies each glyph into a padded cell, once at 1x and once at 3x: the 3x copy is upscaled
 * bilinearly and its edges sharpened, so large text stays crisp. */
extern const unsigned char g_font_western[];
extern const size_t g_font_western_size;
#define FCELL 24
#define FPAD 2
#define FCOLS 16
#define FGLYPHS 224
static SDL_Texture *g_ftex[2]; /* 1x, 3x */
static uint8_t g_fwidth[FGLYPHS];
static int g_font_ok;

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

static uint8_t *yay0(const uint8_t *src, size_t n, uint32_t *out_size) {
    if (n < 16 || memcmp(src, "Yay0", 4)) return NULL;
    uint32_t size = be32(src + 4), link = be32(src + 8), chunk = be32(src + 12), mask_pos = 16, bits = 0;
    uint8_t *out = malloc(size ? size : 1);
    if (!out) return NULL;
    int nbits = 0;
    for (uint32_t o = 0; o < size;) {
        if (!nbits) {
            if (mask_pos + 4 > n) break;
            bits = be32(src + mask_pos);
            mask_pos += 4;
            nbits = 32;
        }
        if (bits & 0x80000000u) {
            if (chunk >= n) break;
            out[o++] = src[chunk++];
        } else {
            if (link + 2 > n) break;
            uint16_t v = be16(src + link);
            link += 2;
            uint32_t dist = (v & 0xFFFu) + 1, len = v >> 12;
            if (len == 0) { if (chunk >= n) break; len = src[chunk++] + 18u; }
            else len += 2;
            for (; len && o < size; len--, o++) out[o] = o >= dist ? out[o - dist] : 0;
        }
        bits <<= 1;
        nbits--;
    }
    *out_size = size;
    return out;
}

/* The replacement font (recomp/fonts) as an RGBA atlas: white, coverage in alpha, FCOLS glyph cells of
 * (FCELL + 2 * FPAD) * m pixels a row, m = 3 for the supersampled one (hi), else 1; glyph g is character
 * g + 32 (Windows-1252). Also fills the advance widths (font_widths). NULL if the font doesn't decode.
 * The launcher draws with it, and so does the game window's story pilot picker (video.c). */
uint8_t *font_atlas_rgba(int hi, int *out_w, int *out_h) {
    uint32_t n = 0;
    uint8_t *d = yay0(g_font_western, g_font_western_size, &n);
    if (!d || n < 0x30) { free(d); return NULL; }
    uint32_t first = be16(d + 2), cell_w = be16(d + 0x10), cell_h = be16(d + 0x12), cols = be16(d + 0x1A);
    uint32_t sw = be16(d + 0x1E), sh = be16(d + 0x20), wtab = be16(d + 0x22), simg = be32(d + 0x24);
    uint8_t lv[4] = {d[0x2C], d[0x2D], d[0x2E], d[0x2F]};
    if (first != 32 || cell_w != FCELL || cell_h != FCELL || !cols || simg + sw * sh / 4 > n || wtab + FGLYPHS > n) {
        free(d);
        return NULL;
    }
    memcpy(g_fwidth, d + wtab, FGLYPHS);
    uint8_t *sheet = calloc((size_t)sw * sh, 1); /* alpha, 0-255 */
    for (uint32_t ty = 0; ty < sh / 8; ty++)
        for (uint32_t tx = 0; tx < sw / 8; tx++) {
            const uint8_t *t = d + simg + (ty * (sw / 8) + tx) * 16;
            for (uint32_t row = 0; row < 8; row++)
                for (uint32_t b = 0; b < 2; b++)
                    for (uint32_t k = 0; k < 4; k++)
                        sheet[(ty * 8 + row) * sw + tx * 8 + b * 4 + k] = lv[(t[row * 2 + b] >> (6 - 2 * k)) & 3];
        }
    free(d);
    {
        int k = hi ? 3 : 1, cell = (FCELL + 2 * FPAD) * k, aw = FCOLS * cell, ah = ((FGLYPHS + FCOLS - 1) / FCOLS) * cell;
        uint8_t *px = calloc((size_t)aw * ah * 4, 1);
        for (int g = 0; g < FGLYPHS; g++) {
            int sx0 = (int)(g % cols) * FCELL, sy0 = (int)(g / cols) * FCELL;
            int dx0 = (g % FCOLS) * cell, dy0 = (g / FCOLS) * cell;
            for (int y = 0; y < cell; y++)
                for (int x = 0; x < cell; x++) {
                    float fx = (x + 0.5f) / k - FPAD - 0.5f, fy = (y + 0.5f) / k - FPAD - 0.5f; /* in glyph pixels */
                    int ix = (int)floorf(fx), iy = (int)floorf(fy);
                    float ax = fx - ix, ay = fy - iy, v = 0;
                    for (int j = 0; j < 2; j++)
                        for (int i = 0; i < 2; i++) {
                            int gx = ix + i, gy = iy + j;
                            if (gx < 0 || gy < 0 || gx >= FCELL || gy >= FCELL) continue;
                            float w = (i ? ax : 1 - ax) * (j ? ay : 1 - ay);
                            v += w * sheet[(sy0 + gy) * (int)sw + sx0 + gx];
                        }
                    v /= 255.0f;
                    if (k > 1) { /* sharpen the upscaled edge */
                        float t = (v - 0.22f) / 0.56f;
                        t = t < 0 ? 0 : t > 1 ? 1 : t;
                        v = t * t * (3 - 2 * t);
                    }
                    uint8_t *p = px + ((size_t)(dy0 + y) * aw + dx0 + x) * 4;
                    p[0] = p[1] = p[2] = 255;
                    p[3] = (uint8_t)(v * 255 + 0.5f);
                }
        }
        free(sheet);
        *out_w = aw;
        *out_h = ah;
        return px;
    }
}

const uint8_t *font_widths(void) { return g_fwidth; }

static int font_init(SDL_Renderer *r) {
    for (int s = 0; s < 2; s++) {
        int aw, ah;
        uint8_t *px = font_atlas_rgba(s, &aw, &ah);
        if (!px) return 0;
        g_ftex[s] = SDL_CreateTexture(r, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, aw, ah);
        if (g_ftex[s]) {
            SDL_UpdateTexture(g_ftex[s], NULL, px, aw * 4);
            SDL_SetTextureBlendMode(g_ftex[s], SDL_BLENDMODE_BLEND);
            SDL_SetTextureScaleMode(g_ftex[s], SDL_ScaleModeLinear);
        }
        free(px);
    }
    return g_ftex[0] && g_ftex[1];
}

/* Next character as a font index (Windows-1252). UTF-8 is decoded; other bytes (Windows' ANSI file
 * names) are taken as they are. */
static int next_char(const char **ps) {
    const unsigned char *s = (const unsigned char *)*ps;
    int c = s[0];
    if (c < 0x80) { *ps += 1; return c; }
    if ((c & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) { *ps += 2; c = (c & 0x1F) << 6 | (s[1] & 0x3F); }
    else if ((c & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *ps += 3;
        c = (c & 0x0F) << 12 | (s[1] & 0x3F) << 6 | (s[2] & 0x3F);
        static const struct { int u, b; } map[] = {{0x20AC, 0x80}, {0x2026, 0x85}, {0x2018, 0x91}, {0x2019, 0x92},
                                                   {0x201C, 0x93}, {0x201D, 0x94}, {0x2022, 0x95}, {0x2013, 0x96},
                                                   {0x2014, 0x97}, {0x2122, 0x99}, {0x2039, 0x8B}, {0x203A, 0x9B}};
        int b = '?';
        for (size_t i = 0; i < sizeof map / sizeof map[0]; i++) if (map[i].u == c) b = map[i].b;
        return b;
    } else if ((c & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        *ps += 4;
        return '?';
    } else { *ps += 1; return c; }
    return c < 256 ? c : '?';
}

static float text_w(const char *s, float size, float track) {
    float w = 0, k = size / FCELL;
    int any = 0;
    while (*s) {
        int c = next_char(&s);
        if (c < 32 || c > 255) c = '?';
        w += g_fwidth[c - 32] * k + track;
        any = 1;
    }
    return any ? w - track : 0;
}

/* Draw at (x, y) = top-left of the 24-unit cell scaled to `size` pixels; returns the width. Bold draws
 * twice, a fraction of a pixel apart. */
static float g_shear; /* text slant: the top of a letter moves this much of its height to the right */
static float text_ex(SDL_Renderer *r, const char *s, float x, float y, float size, SDL_Color c, float track, int bold) {
    if (!g_font_ok) return 0;
    float k = size / FCELL, x0 = x;
    int hi = k > 1.05f;
    SDL_Texture *t = g_ftex[hi];
    int m = hi ? 3 : 1, cell = (FCELL + 2 * FPAD) * m;
    SDL_SetTextureColorMod(t, c.r, c.g, c.b);
    SDL_SetTextureAlphaMod(t, c.a);
    while (*s) {
        int ch = next_char(&s);
        if (ch < 32 || ch > 255) ch = '?';
        int g = ch - 32;
        SDL_Rect src = {(g % FCOLS) * cell, (g / FCOLS) * cell, cell, cell};
        SDL_FRect dst = {x - FPAD * k, y - FPAD * k, (FCELL + 2 * FPAD) * k, (FCELL + 2 * FPAD) * k};
        if (ch != ' ' && g_shear) { /* slanted: the cell as two triangles with the top moved right */
            int tw = 0, th = 0;
            SDL_QueryTexture(t, NULL, NULL, &tw, &th);
            float u0 = (float)src.x / tw, u1 = (float)(src.x + src.w) / tw, v0 = (float)src.y / th, v1 = (float)(src.y + src.h) / th;
            for (int pass = 0; pass <= bold; pass++) {
                float ox = dst.x + pass * size * 0.035f, sh = g_shear * dst.h;
                SDL_Vertex v[4] = {{{ox + sh, dst.y}, c, {u0, v0}}, {{ox + dst.w + sh, dst.y}, c, {u1, v0}},
                                   {{ox, dst.y + dst.h}, c, {u0, v1}}, {{ox + dst.w, dst.y + dst.h}, c, {u1, v1}}};
                static const int idx[6] = {0, 1, 2, 1, 3, 2};
                SDL_RenderGeometry(r, t, v, 4, idx, 6);
            }
        } else if (ch != ' ') {
            SDL_RenderCopyF(r, t, &src, &dst);
            if (bold) { dst.x += size * 0.035f; SDL_RenderCopyF(r, t, &src, &dst); }
        }
        x += g_fwidth[g] * k + track;
    }
    return x - x0;
}
static float text(SDL_Renderer *r, const char *s, float x, float y, float size, SDL_Color c) {
    return text_ex(r, s, x, y, size, c, 0, 0);
}
/* vertically centred in [y, y + h]: the font's capitals sit about 0.58 of the cell down */
static float text_vc(SDL_Renderer *r, const char *s, float x, float y, float h, float size, SDL_Color c, int bold) {
    return text_ex(r, s, x, y + h / 2 - size * 0.56f, size, c, 0, bold);
}

/* Fit into max_w pixels with an ellipsis: at the end, or (paths) at the start to keep the file name. */
static void ellipsize(char *out, size_t n, const char *s, float size, float max_w, int keep_end) {
    snprintf(out, n, "%s", s);
    if (text_w(out, size, 0) <= max_w) return;
    size_t len = strlen(s);
    for (size_t cut = 1; cut < len; cut++) {
        if (keep_end) snprintf(out, n, ELLIPSIS "%s", s + cut);
        else snprintf(out, n, "%.*s" ELLIPSIS, (int)(len - cut), s);
        if (text_w(out, size, 0) <= max_w) return;
    }
}

/* ---- shapes ---------------------------------------------------------------------------------------
 * A smooth white disc (rounded corners, dots, icons) and a soft radial glow, generated at startup. */
static SDL_Texture *g_round, *g_glow;

static SDL_Texture *make_round(SDL_Renderer *r, int size, int soft) {
    uint8_t *px = malloc((size_t)size * size * 4);
    float c = size / 2.0f;
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++) {
            float d = sqrtf((x + 0.5f - c) * (x + 0.5f - c) + (y + 0.5f - c) * (y + 0.5f - c)) / c, a;
            if (soft) { a = 1 - d; a = a < 0 ? 0 : a * a * a; }
            else { a = (1 - d) * c + 0.5f; a = a < 0 ? 0 : a > 1 ? 1 : a; }
            uint8_t *p = px + ((size_t)y * size + x) * 4;
            p[0] = p[1] = p[2] = 255;
            p[3] = (uint8_t)(a * 255 + 0.5f);
        }
    SDL_Texture *t = SDL_CreateTexture(r, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, size, size);
    if (t) {
        SDL_UpdateTexture(t, NULL, px, size * 4);
        SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
        SDL_SetTextureScaleMode(t, SDL_ScaleModeLinear);
    }
    free(px);
    return t;
}

static void tint(SDL_Texture *t, SDL_Color c) { SDL_SetTextureColorMod(t, c.r, c.g, c.b); SDL_SetTextureAlphaMod(t, c.a); }

static void circle(SDL_Renderer *r, float cx, float cy, float rad, SDL_Color c) {
    tint(g_round, c);
    SDL_FRect d = {cx - rad, cy - rad, rad * 2, rad * 2};
    SDL_RenderCopyF(r, g_round, NULL, &d);
}

static void glow(SDL_Renderer *r, float cx, float cy, float rad, SDL_Color c) {
    tint(g_glow, c);
    SDL_FRect d = {cx - rad, cy - rad, rad * 2, rad * 2};
    SDL_RenderCopyF(r, g_glow, NULL, &d);
}

/* Filled rounded rectangle: four disc quarters and three rectangles, which don't overlap (so
 * translucent colours stay even). */
static void chamfer(SDL_Renderer *r, SDL_FRect b, float cut, SDL_Color c);
static void rrect_round(SDL_Renderer *r, SDL_FRect b, float rad, SDL_Color c);
/* Cards and buttons (radius 9 and up) are drawn angular, in the HUD style (chamfer, below); small shapes
 * (icons, key caps, the scroll bar) stay round. */
static void rrect(SDL_Renderer *r, SDL_FRect b, float rad, SDL_Color c) {
    if (rad >= 9) chamfer(r, b, rad * 0.8f, c);
    else rrect_round(r, b, rad, c);
}
static void rrect_round(SDL_Renderer *r, SDL_FRect b, float rad, SDL_Color c) {
    b.x = roundf(b.x); b.y = roundf(b.y); b.w = roundf(b.w); b.h = roundf(b.h);
    if (rad > b.w / 2) rad = b.w / 2;
    if (rad > b.h / 2) rad = b.h / 2;
    rad = roundf(rad);
    int q = 0;
    SDL_QueryTexture(g_round, NULL, NULL, &q, NULL);
    q /= 2;
    tint(g_round, c);
    SDL_Rect s[4] = {{0, 0, q, q}, {q, 0, q, q}, {0, q, q, q}, {q, q, q, q}};
    SDL_FRect d[4] = {{b.x, b.y, rad, rad}, {b.x + b.w - rad, b.y, rad, rad},
                      {b.x, b.y + b.h - rad, rad, rad}, {b.x + b.w - rad, b.y + b.h - rad, rad, rad}};
    for (int i = 0; i < 4; i++) SDL_RenderCopyF(r, g_round, &s[i], &d[i]);
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(r, c.r, c.g, c.b, c.a);
    SDL_FRect m[3] = {{b.x + rad, b.y, b.w - 2 * rad, b.h}, {b.x, b.y + rad, rad, b.h - 2 * rad},
                      {b.x + b.w - rad, b.y + rad, rad, b.h - 2 * rad}};
    SDL_RenderFillRectsF(r, m, 3);
}

static SDL_FRect grow(SDL_FRect b, float k) { return (SDL_FRect){b.x - k, b.y - k, b.w + 2 * k, b.h + 2 * k}; }

static int inside(SDL_FRect b, int x, int y) { return x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h; }

/* Vertical gradient over a rectangle. */
static void vgradient(SDL_Renderer *r, SDL_FRect b, SDL_Color top, SDL_Color bottom) {
    SDL_Vertex v[4] = {{{b.x, b.y}, top, {0, 0}}, {{b.x + b.w, b.y}, top, {0, 0}},
                       {{b.x, b.y + b.h}, bottom, {0, 0}}, {{b.x + b.w, b.y + b.h}, bottom, {0, 0}}};
    static const int idx[6] = {0, 1, 2, 1, 3, 2};
    SDL_RenderGeometry(r, NULL, v, 4, idx, 6);
}

/* ---- the HUD look -------------------------------------------------------------------------------------
 * Panels and buttons are angular, like a cockpit display: the top-left and bottom-right corners are cut
 * off at 45 degrees (`cut` pixels), with a thin bright frame. */
static void poly(SDL_Renderer *r, const SDL_FPoint *p, int n, SDL_Color c) { /* convex, as a fan */
    SDL_Vertex v[12];
    int idx[30], k = 0;
    for (int i = 0; i < n && i < 12; i++) v[i] = (SDL_Vertex){p[i], c, {0, 0}};
    for (int i = 1; i + 1 < n && i < 11; i++) { idx[k++] = 0; idx[k++] = i; idx[k++] = i + 1; }
    SDL_RenderGeometry(r, NULL, v, n, idx, k);
}
static void chamfer(SDL_Renderer *r, SDL_FRect b, float cut, SDL_Color c) {
    if (cut > b.h / 2) cut = b.h / 2;
    if (cut > b.w / 2) cut = b.w / 2;
    SDL_FPoint p[6] = {{b.x + cut, b.y}, {b.x + b.w, b.y}, {b.x + b.w, b.y + b.h - cut},
                       {b.x + b.w - cut, b.y + b.h}, {b.x, b.y + b.h}, {b.x, b.y + cut}};
    poly(r, p, 6, c);
}
/* a framed panel: the frame colour, then the fill 1 pixel inside it */
static void panel(SDL_Renderer *r, SDL_FRect b, float cut, SDL_Color fill, SDL_Color frame) {
    chamfer(r, b, cut, frame);
    chamfer(r, (SDL_FRect){b.x + 1, b.y + 1, b.w - 2, b.h - 2}, cut - 0.4f, fill);
}
/* left-to-right gradient over a rectangle */
static void hgradient(SDL_Renderer *r, SDL_FRect b, SDL_Color left, SDL_Color right) {
    SDL_Vertex v[4] = {{{b.x, b.y}, left, {0, 0}}, {{b.x + b.w, b.y}, right, {0, 0}},
                       {{b.x, b.y + b.h}, left, {0, 0}}, {{b.x + b.w, b.y + b.h}, right, {0, 0}}};
    static const int idx[6] = {0, 1, 2, 1, 3, 2};
    SDL_RenderGeometry(r, NULL, v, 4, idx, 6);
}
/* an L-shaped corner mark (a HUD frame's corner): dx, dy = +1/-1 for the arms' directions */
static void corner(SDL_Renderer *r, float x, float y, float dx, float dy, float len, SDL_Color c) {
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(r, c.r, c.g, c.b, c.a);
    SDL_FRect a = {dx > 0 ? x : x - len, dy > 0 ? y : y - 2, len, 2}, b = {dx > 0 ? x : x - 2, dy > 0 ? y : y - len, 2, len};
    SDL_RenderFillRectF(r, &a);
    SDL_RenderFillRectF(r, &b);
}

/* ---- icons ----------------------------------------------------------------------------------------- */
static void icon_disc(SDL_Renderer *r, float cx, float cy, float rad, SDL_Color c, SDL_Color bg) {
    circle(r, cx, cy, rad, c);
    circle(r, cx, cy, rad * 0.62f, mix(c, bg, 0.35f));
    circle(r, cx, cy, rad * 0.30f, c);
    circle(r, cx, cy, rad * 0.14f, bg);
}

static void icon_folder(SDL_Renderer *r, float x, float y, SDL_Color c) {
    rrect(r, (SDL_FRect){x, y, 10, 6}, 2, c);
    rrect(r, (SDL_FRect){x, y + 3, 22, 15}, 3, c);
}

static void icon_place(SDL_Renderer *r, float x, float y, SDL_Color c) {
    rrect(r, (SDL_FRect){x, y + 2, 22, 14}, 3, c);
    rrect(r, (SDL_FRect){x + 7, y + 16, 8, 3}, 1, c);
}

/* A round controller-button badge ("A", "B") or a key cap ("F11", "START"). */
static float badge(SDL_Renderer *r, const char *label, float x, float cy, SDL_Color c, int round) {
    float w = text_w(label, 12, 0.5f);
    if (round) {
        circle(r, x + 11, cy, 11, c);
        text_ex(r, label, x + 11 - w / 2, cy - 7.4f, 12, C_DARK, 0.5f, 1);
        return 22;
    }
    float bw = w + 16;
    rrect(r, (SDL_FRect){x, cy - 11, bw, 22}, 6, c);
    text_ex(r, label, x + 8, cy - 7.4f, 12, C_DARK, 0.5f, 1);
    return bw;
}

/* ---- disc checks ------------------------------------------------------------------------------- */
static uint32_t crc32_of(const uint8_t *p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

static int read_at(FILE *f, uint64_t off, void *buf, size_t n) {
#ifdef _WIN32
    if (_fseeki64(f, (int64_t)off, SEEK_SET) != 0) return 0;
#else
    if (fseeko(f, (off_t)off, SEEK_SET) != 0) return 0;
#endif
    return fread(buf, 1, n, f) == n;
}

static int path_is_dir(const char *path) {
#ifdef _WIN32
    DWORD a = GetFileAttributesA(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

static int file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f) fclose(f);
    return f != NULL;
}

static int has_suffix(const char *name, const char *ext) {
    size_t n = strlen(name), e = strlen(ext);
    if (n < e) return 0;
    for (size_t k = 0; k < e; k++) {
        char a = name[n - e + k];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (a != ext[k]) return 0;
    }
    return 1;
}

static int is_compressed_image(const char *name) {
    return has_suffix(name, ".rvz") || has_suffix(name, ".wia") || has_suffix(name, ".gcz") ||
           has_suffix(name, ".ciso") || has_suffix(name, ".wbfs") || has_suffix(name, ".nkit.iso");
}

static int g_disc_pal; /* the disc chosen is the European one (its language can be chosen) */

/* A disc of the other version of the game (USA or Europe): fine if its program is next to this one. */
static int other_version(const uint8_t *boot, char *msg, size_t n) {
    char id[7] = {0};
    memcpy(id, boot, 6);
    const char *region = rt_version_region(id);
    if (!region) {
        snprintf(msg, n, "Not Star Fox: Assault (USA or Europe)");
        return 0;
    }
    if (!rt_version_exe(id)) {
        snprintf(msg, n, "The %s version: its program (%s) isn't next to this one", region, id[3] == 'P' ? "sfa-eu" : "sfa");
        return 0;
    }
    snprintf(msg, n, "Ready to play (%s)", region);
    g_disc_pal = id[3] == 'P';
    return 1;
}

/* Check a disc image or extracted-disc folder; on failure, say why in msg. */
static int check_disc(const char *path, char *msg, size_t n) {
    uint8_t boot[0x440], hdr[0x100];
    uint8_t *dol = NULL;
    uint32_t size = 0;
    if (path_is_dir(path)) {
        char p[1100];
        snprintf(p, sizeof p, "%s/sys/boot.bin", path);
        FILE *f = fopen(p, "rb");
        if (!f) { snprintf(msg, n, "That folder isn't an extracted disc (no sys/boot.bin)"); return 0; }
        int ok = fread(boot, 1, 6, f) == 6;
        fclose(f);
        if (ok && memcmp(boot, RT_GAME_ID, 6)) return other_version(boot, msg, n);
        if (!ok) { snprintf(msg, n, "Not Star Fox: Assault (" RT_GAME_REGION ", " RT_GAME_ID ")"); return 0; }
        snprintf(p, sizeof p, "%s/sys/main.dol", path);
        f = fopen(p, "rb");
        if (!f) { snprintf(msg, n, "No sys/main.dol in that folder"); return 0; }
        fseek(f, 0, SEEK_END);
        size = (uint32_t)ftell(f);
        dol = malloc(size ? size : 1);
        ok = dol && read_at(f, 0, dol, size);
        fclose(f);
        if (!ok) { free(dol); snprintf(msg, n, "Can't read sys/main.dol"); return 0; }
    } else {
        if (is_compressed_image(path)) {
            snprintf(msg, n, "Compressed image: convert it to ISO in Dolphin first");
            return 0;
        }
        FILE *f = fopen(path, "rb");
        if (!f) { snprintf(msg, n, "Can't open that file"); return 0; }
        if (!read_at(f, 0, boot, sizeof boot)) { fclose(f); snprintf(msg, n, "Not a GameCube disc image"); return 0; }
        if (memcmp(boot, RT_GAME_ID, 6) && rt_version_region((char[7]){boot[0], boot[1], boot[2], boot[3], boot[4], boot[5], 0})) {
            fclose(f);
            return other_version(boot, msg, n);
        }
        if (memcmp(boot, RT_GAME_ID, 6)) {
            fclose(f);
            int printable = 1;
            for (int i = 0; i < 6; i++) printable &= boot[i] >= 32 && boot[i] < 127;
            if (printable) snprintf(msg, n, "That's %.6s, not Star Fox: Assault (" RT_GAME_REGION ", " RT_GAME_ID ")", (const char *)boot);
            else snprintf(msg, n, "Not a GameCube disc image");
            return 0;
        }
        uint32_t dol_off = be32(boot + 0x420);
        if (!read_at(f, dol_off, hdr, sizeof hdr)) { fclose(f); snprintf(msg, n, "The disc image is incomplete"); return 0; }
        size = 0x100;
        for (int i = 0; i < 18; i++) {
            uint32_t len = be32(hdr + 0x90 + i * 4), end = be32(hdr + i * 4) + len;
            if (len && end > size) size = end;
        }
        dol = malloc(size);
        int ok = dol && read_at(f, dol_off, dol, size);
        fclose(f);
        if (!ok) { free(dol); snprintf(msg, n, "The disc image is incomplete"); return 0; }
    }
    uint32_t crc = crc32_of(dol, size);
    free(dol);
    if (size != RT_DOL_SIZE || crc != RT_DOL_CRC32) {
        snprintf(msg, n, "A different version of the game: this build needs the " RT_GAME_REGION " disc");
        return 0;
    }
    snprintf(msg, n, "Ready to play");
    g_disc_pal = RT_GAME_PAL;
    return 1;
}

/* ---- settings ---------------------------------------------------------------------------------- */
static char g_disc[1024];
static int g_fullscreen;
static int g_fps60; /* frame rate: 0 the game's own, 1 60 fps */
static int g_wide;  /* aspect ratio: 0 4:3, 1 16:9, 2 21:9 (widescreen) */
static int g_aa;    /* anti-aliasing: 0 off, or MSAA 2, 4, 8 samples */
static const int k_aa_value[4] = {0, 2, 4, 8};
static int aa_index(int v) { for (int i = 0; i < 4; i++) if (k_aa_value[i] == v) return i; return 0; }
static int g_up;    /* automatic texture upscaling: 0 off, 2 or 4 times */
static const int k_up_value[3] = {0, 2, 4};
static int up_index(int v) { for (int i = 0; i < 3; i++) if (k_up_value[i] == v) return i; return 0; }
static int g_res;   /* internal resolution: 1-4 times the console's, 0 Auto (from the screen) */
/* the resolution switch's five positions, left to right */
static const int k_res_value[5] = {1, 2, 3, 4, 0};
static int res_index(int v) { for (int i = 0; i < 5; i++) if (k_res_value[i] == v) return i; return 4; }
#define SHOW_COOP 0 /* story co-op: on hold until Mission 3 works (SFA_COOP=1 still turns it on for tests) */
static int g_coop;  /* story co-op: 1 a second player (controller 2) joins the story missions on foot */
static int g_far;   /* draw distance: 1 far (objects drawn 3 times as far away) */
static int g_lang;  /* the European disc's language: 0 English, 1 German, 2 French, 3 Spanish, 4 Italian */
static const char *const k_lang_name[5] = {"English", "Deutsch", "Fran\xC3\xA7" "ais", "Espa\xC3\xB1" "ol", "Italiano"};
static int g_check_updates = 1; /* look for a newer release on GitHub when the start screen opens */
static char g_net_addr[256];    /* Online: the last address joined */
static int g_net_players = 2;   /* Online: players when hosting */

static void load_settings(void) {
    FILE *f = fopen("user/launcher.cfg", "r");
    if (!f) return;
    char line[1100];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "disc=", 5)) snprintf(g_disc, sizeof g_disc, "%s", line + 5);
        else if (!strncmp(line, "fullscreen=", 11)) g_fullscreen = atoi(line + 11) != 0;
        else if (!strncmp(line, "fps60=", 6)) g_fps60 = atoi(line + 6) != 0;
        else if (!strncmp(line, "widescreen=", 11)) { g_wide = atoi(line + 11); if (g_wide < 0 || g_wide > 2) g_wide = g_wide != 0; }
        else if (!strncmp(line, "tex_upscale=", 12)) g_up = k_up_value[up_index(atoi(line + 12))];
        else if (!strncmp(line, "msaa=", 5)) g_aa = k_aa_value[aa_index(atoi(line + 5))];
        else if (!strncmp(line, "res=", 4)) { g_res = atoi(line + 4); if (g_res < 0 || g_res > 4) g_res = 0; }
        else if (!strncmp(line, "coop=", 5)) g_coop = atoi(line + 5) != 0;
        else if (!strncmp(line, "draw_far=", 9)) g_far = atoi(line + 9) != 0;
        else if (!strncmp(line, "language=", 9)) { g_lang = atoi(line + 9); if (g_lang < 0 || g_lang > 4) g_lang = 0; }
        else if (!strncmp(line, "check_updates=", 14)) g_check_updates = atoi(line + 14) != 0;
        else if (!strncmp(line, "net_addr=", 9)) snprintf(g_net_addr, sizeof g_net_addr, "%s", line + 9);
        else if (!strncmp(line, "net_players=", 12)) { g_net_players = atoi(line + 12); if (g_net_players < 2 || g_net_players > 4) g_net_players = 2; }
    }
    fclose(f);
}

static void save_settings(void) {
    MKDIR("user");
    FILE *f = fopen("user/launcher.cfg", "w");
    if (!f) return;
    fprintf(f, "disc=%s\nfullscreen=%d\nfps60=%d\nwidescreen=%d\nres=%d\nmsaa=%d\ntex_upscale=%d\ncoop=%d\ndraw_far=%d\nlanguage=%d\ncheck_updates=%d\nnet_addr=%s\nnet_players=%d\n",
            g_disc, g_fullscreen, g_fps60, g_wide, g_res, g_aa, g_up, g_coop, g_far, g_lang, g_check_updates, g_net_addr, g_net_players);
    fclose(f);
}

/* The saved frame-rate choice (also used when the start screen is skipped). */
int launcher_fps60(void) {
    load_settings();
    return g_fps60;
}

/* The saved texture upscaling: 0 off, 2 or 4 times. */
int launcher_tex_upscale(void) {
    load_settings();
    return g_up;
}

/* The saved anti-aliasing: MSAA samples, 0 off. */
int launcher_msaa(void) {
    load_settings();
    return g_aa;
}

/* The saved aspect ratio: 0 4:3, 1 16:9, 2 21:9. */
int launcher_widescreen(void) {
    load_settings();
    return g_wide;
}

/* The saved story co-op choice: 1 two players. */
/* The saved language for the European disc (OSGetLanguage's numbering). */
int launcher_language(void) {
    load_settings();
    return g_lang;
}

/* The saved draw distance: 1 far. */
int launcher_draw_far(void) {
    load_settings();
    return g_far;
}

int launcher_coop(void) {
    load_settings();
    return SHOW_COOP && g_coop;
}

/* The saved internal resolution: 1-4 times, 0 Auto. */
int launcher_res_scale(void) {
    load_settings();
    return g_res;
}

/* ---- built-in file browser ------------------------------------------------------------------------ */
enum { K_DIR, K_DISC, K_COMPRESSED, K_PLACE, K_BACK, K_UP };
typedef struct { char name[260]; char path[1100]; int kind; } Entry;
#ifdef _WIN32
#define SEP "\\"
#else
#define SEP "/"
#endif
static Entry *g_entries;
static int g_nentries, g_cap_entries;
static char g_cwd[1100]; /* "" = the list of places */

static void add_entry(const char *name, const char *path, int kind) {
    if (g_nentries == g_cap_entries) {
        g_cap_entries = g_cap_entries ? g_cap_entries * 2 : 256;
        g_entries = realloc(g_entries, sizeof *g_entries * (size_t)g_cap_entries);
    }
    Entry *e = &g_entries[g_nentries++];
    snprintf(e->name, sizeof e->name, "%s", name);
    snprintf(e->path, sizeof e->path, "%s", path);
    e->kind = kind;
}

static int entry_cmp(const void *a, const void *b) {
    const Entry *x = a, *y = b;
    if ((x->kind == K_DIR) != (y->kind == K_DIR)) return x->kind == K_DIR ? -1 : 1;
    return SDL_strcasecmp(x->name, y->name);
}

static void exe_dir(char *out, size_t n) {
    out[0] = 0;
#ifdef _WIN32
    DWORD k = GetModuleFileNameA(NULL, out, (DWORD)n);
    if (k == 0 || k >= n) { out[0] = 0; return; }
#else
    ssize_t k = readlink("/proc/self/exe", out, n - 1);
    out[k > 0 ? k : 0] = 0;
#endif
    char *s = strrchr(out, '/'), *b = strrchr(out, '\\');
    if (b > s) s = b;
    if (s) *s = 0;
}

static void list_places(void) {
    char p[1100];
    g_nentries = 0;
    g_cwd[0] = 0;
    exe_dir(p, sizeof p);
    if (p[0]) add_entry("Program folder", p, K_PLACE);
    const char *home = getenv("USERPROFILE");
    if (!home) home = getenv("HOME");
    if (home) {
        add_entry("Home", home, K_PLACE);
        snprintf(p, sizeof p, "%s" SEP "Desktop", home);
        if (path_is_dir(p)) add_entry("Desktop", p, K_PLACE);
        snprintf(p, sizeof p, "%s" SEP "Downloads", home);
        if (path_is_dir(p)) add_entry("Downloads", p, K_PLACE);
    }
#ifdef _WIN32
    DWORD drives = GetLogicalDrives();
    for (int d = 0; d < 26; d++)
        if (drives & (1u << d)) {
            char name[16];
            snprintf(p, sizeof p, "%c:\\", 'A' + d);
            snprintf(name, sizeof name, "Drive %c:", 'A' + d);
            add_entry(name, p, K_PLACE);
        }
#else
    const char *user = getenv("USER");
    if (user) {
        snprintf(p, sizeof p, "/run/media/%s", user); /* SD cards and USB drives on the Steam Deck */
        if (path_is_dir(p)) add_entry("Removable media", p, K_PLACE);
    }
    if (path_is_dir("/media")) add_entry("/media", "/media", K_PLACE);
    add_entry("/ (root)", "/", K_PLACE);
#endif
}

/* List `dir`: folders, and disc images (compressed ones too, shown as unusable). */
static void list_dir(const char *dir_in) {
    char dir[1100];
#ifdef _WIN32
    if (!GetFullPathNameA(dir_in, sizeof dir, dir, NULL)) snprintf(dir, sizeof dir, "%s", dir_in);
#else
    if (!realpath(dir_in, dir)) snprintf(dir, sizeof dir, "%s", dir_in);
#endif
    g_nentries = 0;
    snprintf(g_cwd, sizeof g_cwd, "%s", dir);
    add_entry("Up one folder", "", K_UP);
    char full[1400];
#ifdef _WIN32
    char pattern[1100];
    snprintf(pattern, sizeof pattern, "%s\\*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const char *name = fd.cFileName;
            int is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) continue;
#else
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d))) {
            const char *name = de->d_name;
            snprintf(full, sizeof full, "%s/%s", dir, name);
            int is_dir = path_is_dir(full);
#endif
            if (name[0] == '.') continue;
            snprintf(full, sizeof full, "%s%s%s", dir, (dir[strlen(dir) - 1] == '/' || dir[strlen(dir) - 1] == '\\') ? "" : SEP, name);
            if (is_dir) add_entry(name, full, K_DIR);
            else if (is_compressed_image(name)) add_entry(name, full, K_COMPRESSED);
            else if (has_suffix(name, ".iso") || has_suffix(name, ".gcm")) add_entry(name, full, K_DISC);
#ifdef _WIN32
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
        }
        closedir(d);
    }
#endif
    if (g_nentries > 1) qsort(g_entries + 1, (size_t)(g_nentries - 1), sizeof *g_entries, entry_cmp);
    /* an extracted disc folder can be used as it is */
    snprintf(full, sizeof full, "%s/sys/boot.bin", dir);
    if (file_exists(full)) add_entry("Use this extracted disc folder", dir, K_DISC);
}

static void parent_of(char *dir) {
    size_t n = strlen(dir);
    while (n > 1 && (dir[n - 1] == '/' || dir[n - 1] == '\\')) dir[--n] = 0;
    char *s = strrchr(dir, '/'), *b = strrchr(dir, '\\');
    if (b > s) s = b;
    if (!s) { dir[0] = 0; return; }
    if (s == dir) { dir[1] = 0; return; } /* "/" */
#ifdef _WIN32
    if (s == dir + 2 && dir[1] == ':') { dir[3] = 0; return; } /* "C:\" */
#endif
    *s = 0;
}

static const char *base_name(const char *p) {
    const char *b = p + strlen(p);
    while (b > p && b[-1] != '/' && b[-1] != '\\') b--;
    return *b ? b : p;
}

/* The folder the disc picker should open in. */
static void start_folder(char *out, size_t n) {
    out[0] = 0;
    if (g_disc[0]) {
        snprintf(out, n, "%s", g_disc);
        if (!path_is_dir(out)) parent_of(out);
    }
    if (!out[0] || !path_is_dir(out)) exe_dir(out, n);
    char abs[1100]; /* dialogs want an absolute path */
#ifdef _WIN32
    if (GetFullPathNameA(out, sizeof abs, abs, NULL)) snprintf(out, n, "%s", abs);
#else
    if (realpath(out, abs)) snprintf(out, n, "%s", abs);
#endif
}

/* ---- the system file dialog ------------------------------------------------------------------------
 * Runs on its own thread so the start screen keeps drawing. result: 1 a file was picked, 0 cancelled,
 * -1 no dialog available. */
typedef struct {
    SDL_atomic_t done;
    int result, error;
    char path[1100], start[1100];
    void *owner; /* HWND on Windows */
} FileDialog;
static FileDialog g_dialog;
static SDL_Thread *g_dialog_thread;

#ifdef _WIN32
static int dialog_thread(void *arg) {
    FileDialog *d = arg;
    char file[1100] = "";
    /* the Open dialog is a COM component: this thread needs its own apartment */
    HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    OPENFILENAMEA ofn;
    memset(&ofn, 0, sizeof ofn);
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = (HWND)d->owner;
    ofn.lpstrFilter = "GameCube disc images (*.iso, *.gcm)\0*.iso;*.gcm\0All files\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = sizeof file;
    ofn.lpstrInitialDir = d->start[0] ? d->start : NULL;
    ofn.lpstrTitle = "Choose your Star Fox: Assault disc image";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER | OFN_HIDEREADONLY;
    if (GetOpenFileNameA(&ofn)) {
        snprintf(d->path, sizeof d->path, "%s", file);
        d->result = 1;
    } else {
        DWORD err = CommDlgExtendedError();
        d->result = err ? -1 : 0;
        d->error = (int)err;
    }
    if (SUCCEEDED(co)) CoUninitialize();
    SDL_AtomicSet(&d->done, 1);
    return 0;
}

static int dialog_available(void) { return 1; }
#else
static int have_cmd(const char *name) {
    char c[160];
    snprintf(c, sizeof c, "command -v %s >/dev/null 2>&1", name);
    return system(c) == 0;
}

/* kdialog on KDE (the Steam Deck's desktop), else zenity, else kdialog anywhere; NULL if neither. */
static const char *dialog_program(void) {
    static const char *prog = (const char *)1;
    if (prog != (const char *)1) return prog;
    const char *desk = getenv("XDG_CURRENT_DESKTOP");
    int kde = desk && strstr(desk, "KDE");
    int k = have_cmd("kdialog"), z = have_cmd("zenity");
    prog = kde && k ? "kdialog" : z ? "zenity" : k ? "kdialog" : NULL;
    return prog;
}

static int dialog_available(void) { return dialog_program() != NULL; }

/* 'text' for sh, with embedded single quotes escaped */
static void shell_quote(char *out, size_t n, const char *s) {
    size_t o = 0;
    if (o < n - 1) out[o++] = '\'';
    for (; *s && o + 5 < n; s++) {
        if (*s == '\'') { memcpy(out + o, "'\\''", 4); o += 4; }
        else out[o++] = *s;
    }
    if (o < n - 1) out[o++] = '\'';
    out[o] = 0;
}

static int dialog_thread(void *arg) {
    FileDialog *d = arg;
    const char *prog = dialog_program();
    char dir[2300], cmd[3000];
    snprintf(cmd, sizeof cmd, "%s/", d->start);
    shell_quote(dir, sizeof dir, cmd);
    /* LD_PRELOAD (the Steam overlay) and Steam's library path are for the game, not the dialog */
    if (prog && !strcmp(prog, "kdialog"))
        snprintf(cmd, sizeof cmd, "env -u LD_PRELOAD -u LD_LIBRARY_PATH kdialog --title 'Choose your Star Fox: Assault disc image' "
                                  "--getopenfilename %s '*.iso *.gcm *.ISO *.GCM|GameCube disc images' 2>/dev/null", dir);
    else if (prog)
        snprintf(cmd, sizeof cmd, "env -u LD_PRELOAD -u LD_LIBRARY_PATH zenity --file-selection "
                                  "--title='Choose your Star Fox: Assault disc image' --filename=%s "
                                  "--file-filter='GameCube disc images | *.iso *.gcm *.ISO *.GCM' "
                                  "--file-filter='All files | *' 2>/dev/null", dir);
    d->result = -1;
    FILE *p = prog ? popen(cmd, "r") : NULL;
    if (p) {
        char line[1100] = "";
        if (!fgets(line, sizeof line, p)) line[0] = 0;
        int st = pclose(p);
        line[strcspn(line, "\r\n")] = 0;
        if (line[0]) { snprintf(d->path, sizeof d->path, "%s", line); d->result = 1; }
        else d->result = (WIFEXITED(st) && WEXITSTATUS(st) == 127) ? -1 : 0;
    }
    SDL_AtomicSet(&d->done, 1);
    return 0;
}
#endif

static void dialog_start(SDL_Window *win) {
    memset(&g_dialog, 0, sizeof g_dialog);
    start_folder(g_dialog.start, sizeof g_dialog.start);
#ifdef _WIN32
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (SDL_GetWindowWMInfo(win, &info)) g_dialog.owner = info.info.win.window;
#else
    (void)win;
#endif
    g_dialog_thread = SDL_CreateThread(dialog_thread, "file dialog", &g_dialog);
}

/* The Deck's Game Mode (gamescope) shows one app at a time: a separate dialog window doesn't fit. */
static int in_game_mode(void) {
    const char *desk = getenv("XDG_CURRENT_DESKTOP");
    return getenv("GAMESCOPE_WAYLAND_DISPLAY") != NULL || (desk && !strcmp(desk, "gamescope"));
}

/* ---- the screen -------------------------------------------------------------------------------- */
#define VW 960
#define VH 600
enum { SCREEN_MAIN, SCREEN_BROWSE, SCREEN_NET, SCREEN_MODS, SCREEN_CONTROLS };
/* The LAN button (netplay.c, on the same local network); online rooms are in the game's own VS menu. */
#define SHOW_ONLINE 1
enum { ITEM_DISC, ITEM_LANG, ITEM_DISPLAY, ITEM_FPS, ITEM_WIDE, ITEM_RES, ITEM_AA, ITEM_UP, ITEM_DIST, ITEM_COOP, ITEM_CONTROLS, ITEM_PLAY, ITEM_MODS, ITEM_ONLINE, ITEM_QUIT, ITEM_COUNT };
/* the Mods page (mods.c): the folders in user/mods, each on or off, in order */
void mods_scan(void), mods_save(void), mods_set(int i, int on), mods_folder(char *out, size_t n), mods_open_folder(void);
int mods_count(void), mods_on(int i), mods_files(int i), mods_move(int i, int dir);
const char *mods_name(int i);
#define BROWSE_ROWS 9
#define ROW_H 40.0f

static void poly(SDL_Renderer *r, const SDL_FPoint *p, int n, SDL_Color c);
static void corner(SDL_Renderer *r, float x, float y, float dx, float dy, float len, SDL_Color c);
typedef struct { float x, y, z; } Star;
static Star g_stars[160];

static void star_reset(Star *s, int at_back) {
    s->x = (float)(rand() % 2000 - 1000);
    s->y = (float)(rand() % 2000 - 1000);
    s->z = at_back ? 1000.0f : (float)(rand() % 1000 + 1);
}

static int g_radar; /* the radar is drawn on the main screen only */
static void draw_background(SDL_Renderer *r, float dt) {
    static float t;
    t += dt;
    vgradient(r, (SDL_FRect){0, 0, VW, VH}, (SDL_Color){3, 8, 20, 255}, (SDL_Color){6, 22, 40, 255});
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    /* a faint targeting grid, scrolling slowly */
    SDL_SetRenderDrawColor(r, 40, 140, 190, 14);
    float off = fmodf(t * 6.0f, 40.0f);
    for (float gx = -40 + off; gx < VW; gx += 40) SDL_RenderDrawLineF(r, gx, 0, gx, VH);
    for (float gy = -40 + off; gy < VH; gy += 40) SDL_RenderDrawLineF(r, 0, gy, VW, gy);
    for (int i = 0; i < (int)(sizeof g_stars / sizeof g_stars[0]); i++) { /* a slow warp */
        Star *s = &g_stars[i];
        float pz = s->z;
        s->z -= dt * 90.0f;
        if (s->z <= 1) { star_reset(s, 1); continue; }
        float x0 = VW * 0.68f + s->x / pz * 300, y0 = VH * 0.42f + s->y / pz * 300;
        float x1 = VW * 0.68f + s->x / s->z * 300, y1 = VH * 0.42f + s->y / s->z * 300;
        if (x1 < 0 || x1 >= VW || y1 < 0 || y1 >= VH) { star_reset(s, 1); continue; }
        float b = 1.0f - s->z / 1000.0f;
        SDL_SetRenderDrawColor(r, 150, 220, 255, (Uint8)(40 + 160 * b * b));
        SDL_RenderDrawLineF(r, x0, y0, x1, y1);
    }
    /* a planet rising at the bottom right, with a cyan rim of light */
    glow(r, VW - 40, VH + 380, 760, alpha(C_ACCENT, 0.32f));
    circle(r, VW - 40, VH + 380, 560, (SDL_Color){10, 34, 60, 255});
    circle(r, VW - 52, VH + 392, 556, (SDL_Color){5, 16, 32, 255});
    /* a radar behind the controllers panel: rings, a cross and a turning sweep */
    if (g_radar) {
    float rx = 768, ry = 492, rr = 64; /* under the controllers panel */
    for (int k = 1; k <= 3; k++) {
        float rad = rr * k / 3;
        SDL_FPoint pts[73];
        for (int i = 0; i <= 72; i++) pts[i] = (SDL_FPoint){rx + rad * cosf(i * 0.0872665f), ry + rad * sinf(i * 0.0872665f)};
        SDL_SetRenderDrawColor(r, 60, 180, 230, k == 3 ? 60 : 32);
        SDL_RenderDrawLinesF(r, pts, 73);
    }
    SDL_SetRenderDrawColor(r, 60, 180, 230, 20);
    SDL_RenderDrawLineF(r, rx - rr, ry, rx + rr, ry);
    SDL_RenderDrawLineF(r, rx, ry - rr, rx, ry + rr);
    float a0 = t * 1.2f;
    for (int i = 0; i < 24; i++) { /* the sweep: a fan that fades behind its leading edge */
        float a = a0 - i * 0.03f, a2 = a - 0.03f;
        SDL_Color c = {60, 200, 250, (Uint8)(90 * (1 - i / 24.0f) * (1 - i / 24.0f))};
        SDL_FPoint tri[3] = {{rx, ry}, {rx + rr * cosf(a), ry + rr * sinf(a)}, {rx + rr * cosf(a2), ry + rr * sinf(a2)}};
        poly(r, tri, 3, c);
    }
    }
    /* HUD corner marks */
    SDL_Color cm = {70, 190, 240, 110};
    corner(r, 20, 20, 1, 1, 26, cm);
    corner(r, VW - 20, 20, -1, 1, 26, cm);
    corner(r, 20, VH - 20, 1, -1, 26, cm);
    corner(r, VW - 20, VH - 20, -1, -1, 26, cm);
}

/* The update banner (top right): shown when a newer release is offered, and while it installs. */
static SDL_FRect update_banner(void) { return (SDL_FRect){VW - 64 - 300, 96, 300, 72}; }

static void draw_update_banner(SDL_Renderer *r, Uint32 now) {
    int st = updater_state();
    if (st != UPD_AVAILABLE && st != UPD_DOWNLOADING && st != UPD_INSTALLING && st != UPD_DONE && st != UPD_FAILED) return;
    SDL_FRect b = update_banner();
    float pulse = st == UPD_AVAILABLE ? 0.5f + 0.5f * sinf((float)now / 420.0f) : 0;
    rrect(r, b, 14, st == UPD_FAILED ? (SDL_Color){60, 24, 32, 255} : mix(C_CARD, (SDL_Color){30, 58, 110, 255}, pulse));
    const char *title = st == UPD_AVAILABLE ? "Update available" : st == UPD_FAILED ? "Update failed"
                      : st == UPD_DONE ? "Updated" : "Updating";
    text(r, title, b.x + 18, b.y + 12, 16, st == UPD_FAILED ? C_RED : C_TEXT);
    char line[160];
    if (st == UPD_AVAILABLE) snprintf(line, sizeof line, "v%s  " BULLET "  Y / click to install", updater_new_version());
    else snprintf(line, sizeof line, "%s", updater_message());
    char fit[160];
    ellipsize(fit, sizeof fit, line, 14, b.w - 36, 0);
    text(r, fit, b.x + 18, b.y + 40, 14, st == UPD_FAILED ? C_RED : C_MUTED);
}

/* Main-screen layout (logical 960x600). */
typedef struct { SDL_FRect disc_card, browse, lang, display_card, seg, fps_card, fps_seg, wide_card, wide_seg, res_card, res_seg, aa_card, aa_seg, up_card, up_seg, dist_card, dist_seg, coop_card, coop_seg, play, mods, online, quit, controls; } Layout;
static Layout main_layout(void) {
    Layout L;
    L.disc_card = (SDL_FRect){64, 190, 560, 76};
    L.browse = (SDL_FRect){64 + 560 - 22 - 124, 190 + 18, 124, 40};
    L.lang = (SDL_FRect){L.browse.x - 12 - 118, 190 + 18, 118, 40}; /* (a European disc only) */
    SDL_FRect *cards[8] = {&L.display_card, &L.fps_card, &L.wide_card, &L.res_card, &L.aa_card, &L.up_card, &L.dist_card, &L.coop_card};
    SDL_FRect *segs[8] = {&L.seg, &L.fps_seg, &L.wide_seg, &L.res_seg, &L.aa_seg, &L.up_seg, &L.dist_seg, &L.coop_seg};
    for (int i = 0; i < 8; i++) { /* the settings rows */
        float y = 271 + i * 30.0f;
        *cards[i] = (SDL_FRect){64, y, 560, 27};
        *segs[i] = (SDL_FRect){64 + 560 - 5 - 250, y + 2, 250, 23};
    }
    L.play = (SDL_FRect){64, 512, 236, 46};
    L.mods = (SDL_FRect){64 + 248, 512, 100, 46};
    L.online = (SDL_FRect){64 + 360, 512, 88, 46};
    L.quit = (SDL_FRect){64 + 460, 512, 100, 46};
    L.controls = (SDL_FRect){640, 420, VW - 64 - 640 + 16, 42}; /* (under the controllers) */
    return L;
}
static SDL_FRect item_rect(const Layout *L, int item) {
    return item == ITEM_DISC ? L->browse : item == ITEM_LANG ? L->lang : item == ITEM_DISPLAY ? L->seg : item == ITEM_FPS ? L->fps_seg
         : item == ITEM_WIDE ? L->wide_seg : item == ITEM_RES ? L->res_seg : item == ITEM_AA ? L->aa_seg : item == ITEM_UP ? L->up_seg : item == ITEM_DIST ? L->dist_seg : item == ITEM_COOP ? L->coop_seg : item == ITEM_CONTROLS ? L->controls : item == ITEM_PLAY ? L->play : item == ITEM_MODS ? L->mods : item == ITEM_ONLINE ? L->online : L->quit;
}

/* the Online page (logical 960x600) */
static SDL_FRect net_host_card(void) { return (SDL_FRect){64, 170, 560, 116}; }
static SDL_FRect net_players_seg(void) { return (SDL_FRect){176, 212, 210, 40}; }
static SDL_FRect net_host_btn(void) { return (SDL_FRect){64 + 560 - 22 - 124, 170 + 22, 124, 44}; }
static SDL_FRect net_join_card(void) { return (SDL_FRect){64, 298, 560, 104}; }
static SDL_FRect net_addr_field(void) { return (SDL_FRect){88, 344, 330, 40}; }
static SDL_FRect net_join_btn(void) { return (SDL_FRect){64 + 560 - 22 - 124, 298 + 46, 124, 40}; }
int netplay_host_start(int players);
int netplay_join_start(const char *addr);
int netplay_status(char *msg, size_t n);
void netplay_cancel(void);
int netplay_local_addresses(char *out, size_t n);

static SDL_FRect browse_list(void) { return (SDL_FRect){64, 164, VW - 128, BROWSE_ROWS * ROW_H + 16}; }
static SDL_FRect browse_back(void) { return (SDL_FRect){64, 44, 92, 34}; }

/* the Controls page: two columns of eleven, each with one place for a controller input or two for keys */
#define CTL_ROWS 11
static SDL_FRect ctl_tab(int i) { return (SDL_FRect){640 + i * 128.0f, 88, 128, 34}; }
static SDL_FRect ctl_row(int i) { return (SDL_FRect){64 + (i / CTL_ROWS) * 424.0f, 164 + (i % CTL_ROWS) * 31.5f, 408, 29}; }
static SDL_FRect ctl_cell(int i, int keys, int slot) {
    SDL_FRect b = ctl_row(i);
    return keys ? (SDL_FRect){b.x + 126 + slot * 141.0f, b.y + 2, 137, b.h - 4} : (SDL_FRect){b.x + 126, b.y + 2, 278, b.h - 4};
}
static SDL_FRect ctl_reset(void) { return (SDL_FRect){64, 520, 210, 36}; }

static float approach(float v, float target, float dt, float speed) { return v + (target - v) * (1 - expf(-dt * speed)); }

static void hints(SDL_Renderer *r, const char *const *items, int n) {
    /* items: pairs of (badge, label); a badge starting with '#' is a key cap, else a round button */
    float x = 64, cy = 574;
    for (int i = 0; i + 1 < n; i += 2) {
        const char *b = items[i];
        int round = b[0] != '#';
        SDL_Color c = !strcmp(b, "A") ? C_GREEN : !strcmp(b, "B") ? C_RED : !strcmp(b, "Y") ? C_AMBER : C_MUTED;
        x += badge(r, round ? b : b + 1, x, cy, c, round) + 8;
        x += text(r, items[i + 1], x, cy - 8.6f, 15, C_MUTED) + 22;
    }
}

/* Controllers panel (right of the cards): every connected controller with the player number it gets in
 * the game, in the same order the game assigns them (lowest free port, in connection order). */
#define MAX_PADS 8
static SDL_GameController *g_pads[MAX_PADS];
static int g_npads;

static void pads_add(int device_index) {
    SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(device_index);
    for (int i = 0; i < g_npads; i++)
        if (SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pads[i])) == id) return;
    if (g_npads == MAX_PADS) return;
    SDL_GameController *gc = SDL_GameControllerOpen(device_index);
    if (!gc) return;
    if (g_npads < 4) SDL_GameControllerSetPlayerIndex(gc, g_npads);
    g_pads[g_npads++] = gc;
}

static void pads_remove(SDL_JoystickID id) {
    for (int i = 0; i < g_npads; i++)
        if (SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pads[i])) == id) {
            SDL_GameControllerClose(g_pads[i]);
            memmove(&g_pads[i], &g_pads[i + 1], (size_t)(g_npads - i - 1) * sizeof g_pads[0]);
            g_npads--;
            for (int k = i; k < g_npads && k < 4; k++) SDL_GameControllerSetPlayerIndex(g_pads[k], k);
            return;
        }
}

static void draw_pads(SDL_Renderer *r, float fade) {
    static const SDL_Color player[4] = {{248, 113, 113, 255}, {96, 160, 255, 255}, {251, 191, 36, 255},
                                        {52, 211, 153, 255}}; /* the game's player colours */
    const float x = 656, w = VW - 64 - x;
    panel(r, (SDL_FRect){x - 16, 190, w + 32, 218}, 14, alpha(C_CARD, fade * 0.9f), alpha(C_FRAME_DIM, fade));
    chamfer(r, (SDL_FRect){x, 224, 10, 8}, 3, alpha(C_RING, fade));
    text_ex(r, "CONTROLLERS", x + 16, 222, 12, alpha(C_ACCENT_HI, fade), 2.2f, 1);
    hgradient(r, (SDL_FRect){x, 240, w, 1}, alpha(C_FRAME, fade), alpha(C_FRAME, 0));
    float y = 252;
    int shown = g_npads < 4 ? g_npads : 4;
    for (int i = 0; i < shown; i++, y += 30) {
        char label[2] = {(char)('1' + i), 0}, name[64];
        badge(r, label, x, y, alpha(player[i], fade), 1);
        const char *n = SDL_GameControllerName(g_pads[i]);
        snprintf(name, sizeof name, "%s", n ? n : "Controller");
        while (strlen(name) > 3 && text_w(name, 14, 0) > w - 34) { /* shorten long names */
            size_t l = strlen(name);
            memcpy(name + l - 4, "...", 4);
        }
        text(r, name, x + 32, y - 8, 14, alpha(C_TEXT, fade));
    }
    if (!g_npads) {
        badge(r, "1", x, y, alpha(player[0], fade), 1);
        text(r, "Keyboard", x + 32, y - 8, 14, alpha(C_TEXT, fade));
        y += 30;
    } else if (g_npads > 4) {
        char more[48];
        snprintf(more, sizeof more, "+%d more (not used)", g_npads - 4);
        text(r, more, x + 32, y - 8, 13, alpha(C_FAINT, fade));
        y += 26;
    }
    if (g_npads) {
        text(r, "Player 1 also has the keyboard.", x, y + 4, 12, alpha(C_FAINT, fade));
        y += 18;
    }
    text(r, "VS mode: up to 4 players.", x, y + 4, 12, alpha(C_FAINT, fade));
    if (y > 304) return; /* (several controllers: no room for the rest) */
    text(r, "Bots: Z on the character screen,", x, y + 22, 12, alpha(C_FAINT, fade));
    text(r, "then left/right and A to choose", x, y + 38, 12, alpha(C_FAINT, fade));
    text(r, "its character, then its handicap", x, y + 54, 12, alpha(C_FAINT, fade));
    text(r, "(Z again: random). L takes the", x, y + 70, 12, alpha(C_FAINT, fade));
    text(r, "last one out again.", x, y + 86, 12, alpha(C_FAINT, fade));
}

int launcher_run(const char *found_disc, int *fullscreen_io, char *disc_out, size_t disc_n) {
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint("SDL_JOYSTICK_HIDAPI_STEAMDECK", "1"); /* the Deck's own controls, also when not started from Steam */
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMECONTROLLER) != 0) return -1;
    input_load_mappings();
    if (getenv("SFA_FAKE_PAD")) SDL_JoystickAttachVirtual(SDL_JOYSTICK_TYPE_GAMECONTROLLER, 6, 15, 0); /* (testing) */
    load_settings();
    if (*fullscreen_io) g_fullscreen = 1;
    char msg[256] = "", tmp[1200];
    int disc_ok = 0;
    if (g_disc[0]) disc_ok = check_disc(g_disc, msg, sizeof msg);
    if (!disc_ok && found_disc) {
        snprintf(g_disc, sizeof g_disc, "%s", found_disc);
        disc_ok = check_disc(g_disc, msg, sizeof msg);
    }
    if (!disc_ok && !g_disc[0]) snprintf(msg, sizeof msg, "Choose your disc image (.iso or .gcm)");

    SDL_Window *win = SDL_CreateWindow("Star Fox: Assault (recompiled)", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       VW, VH, SDL_WINDOW_RESIZABLE | (g_fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0));
    if (!win) return -1;
    SDL_Renderer *r = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!r) r = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    if (!r) { SDL_DestroyWindow(win); return -1; }
    SDL_RenderSetLogicalSize(r, VW, VH);
    g_font_ok = font_init(r);
    g_round = make_round(r, 256, 0);
    g_glow = make_round(r, 256, 1);
    for (int i = 0; i < (int)(sizeof g_stars / sizeof g_stars[0]); i++) star_reset(&g_stars[i], 0);
    for (int i = 0; i < SDL_NumJoysticks(); i++) /* every controller can work the start screen */
        if (SDL_IsGameController(i)) pads_add(i);

    const char *script = getenv("SFA_LAUNCHER_SCRIPT"); /* testing: see below */
    if (g_check_updates && !getenv("SFA_NO_UPDATE_CHECK") && (!script || getenv("SFA_UPDATE_TEST"))) updater_check_start();
    int screen = SCREEN_MAIN, sel = disc_ok ? ITEM_PLAY : ITEM_DISC, bsel = 0, scroll = 0, result = 0;
    int stick_held = 0, msg_ok = disc_ok, dialog_open = 0, pad_input = 0, focus_visible = 0, hover = -1, bhover = -1;
    float hov[ITEM_COUNT] = {0}, seg_pos = g_fullscreen ? 1.0f : 0.0f, fps_pos = g_fps60 ? 1.0f : 0.0f, fade = 0;
    float res_pos = (float)res_index(g_res), wide_pos = (float)g_wide, coop_pos = g_coop ? 1.0f : 0.0f, dist_pos = g_far ? 1.0f : 0.0f, aa_pos = (float)aa_index(g_aa), up_pos = (float)up_index(g_up);
    int net_sel = 0, net_busy = 0, net_hover = -1; /* Online page: row 0 host, 1 join */
    int msel = 0, mscroll = 0, mhover = -1; /* Mods page: the row chosen (the last row opens the folder) */
    #define mods_rows() (mods_count() + (in_game_mode() ? 0 : 1))
    /* Controls page: cur_row -1 the tabs, 0-10 the controls, 11 Reset; cur_col counts the cells across */
    int ctl_keys = 0, cur_row = 0, cur_col = 0, ctl_hover = -1, ctl_said_ok = 1;
    int cap = -1, cap_slot = 0; /* waiting for the new input of this control */
    Uint32 cap_until = 0;
    unsigned cap_rest = 0; /* the axes that were let go since: one that's still held doesn't count */
    char ctl_said[120] = "";
    #define CTL_HIT(i, slot) ((i) * 2 + (slot)) /* what the mouse is on; then the tabs and Reset */
    enum { CTL_HIT_TAB = 100, CTL_HIT_RESET = 110 };
    char my_addr[200] = "";
    Uint32 last = SDL_GetTicks();
    Layout L = main_layout();

    /* open the disc picker: the system dialog, or the built-in browser */
    #define OPEN_PICKER(use_builtin)                                                           \
        do {                                                                                   \
            if (!(use_builtin) && dialog_available()) {                                        \
                dialog_start(win);                                                             \
                dialog_open = 1;                                                               \
                printf("[launcher] opening the system file dialog in %s\n", g_dialog.start);   \
            }                                                                                  \
            else {                                                                             \
                screen = SCREEN_BROWSE;                                                        \
                start_folder(tmp, sizeof tmp);                                                 \
                if (tmp[0] && path_is_dir(tmp)) list_dir(tmp); else list_places();           \
                bsel = scroll = 0;                                                             \
                if (g_disc[0])                                                                 \
                    for (int i_ = 0; i_ < g_nentries; i_++)                                    \
                        if (g_entries[i_].kind == K_DISC && !strcmp(g_entries[i_].name, base_name(g_disc))) bsel = i_; \
            }                                                                                  \
        } while (0)

    for (int running = 1; running;) {
        int move = 0, side = 0, act = 0, back = 0, play = 0, clicked = -1, wheel = 0, seg_click = -1, fps_click = -1, res_click = -1, wide_click = -1, coop_click = -1, dist_click = -1, aa_click = -1, up_click = -1, update = 0;
        int ctl_clear = 0; /* Delete on the Controls page: no key or button here */
        int bksp = 0, net_click = -1, players_click = -1;
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) { running = 0; result = 0; }
            if (dialog_open) continue; /* the system dialog has the input */
            if (cap >= 0) { /* the Controls page is waiting for a key or a button: everything else rests */
                int from = -2;
                if (e.type == SDL_KEYDOWN && !e.key.repeat) {
                    int sc = e.key.keysym.scancode;
                    if (sc == SDL_SCANCODE_ESCAPE) { cap = -1; continue; }
                    if (ctl_keys && sc == SDL_SCANCODE_F11) { snprintf(ctl_said, sizeof ctl_said, "F11 is for full screen: choose another key"); ctl_said_ok = 0; continue; }
                    if (ctl_keys && sc) from = controls_set_key(cap, cap_slot, sc);
                } else if (!ctl_keys && (e.type == SDL_CONTROLLERBUTTONDOWN || e.type == SDL_CONTROLLERAXISMOTION)) {
                    int code = controls_pad_event(&e);
                    if (e.type == SDL_CONTROLLERAXISMOTION) {
                        unsigned bit = 1u << e.caxis.axis;
                        if (e.caxis.value > -8000 && e.caxis.value < 8000) cap_rest |= bit;
                        if (!(cap_rest & bit)) continue;
                    }
                    if (code >= 0) { from = controls_set_pad(cap, code); stick_held = 0; }
                } else if (e.type == SDL_MOUSEBUTTONDOWN) { cap = -1; continue; }
                else if (e.type == SDL_JOYDEVICEADDED) input_generic_mapping(e.jdevice.which);
                else if (e.type == SDL_CONTROLLERDEVICEADDED) pads_add(e.cdevice.which);
                else if (e.type == SDL_CONTROLLERDEVICEREMOVED) pads_remove(e.cdevice.which);
                if (from > -2) {
                    ctl_said_ok = 1;
                    ctl_said[0] = 0;
                    if (from >= 0) { /* another control had it */
                        char now_[64];
                        if (ctl_keys) { controls_key_name(from, 0, now_, sizeof now_); if (!now_[0]) controls_key_name(from, 1, now_, sizeof now_); }
                        else controls_pad_name(from, g_npads ? g_pads[0] : NULL, now_, sizeof now_);
                        if (now_[0]) snprintf(ctl_said, sizeof ctl_said, "%s had that one: it's on %s now", controls_label(from), now_);
                        else { snprintf(ctl_said, sizeof ctl_said, "%s had that one: it has no %s now", controls_label(from), ctl_keys ? "key" : "button"); ctl_said_ok = 0; }
                    }
                    if (controls_save()) { snprintf(ctl_said, sizeof ctl_said, "Couldn't save user/controls.cfg"); ctl_said_ok = 0; }
                    cap = -1;
                }
                continue;
            }
            if (e.type == SDL_KEYDOWN) {
                pad_input = 0;
                focus_visible = 1;
                switch (e.key.keysym.sym) {
                case SDLK_UP: move = -1; break;
                case SDLK_DOWN: move = 1; break;
                case SDLK_LEFT: side = -1; break;
                case SDLK_RIGHT: side = 1; break;
                case SDLK_PAGEUP: move = -BROWSE_ROWS; break;
                case SDLK_PAGEDOWN: move = BROWSE_ROWS; break;
                case SDLK_RETURN: case SDLK_KP_ENTER: case SDLK_SPACE:
                    if (e.key.keysym.mod & KMOD_ALT) {
                        g_fullscreen = !g_fullscreen;
                        SDL_SetWindowFullscreen(win, g_fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
                    } else act = 1;
                    break;
                case SDLK_ESCAPE: back = 1; break;
                case SDLK_BACKSPACE: if (screen == SCREEN_NET) bksp = 1; else back = 1; break;
                case SDLK_v: /* Ctrl+V pastes an address */
                    if (screen == SCREEN_NET && (e.key.keysym.mod & KMOD_CTRL) && SDL_HasClipboardText()) {
                        char *cb = SDL_GetClipboardText();
                        for (const char *q = cb; q && *q && strlen(g_net_addr) < 60; q++)
                            if ((*q >= '0' && *q <= '9') || (*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || *q == '.' || *q == ':' || *q == '-')
                                { size_t L_ = strlen(g_net_addr); g_net_addr[L_] = *q; g_net_addr[L_ + 1] = 0; }
                        SDL_free(cb);
                    }
                    break;
                case SDLK_DELETE: ctl_clear = 1; break;
                case SDLK_u: if (screen != SCREEN_NET) update = 1; break;
                case SDLK_F11:
                    g_fullscreen = !g_fullscreen;
                    SDL_SetWindowFullscreen(win, g_fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
                    break;
                default: break;
                }
            } else if (e.type == SDL_JOYDEVICEADDED) {
                input_generic_mapping(e.jdevice.which);
            } else if (e.type == SDL_CONTROLLERDEVICEADDED) {
                pads_add(e.cdevice.which);
            } else if (e.type == SDL_CONTROLLERDEVICEREMOVED) {
                pads_remove(e.cdevice.which);
            } else if (e.type == SDL_CONTROLLERBUTTONDOWN) {
                pad_input = 1;
                focus_visible = 1;
                switch (e.cbutton.button) {
                case SDL_CONTROLLER_BUTTON_DPAD_UP: move = -1; break;
                case SDL_CONTROLLER_BUTTON_DPAD_DOWN: move = 1; break;
                case SDL_CONTROLLER_BUTTON_DPAD_LEFT: side = -1; break;
                case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: side = 1; break;
                case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: move = -BROWSE_ROWS; break;
                case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: move = BROWSE_ROWS; break;
                case SDL_CONTROLLER_BUTTON_A: act = 1; break;
                case SDL_CONTROLLER_BUTTON_B: back = 1; break;
                case SDL_CONTROLLER_BUTTON_START: play = 1; break;
                case SDL_CONTROLLER_BUTTON_Y: update = 1; break;
                default: break;
                }
            } else if (e.type == SDL_CONTROLLERAXISMOTION &&
                       (e.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY || e.caxis.axis == SDL_CONTROLLER_AXIS_LEFTX)) {
                int v = e.caxis.value, y = e.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY;
                if (!stick_held && (v < -20000 || v > 20000)) {
                    if (y) move = v < 0 ? -1 : 1; else side = v < 0 ? -1 : 1;
                    stick_held = 1 + y;
                    pad_input = focus_visible = 1;
                } else if (stick_held == 1 + y && v > -8000 && v < 8000) stick_held = 0;
            } else if (e.type == SDL_MOUSEMOTION || e.type == SDL_MOUSEBUTTONDOWN) {
                int mx = e.type == SDL_MOUSEMOTION ? e.motion.x : e.button.x;
                int my = e.type == SDL_MOUSEMOTION ? e.motion.y : e.button.y;
                /* hover follows the mouse only once it really moves (a window opening under the
                 * pointer, or the keyboard/controller in use, shouldn't jump the selection) */
                static int mouse_x = -1, mouse_y = -1;
                if (e.type == SDL_MOUSEMOTION) { /* the pointer's place on the screen, not in the window */
                    int gx, gy;
                    SDL_GetGlobalMouseState(&gx, &gy);
                    int first = mouse_x < 0, still = abs(gx - mouse_x) < 3 && abs(gy - mouse_y) < 3;
                    if (first || still) {
                        if (first) { mouse_x = gx; mouse_y = gy; }
                        continue;
                    }
                    mouse_x = gx;
                    mouse_y = gy;
                }
                pad_input = 0;
                focus_visible = 0;
                int hit = -1;
                if (screen == SCREEN_MAIN) {
                    if (g_disc_pal && inside(L.lang, mx, my)) hit = ITEM_LANG;
                    else if (inside(L.disc_card, mx, my)) hit = ITEM_DISC;
                    else if (inside(L.controls, mx, my)) hit = ITEM_CONTROLS;
                    else if (inside(L.display_card, mx, my)) hit = ITEM_DISPLAY;
                    else if (inside(L.fps_card, mx, my)) hit = ITEM_FPS;
                    else if (inside(L.wide_card, mx, my)) hit = ITEM_WIDE;
                    else if (inside(L.res_card, mx, my)) hit = ITEM_RES;
                    else if (inside(L.aa_card, mx, my)) hit = ITEM_AA;
                    else if (inside(L.up_card, mx, my)) hit = ITEM_UP;
                    else if (inside(L.dist_card, mx, my)) hit = ITEM_DIST;
                    else if (SHOW_COOP && inside(L.coop_card, mx, my)) hit = ITEM_COOP;
                    else if (inside(L.play, mx, my)) hit = ITEM_PLAY;
                    else if (inside(L.mods, mx, my)) hit = ITEM_MODS;
                    else if (SHOW_ONLINE && inside(L.online, mx, my)) hit = ITEM_ONLINE;
                    else if (inside(L.quit, mx, my)) hit = ITEM_QUIT;
                    hover = hit;
                    if (hit >= 0) sel = hit;
                    if (hit == ITEM_DISPLAY && e.type == SDL_MOUSEBUTTONDOWN)
                        seg_click = inside(L.seg, mx, my) ? (mx >= L.seg.x + L.seg.w / 2) : !g_fullscreen;
                    if (hit == ITEM_FPS && e.type == SDL_MOUSEBUTTONDOWN)
                        fps_click = inside(L.fps_seg, mx, my) ? (mx >= L.fps_seg.x + L.fps_seg.w / 2) : !g_fps60;
                    if (hit == ITEM_DIST && e.type == SDL_MOUSEBUTTONDOWN)
                        dist_click = inside(L.dist_seg, mx, my) ? (mx >= L.dist_seg.x + L.dist_seg.w / 2) : !g_far;
                    if (hit == ITEM_COOP && e.type == SDL_MOUSEBUTTONDOWN)
                        coop_click = inside(L.coop_seg, mx, my) ? (mx >= L.coop_seg.x + L.coop_seg.w / 2) : !g_coop;
                    if (hit == ITEM_WIDE && e.type == SDL_MOUSEBUTTONDOWN)
                        wide_click = inside(L.wide_seg, mx, my) ? (int)((mx - L.wide_seg.x) * 3 / L.wide_seg.w) : (g_wide + 1) % 3;
                    if (hit == ITEM_AA && e.type == SDL_MOUSEBUTTONDOWN)
                        aa_click = inside(L.aa_seg, mx, my) ? (int)((mx - L.aa_seg.x) * 4 / L.aa_seg.w) : (aa_index(g_aa) + 1) % 4;
                    if (hit == ITEM_UP && e.type == SDL_MOUSEBUTTONDOWN)
                        up_click = inside(L.up_seg, mx, my) ? (int)((mx - L.up_seg.x) * 3 / L.up_seg.w) : (up_index(g_up) + 1) % 3;
                    if (hit == ITEM_RES && e.type == SDL_MOUSEBUTTONDOWN)
                        res_click = inside(L.res_seg, mx, my) ? (int)((mx - L.res_seg.x) * 5 / L.res_seg.w)
                                                               : (res_index(g_res) + 1) % 5;
                } else if (screen == SCREEN_MODS) {
                    SDL_FRect list = browse_list();
                    mhover = -1;
                    if (inside(browse_back(), mx, my)) hit = mhover = -2;
                    else if (inside(list, mx, my) && my >= list.y + 8) {
                        int k = (int)((my - list.y - 8) / ROW_H);
                        if (k < BROWSE_ROWS && mscroll + k < mods_rows()) { mhover = mscroll + k; msel = mhover; hit = mhover; }
                    }
                } else if (screen == SCREEN_CONTROLS) {
                    ctl_hover = -1;
                    if (inside(browse_back(), mx, my)) hit = ctl_hover = -2;
                    else if (inside(ctl_reset(), mx, my)) { hit = ctl_hover = CTL_HIT_RESET; cur_row = CTL_ROWS; }
                    for (int i = 0; i < 2; i++) if (inside(ctl_tab(i), mx, my)) { hit = ctl_hover = CTL_HIT_TAB + i; cur_row = -1; }
                    for (int i = 0; i < CTL_COUNT; i++)
                        for (int k = 0; k <= ctl_keys; k++)
                            if (inside(ctl_cell(i, ctl_keys, k), mx, my)) {
                                hit = ctl_hover = CTL_HIT(i, k);
                                cur_row = i % CTL_ROWS;
                                cur_col = (i / CTL_ROWS) * (1 + ctl_keys) + k;
                            }
                } else if (screen == SCREEN_NET) {
                    net_hover = -1;
                    if (inside(browse_back(), mx, my)) hit = -2;
                    else if (inside(net_host_btn(), mx, my)) net_hover = 0;
                    else if (inside(net_players_seg(), mx, my)) net_hover = 2;
                    else if (inside(net_join_btn(), mx, my)) net_hover = 1;
                    else if (inside(net_addr_field(), mx, my)) net_hover = 3;
                    else if (inside(net_host_card(), mx, my)) net_hover = 4;
                    else if (inside(net_join_card(), mx, my)) net_hover = 5;
                    if (net_hover >= 0 && !net_busy) net_sel = (net_hover == 1 || net_hover == 3 || net_hover == 5);
                    if (e.type == SDL_MOUSEBUTTONDOWN && e.button.button == SDL_BUTTON_LEFT) {
                        net_click = net_hover;
                        if (net_hover == 2) {
                            SDL_FRect sg = net_players_seg();
                            players_click = 2 + (int)((mx - sg.x) * 3 / sg.w);
                        }
                    }
                } else {
                    SDL_FRect list = browse_list();
                    bhover = -1;
                    if (inside(browse_back(), mx, my)) hit = bhover = -2;
                    else if (inside(list, mx, my) && my >= list.y + 8) {
                        int k = (int)((my - list.y - 8) / ROW_H);
                        if (k < BROWSE_ROWS && scroll + k < g_nentries) { hit = scroll + k; bsel = hit; bhover = hit; }
                    }
                }
                if (e.type == SDL_MOUSEBUTTONDOWN && e.button.button == SDL_BUTTON_LEFT && screen == SCREEN_MAIN &&
                    inside(update_banner(), mx, my))
                    update = 1;
                if (e.type == SDL_MOUSEBUTTONDOWN && e.button.button == SDL_BUTTON_LEFT) {
                    if (hit == -2) back = 1;
                    else if (hit >= 0) clicked = hit;
                }
                if (e.type == SDL_MOUSEBUTTONDOWN && e.button.button == SDL_BUTTON_RIGHT) back = 1;
            } else if (e.type == SDL_TEXTINPUT && screen == SCREEN_NET && !net_busy) {
                /* the address being typed (letters too: a host name works) */
                if (!(SDL_GetModState() & KMOD_CTRL))
                    for (const char *q = e.text.text; *q && strlen(g_net_addr) < 60; q++)
                        if ((*q >= '0' && *q <= '9') || (*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || *q == '.' || *q == ':' || *q == '-') {
                            size_t L_ = strlen(g_net_addr);
                            g_net_addr[L_] = *q;
                            g_net_addr[L_ + 1] = 0;
                            net_sel = 1;
                        }
            } else if (e.type == SDL_MOUSEWHEEL) {
                wheel = -e.wheel.y * 3;
            }
        }

        /* SFA_LAUNCHER_SCRIPT=down,enter,...: testing aid; every 0.6 s, save a screenshot to
         * build/GF7E01/launcher_NN.bmp, then press the next key (up down left right pgdn enter esc
         * start); it always uses the built-in browser */
        static Uint32 script_next;
        static int shot_n, take_shot;
        if (script && SDL_GetTicks() >= script_next) {
            script_next = SDL_GetTicks() + 600;
            take_shot = 1;
            focus_visible = 1;
            if (!*script) { running = 0; result = 0; }
            size_t n = strcspn(script, ",");
            if (!strncmp(script, "up", n) && n == 2) move = -1;
            else if (!strncmp(script, "down", n) && n == 4) move = 1;
            else if (!strncmp(script, "left", n) && n == 4) side = -1;
            else if (!strncmp(script, "right", n) && n == 5) side = 1;
            else if (!strncmp(script, "pgdn", n) && n == 4) move = BROWSE_ROWS;
            else if (!strncmp(script, "enter", n) && n == 5) act = 1;
            else if (!strncmp(script, "esc", n) && n == 3) back = 1;
            else if (!strncmp(script, "start", n) && n == 5) play = 1;
            else if (!strncmp(script, "del", n) && n == 3) ctl_clear = 1;
            else if (n > 4 && !strncmp(script, "pad-", 4)) { /* a controller's button, or an axis: 100 + 2 * axis (+ 1: negative) */
                int c = atoi(script + 4);
                SDL_Event k = {0};
                if (c < 100) { k.type = SDL_CONTROLLERBUTTONDOWN; k.cbutton.button = (Uint8)c; }
                else { k.type = SDL_CONTROLLERAXISMOTION; k.caxis.axis = (Uint8)((c - 100) / 2); k.caxis.value = c & 1 ? -32000 : 32000; }
                SDL_PushEvent(&k);
            }
            else if (n > 4 && !strncmp(script, "key-", 4)) { /* a real key event, for the Controls page (a scancode's number) */
                SDL_Event k = {0};
                k.type = SDL_KEYDOWN;
                k.key.keysym.scancode = (SDL_Scancode)atoi(script + 4);
                k.key.keysym.sym = SDL_GetKeyFromScancode(k.key.keysym.scancode);
                SDL_PushEvent(&k);
            }
            else if (!strncmp(script, "update", n) && n == 6) update = 1;
            script += n + (script[n] == ',');
        }

        /* the system dialog finished */
        if (dialog_open && SDL_AtomicGet(&g_dialog.done)) {
            SDL_WaitThread(g_dialog_thread, NULL);
            g_dialog_thread = NULL;
            dialog_open = 0;
            printf("[launcher] file dialog: %s", g_dialog.result == 1 ? "picked " : g_dialog.result == 0 ? "cancelled" : "unavailable");
            if (g_dialog.result == 1) printf("%s", g_dialog.path);
            if (g_dialog.error) printf(" (error 0x%X)", (unsigned)g_dialog.error);
            printf("\n");
            fflush(stdout);
            if (g_dialog.result == 1) {
                char m[256];
                int ok = check_disc(g_dialog.path, m, sizeof m);
                snprintf(msg, sizeof msg, "%s", m);
                msg_ok = ok;
                if (ok) {
                    snprintf(g_disc, sizeof g_disc, "%s", g_dialog.path);
                    disc_ok = 1;
                    save_settings();
                    sel = ITEM_PLAY;
                }
            } else if (g_dialog.result < 0) {
                OPEN_PICKER(1); /* no dialog program after all */
            }
            SDL_RaiseWindow(win);
        }

        if (screen == SCREEN_MAIN && !dialog_open) {
            if (clicked >= 0) { sel = clicked; act = (clicked != ITEM_DISPLAY || seg_click < 0) && (clicked != ITEM_FPS || fps_click < 0) && (clicked != ITEM_RES || res_click < 0) && (clicked != ITEM_WIDE || wide_click < 0) && (clicked != ITEM_AA || aa_click < 0) && (clicked != ITEM_UP || up_click < 0) && (clicked != ITEM_COOP || coop_click < 0) && (clicked != ITEM_DIST || dist_click < 0); }
            if (up_click >= 0 && up_click < 3 && k_up_value[up_click] != g_up) { g_up = k_up_value[up_click]; save_settings(); }
            if (aa_click >= 0 && aa_click < 4 && k_aa_value[aa_click] != g_aa) { g_aa = k_aa_value[aa_click]; save_settings(); }
            if (wide_click >= 0 && wide_click != g_wide) { g_wide = wide_click; save_settings(); }
            if (coop_click >= 0 && coop_click != g_coop) { g_coop = coop_click; save_settings(); }
            if (dist_click >= 0 && dist_click != g_far) { g_far = dist_click; save_settings(); }
            if (res_click >= 0 && res_click < 5 && k_res_value[res_click] != g_res) { g_res = k_res_value[res_click]; save_settings(); }
            if (fps_click >= 0 && fps_click != g_fps60) { g_fps60 = fps_click; save_settings(); }
            if (seg_click >= 0 && seg_click != g_fullscreen) {
                g_fullscreen = seg_click;
                SDL_SetWindowFullscreen(win, g_fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
                save_settings();
            }
            if (move) { /* rows: disc, display, frame rate, resolution, then play | quit */
                static const int rows[12] = {ITEM_DISC, ITEM_LANG, ITEM_DISPLAY, ITEM_FPS, ITEM_WIDE, ITEM_RES, ITEM_AA, ITEM_UP, ITEM_DIST, ITEM_COOP, ITEM_CONTROLS, ITEM_PLAY};
                int row = 11;
                for (int i = 0; i < 11; i++) if (rows[i] == sel) row = i;
                row = (row + (move > 0 ? 1 : 11)) % 12;
                if (rows[row] == ITEM_LANG && !g_disc_pal) row = (row + (move > 0 ? 1 : 11)) % 12; /* (European disc only) */
                if (rows[row] == ITEM_COOP && !SHOW_COOP) row = (row + (move > 0 ? 1 : 11)) % 12;
                sel = rows[row];
            }
            if (side) {
                if (sel == ITEM_DISPLAY && (side > 0) != g_fullscreen) {
                    g_fullscreen = side > 0;
                    SDL_SetWindowFullscreen(win, g_fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
                    save_settings();
                } else if (sel == ITEM_FPS && (side > 0) != g_fps60) {
                    g_fps60 = side > 0;
                    save_settings();
                } else if (sel == ITEM_WIDE) {
                    int i = g_wide + (side > 0 ? 1 : -1);
                    if (i >= 0 && i <= 2) { g_wide = i; save_settings(); }
                } else if (sel == ITEM_LANG && g_disc_pal) {
                    g_lang = (g_lang + (side > 0 ? 1 : 4)) % 5;
                    save_settings();
                } else if (sel == ITEM_DIST && (side > 0) != g_far) {
                    g_far = side > 0;
                    save_settings();
                } else if (sel == ITEM_COOP && (side > 0) != g_coop) {
                    g_coop = side > 0;
                    save_settings();
                } else if (sel == ITEM_DISC && side > 0) sel = ITEM_CONTROLS; /* (to its right) */
                else if (sel == ITEM_CONTROLS && side < 0) sel = ITEM_DIST;
                else if (sel == ITEM_UP) {
                    int i = up_index(g_up) + (side > 0 ? 1 : -1);
                    if (i >= 0 && i < 3) { g_up = k_up_value[i]; save_settings(); }
                } else if (sel == ITEM_AA) {
                    int i = aa_index(g_aa) + (side > 0 ? 1 : -1);
                    if (i >= 0 && i < 4) { g_aa = k_aa_value[i]; save_settings(); }
                } else if (sel == ITEM_RES) {
                    int i = res_index(g_res) + (side > 0 ? 1 : -1);
                    if (i >= 0 && i < 5) { g_res = k_res_value[i]; save_settings(); }
                } else if (sel == ITEM_PLAY || sel == ITEM_MODS || sel == ITEM_ONLINE || sel == ITEM_QUIT) {
                    sel += side > 0 ? 1 : -1;
                    if (!SHOW_ONLINE && sel == ITEM_ONLINE) sel += side > 0 ? 1 : -1;
                    if (sel < ITEM_PLAY) sel = ITEM_PLAY;
                    if (sel > ITEM_QUIT) sel = ITEM_QUIT;
                }
            }
            if (back) sel = ITEM_QUIT;
            if (update) updater_install_start(); /* only does something when an update is offered */
            if (play && disc_ok) { result = 1; running = 0; }
            if (act) {
                switch (sel) {
                case ITEM_PLAY:
                    if (disc_ok) { result = 1; running = 0; }
                    else { snprintf(msg, sizeof msg, "Choose your disc image first"); msg_ok = 0; sel = ITEM_DISC; }
                    break;
                case ITEM_DISC: /* testing: SFA_LAUNCHER_DIALOG=1 lets a script use the system dialog */
                    OPEN_PICKER(pad_input || (script && !getenv("SFA_LAUNCHER_DIALOG")) || in_game_mode());
                    break;
                case ITEM_DISPLAY:
                    g_fullscreen = !g_fullscreen;
                    SDL_SetWindowFullscreen(win, g_fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
                    save_settings();
                    break;
                case ITEM_FPS:
                    g_fps60 = !g_fps60;
                    save_settings();
                    break;
                case ITEM_WIDE:
                    g_wide = (g_wide + 1) % 3;
                    save_settings();
                    break;
                case ITEM_LANG:
                    g_lang = (g_lang + 1) % 5;
                    save_settings();
                    break;
                case ITEM_DIST:
                    g_far = !g_far;
                    save_settings();
                    break;
                case ITEM_COOP:
                    g_coop = !g_coop;
                    save_settings();
                    break;
                case ITEM_UP:
                    g_up = k_up_value[(up_index(g_up) + 1) % 3];
                    save_settings();
                    break;
                case ITEM_AA:
                    g_aa = k_aa_value[(aa_index(g_aa) + 1) % 4];
                    save_settings();
                    break;
                case ITEM_RES:
                    g_res = k_res_value[(res_index(g_res) + 1) % 5];
                    save_settings();
                    break;
                case ITEM_CONTROLS:
                    screen = SCREEN_CONTROLS;
                    ctl_keys = !(g_npads && (pad_input || clicked >= 0 || script)); /* what's in use now */
                    cur_row = cur_col = 0;
                    ctl_hover = -1;
                    ctl_said[0] = 0;
                    break;
                case ITEM_MODS:
                    screen = SCREEN_MODS;
                    mods_scan();
                    msel = mscroll = 0;
                    break;
                case ITEM_ONLINE:
                    if (!disc_ok) { snprintf(msg, sizeof msg, "Choose your disc image first"); msg_ok = 0; sel = ITEM_DISC; break; }
                    screen = SCREEN_NET;
                    net_sel = g_net_addr[0] ? 1 : 0;
                    if (!my_addr[0] && !netplay_local_addresses(my_addr, sizeof my_addr)) snprintf(my_addr, sizeof my_addr, "(not on a network)");
                    SDL_StartTextInput();
                    break;
                case ITEM_QUIT: result = 0; running = 0; break;
                }
            }
        } else if (screen == SCREEN_MODS) {
            int rows = mods_rows(), n = mods_count();
            if (clicked >= 0) { msel = clicked; act = 1; }
            if (move == 1 || move == -1) {
                msel += move;
                if (msel < 0) msel = 0;
                if (msel >= rows) msel = rows - 1;
            } else if (move || side) { /* LB/RB, Page Up/Down or left/right: the chosen mod moves up or down */
                int d = (move ? move : side) > 0 ? 1 : -1;
                if (msel < n) { msel = mods_move(msel, d); mods_save(); }
            }
            if (wheel) {
                mscroll += wheel;
                if (mscroll > rows - BROWSE_ROWS) mscroll = rows - BROWSE_ROWS;
                if (mscroll < 0) mscroll = 0;
            }
            if (act && msel >= 0 && msel < rows) {
                if (msel < n) { mods_set(msel, !mods_on(msel)); mods_save(); }
                else mods_open_folder();
            }
            if (play && disc_ok) { mods_save(); result = 1; running = 0; }
            if (back) { mods_save(); screen = SCREEN_MAIN; sel = ITEM_MODS; }
            if (msel < mscroll) mscroll = msel;
            if (msel >= mscroll + BROWSE_ROWS) mscroll = msel - BROWSE_ROWS + 1;
        } else if (screen == SCREEN_CONTROLS) {
            int cols;
            if (cap >= 0 && (int)(SDL_GetTicks() - cap_until) >= 0) cap = -1; /* nothing was pressed */
            if (clicked >= CTL_HIT_TAB && clicked < CTL_HIT_RESET) {
                if (ctl_keys != clicked - CTL_HIT_TAB) { ctl_keys = !ctl_keys; ctl_said[0] = 0; }
            } else if (clicked >= 0) act = 1; /* (the pointer chose the place) */
            if (move == 1 || move == -1) {
                cur_row += move;
                if (cur_row < -1) cur_row = CTL_ROWS;
                if (cur_row > CTL_ROWS) cur_row = -1;
            }
            cols = 2 * (1 + ctl_keys);
            if (cur_row == -1 && (side || act)) { ctl_keys = side ? side > 0 : !ctl_keys; ctl_said[0] = 0; act = 0; }
            else if (side && cur_row < CTL_ROWS) cur_col = (cur_col + (side > 0 ? 1 : cols - 1)) % cols;
            cols = 2 * (1 + ctl_keys);
            if (cur_col >= cols) cur_col = cols - 1;
            if (cur_row == CTL_ROWS && act) {
                controls_reset();
                ctl_said_ok = !controls_save();
                snprintf(ctl_said, sizeof ctl_said, "%s", ctl_said_ok ? "The usual buttons and keys are back" : "Couldn't save user/controls.cfg");
            } else if (cur_row >= 0 && cur_row < CTL_ROWS) {
                int i = cur_col / (1 + ctl_keys) * CTL_ROWS + cur_row, slot = ctl_keys ? cur_col % 2 : 0;
                if (act && !ctl_keys && !g_npads) {
                    snprintf(ctl_said, sizeof ctl_said, "Connect a controller to change its buttons");
                    ctl_said_ok = 0;
                } else if (act) {
                    cap = i;
                    cap_slot = slot;
                    cap_until = SDL_GetTicks() + 6000;
                    cap_rest = 0;
                    for (int a = 0; a < SDL_CONTROLLER_AXIS_MAX; a++) {
                        int held = 0;
                        for (int k = 0; k < g_npads; k++) {
                            int v = SDL_GameControllerGetAxis(g_pads[k], (SDL_GameControllerAxis)a);
                            held |= v > 8000 || v < -8000;
                        }
                        if (!held) cap_rest |= 1u << a;
                    }
                    ctl_said[0] = 0;
                } else if (ctl_clear) {
                    if (ctl_keys) controls_clear_key(i, slot);
                    else controls_clear_pad(i);
                    ctl_said_ok = !controls_save();
                    snprintf(ctl_said, sizeof ctl_said, "%s", ctl_said_ok ? "" : "Couldn't save user/controls.cfg");
                }
            }
            if (play && disc_ok) { result = 1; running = 0; }
            if (back) { screen = SCREEN_MAIN; sel = ITEM_CONTROLS; }
        } else if (screen == SCREEN_NET) {
            char nmsg[200];
            int ns = netplay_status(nmsg, sizeof nmsg);
            if (net_busy) {
                if (ns == 2) { result = 1; running = 0; } /* connected: the game starts */
                else if (ns != 1) net_busy = 0;            /* failed or cancelled: the message stays */
                if (back || act || net_click >= 0) { netplay_cancel(); net_busy = 0; }
            } else {
                if (move) net_sel = !net_sel;
                if (players_click >= 2) { g_net_players = players_click > 4 ? 4 : players_click; save_settings(); net_sel = 0; }
                else if (side && net_sel == 0) {
                    g_net_players += side;
                    if (g_net_players < 2) g_net_players = 2;
                    if (g_net_players > 4) g_net_players = 4;
                    save_settings();
                }
                if (bksp && g_net_addr[0]) g_net_addr[strlen(g_net_addr) - 1] = 0;
                if (net_click == 0) { net_sel = 0; act = 1; }
                if (net_click == 1) { net_sel = 1; act = 1; }
                if (act || play) {
                    if (net_sel == 0) { netplay_host_start(g_net_players); net_busy = 1; }
                    else if (g_net_addr[0]) { save_settings(); netplay_join_start(g_net_addr); net_busy = 1; }
                }
                if (back) { screen = SCREEN_MAIN; sel = ITEM_ONLINE; SDL_StopTextInput(); }
            }
        } else if (screen == SCREEN_BROWSE) {
            if (clicked >= 0) { bsel = clicked; act = 1; }
            if (move) {
                bsel += move;
                if (bsel < 0) bsel = 0;
                if (bsel >= g_nentries) bsel = g_nentries - 1;
            }
            if (wheel) {
                scroll += wheel;
                if (scroll > g_nentries - BROWSE_ROWS) scroll = g_nentries - BROWSE_ROWS;
                if (scroll < 0) scroll = 0;
            }
            if (play && disc_ok) { result = 1; running = 0; }
            if (back) {
                if (g_cwd[0]) { act = 1; bsel = 0; } /* up one folder */
                else { screen = SCREEN_MAIN; act = 0; }
            }
            if (act && g_nentries > 0 && bsel >= 0 && bsel < g_nentries) {
                Entry en = g_entries[bsel];
                if (en.kind == K_UP) {
                    char up[1100], before[1100];
                    snprintf(up, sizeof up, "%s", g_cwd);
                    snprintf(before, sizeof before, "%s", up);
                    parent_of(up);
                    if (!up[0] || !strcmp(up, before)) list_places();
                    else list_dir(up);
                    bsel = scroll = 0;
                } else if (en.kind == K_DIR || en.kind == K_PLACE) {
                    list_dir(en.path);
                    bsel = scroll = 0;
                } else if (en.kind == K_DISC || en.kind == K_COMPRESSED) {
                    char m[256];
                    int ok = check_disc(en.path, m, sizeof m);
                    snprintf(msg, sizeof msg, "%s", m);
                    msg_ok = ok;
                    if (ok) {
                        snprintf(g_disc, sizeof g_disc, "%s", en.path);
                        disc_ok = 1;
                        save_settings();
                        screen = SCREEN_MAIN;
                        sel = ITEM_PLAY;
                    }
                }
            }
            if (bsel < scroll) scroll = bsel;
            if (bsel >= scroll + BROWSE_ROWS) scroll = bsel - BROWSE_ROWS + 1;
        }

        /* ---- draw ---- */
        Uint32 now = SDL_GetTicks();
        float dt = (float)(now - last) / 1000.0f;
        if (dt > 0.1f) dt = 0.1f;
        last = now;
        fade = approach(fade, 1, dt, 5);
        SDL_SetRenderDrawColor(r, 6, 10, 22, 255);
        SDL_RenderClear(r);
        g_radar = screen == SCREEN_MAIN;
        draw_background(r, dt);

        if (screen == SCREEN_MAIN) {
            /* header */
            chamfer(r, (SDL_FRect){64, 71, 18, 11}, 4, alpha(C_RING, fade));
            text_ex(r, "STATIC RECOMPILATION", 90, 70, 13, alpha(C_ACCENT_HI, fade), 2.6f, 1);
            g_shear = 0.2f; /* the title leans forward */
            float title_w = text_ex(r, "Star Fox: Assault", 60, 88, 58, alpha(C_TEXT, fade), -0.6f, 1);
            g_shear = 0;
            /* speed streaks under the title: amber, then cyan, fading out to the right */
            hgradient(r, (SDL_FRect){64, 150, title_w + 40, 3}, alpha(C_RING, 0.95f * fade), alpha(C_RING, 0));
            hgradient(r, (SDL_FRect){92, 156, title_w * 0.7f, 2}, alpha(C_ACCENT_HI, 0.8f * fade), alpha(C_ACCENT_HI, 0));
            text(r, "Native for PC and Steam Deck  " BULLET "  GameCube, " RT_GAME_REGION, 64, 164, 16, alpha(C_MUTED, fade));
            snprintf(tmp, sizeof tmp, "v%s", updater_version());
            text(r, tmp, VW - 64 - text_w(tmp, 14, 0), 70, 14, alpha(C_FAINT, fade));
            draw_update_banner(r, now);
            draw_pads(r, fade);
            if (updater_state() == UPD_DONE) { SDL_RenderPresent(r); SDL_Delay(600); updater_restart(); }

            for (int i = 0; i < ITEM_COUNT; i++) hov[i] = approach(hov[i], hover == i ? 1.0f : 0.0f, dt, 14);
            seg_pos = approach(seg_pos, g_fullscreen ? 1.0f : 0.0f, dt, 16);
            fps_pos = approach(fps_pos, g_fps60 ? 1.0f : 0.0f, dt, 16);
            wide_pos = approach(wide_pos, (float)g_wide, dt, 16);
            coop_pos = approach(coop_pos, g_coop ? 1.0f : 0.0f, dt, 16);
            dist_pos = approach(dist_pos, g_far ? 1.0f : 0.0f, dt, 16);
            aa_pos = approach(aa_pos, (float)aa_index(g_aa), dt, 16);
            up_pos = approach(up_pos, (float)up_index(g_up), dt, 16);
            res_pos = approach(res_pos, (float)res_index(g_res), dt, 16);

            /* focus ring (keyboard and controller): drawn just before the selected control, which
             * covers all but its edge; it breathes a little */
            float ring_k = 3.0f + 0.8f * sinf((float)now / 260.0f);
            #define FOCUS(item, rad)                 if (focus_visible && sel == (item)) rrect(r, grow(item_rect(&L, item), ring_k), (rad) + ring_k, alpha(C_RING, 0.95f))

            /* game disc card */
            panel(r, L.disc_card, 16, mix(C_CARD, C_CARD_HI, hov[ITEM_DISC]), mix(C_FRAME, C_ACCENT_HI, hov[ITEM_DISC]));
            icon_disc(r, L.disc_card.x + 50, L.disc_card.y + 38, 24, disc_ok ? C_ACCENT : C_FAINT, C_CARD);
            float tx = L.disc_card.x + 96, tw = (g_disc_pal ? L.lang.x : L.browse.x) - tx - 16;
            text(r, "Game disc", tx, L.disc_card.y + 9, 14, C_MUTED);
            if (g_disc[0]) ellipsize(tmp, sizeof tmp, base_name(g_disc), 20, tw, 0);
            else snprintf(tmp, sizeof tmp, "No disc selected");
            text(r, tmp, tx, L.disc_card.y + 26, 20, g_disc[0] ? C_TEXT : C_MUTED);
            SDL_Color sc = msg_ok ? C_GREEN : C_RED;
            circle(r, tx + 4, L.disc_card.y + 62, 4, sc);
            ellipsize(tmp, sizeof tmp, msg, 14, tw - 14, 0);
            text(r, tmp, tx + 14, L.disc_card.y + 53, 14, sc);
            FOCUS(ITEM_DISC, 12);
            if (g_disc_pal) { /* the European disc's language: click or left/right to change */
                FOCUS(ITEM_LANG, 12);
                panel(r, L.lang, 10, mix(C_TRACK, (SDL_Color){16, 52, 80, 255}, hov[ITEM_LANG]), mix(C_FRAME, C_ACCENT_HI, hov[ITEM_LANG]));
                text(r, "Language", L.lang.x + 12, L.lang.y + 3, 11, C_MUTED);
                text(r, k_lang_name[g_lang], L.lang.x + 12, L.lang.y + 17, 16, C_TEXT);
                text(r, "\xE2\x80\xBA", L.lang.x + L.lang.w - 18, L.lang.y + 12, 18, C_MUTED);
            }
            panel(r, L.browse, 10, mix(C_TRACK, (SDL_Color){16, 52, 80, 255}, hov[ITEM_DISC]), mix(C_FRAME, C_ACCENT_HI, hov[ITEM_DISC]));
            text_vc(r, "Browse" ELLIPSIS, L.browse.x + (L.browse.w - text_w("Browse" ELLIPSIS, 16, 0)) / 2, L.browse.y,
                    L.browse.h, 16, C_TEXT, 0);

            /* display and frame-rate cards, each with a sliding switch */
            for (int row = 0; row < 5; row++) { /* (rows 3 and 4: story co-op and draw distance, at the bottom) */
                if (row == 3 && !SHOW_COOP) continue;
                int item = row == 4 ? ITEM_DIST : row == 3 ? ITEM_COOP : row == 2 ? ITEM_WIDE : row ? ITEM_FPS : ITEM_DISPLAY;
                SDL_FRect card = row == 4 ? L.dist_card : row == 3 ? L.coop_card : row == 2 ? L.wide_card : row ? L.fps_card : L.display_card;
                SDL_FRect seg = row == 4 ? L.dist_seg : row == 3 ? L.coop_seg : row == 2 ? L.wide_seg : row ? L.fps_seg : L.seg;
                float pos = row == 4 ? dist_pos : row == 3 ? coop_pos : row == 2 ? wide_pos : row ? fps_pos : seg_pos;
                panel(r, card, 10, mix(C_CARD, C_CARD_HI, hov[item]), mix(C_FRAME_DIM, C_FRAME, hov[item]));
                text_vc(r, row == 4 ? "Draw distance" : row == 3 ? "Story co-op" : row == 2 ? "Aspect ratio" : row ? "Frame rate" : "Display", card.x + 24, card.y, card.h, 17, C_TEXT, 0);
                if (row == 1) text_vc(r, "Experimental", card.x + 132, card.y, card.h, 13, C_FAINT, 0);
                if (row == 2) text_vc(r, "Widens the view", card.x + 140, card.y, card.h, 13, C_FAINT, 0);
                if (row == 3) text_vc(r, "Controller 2 joins on foot", card.x + 140, card.y, card.h, 13, C_FAINT, 0);
                if (row == 4) text_vc(r, "Far enemies stay in view", card.x + 156, card.y, card.h, 13, C_FAINT, 0);
                FOCUS(item, 12);
                rrect(r, seg, 10, C_TRACK);
                int n = row == 2 ? 3 : 2; /* (the aspect ratio has three positions: 4:3, 16:9, 21:9) */
                SDL_FRect knob = n == 2 ? (SDL_FRect){seg.x + 4 + pos * (seg.w / 2 - 4), seg.y + 4, seg.w / 2 - 4, seg.h - 8}
                                        : (SDL_FRect){seg.x + 4 + pos * ((seg.w - 8) / 3), seg.y + 4, (seg.w - 8) / 3, seg.h - 8};
                rrect(r, knob, 7, C_ACCENT);
                const char *opt[3] = {row == 4 ? "Normal" : row == 3 ? "Off" : row == 2 ? "4:3" : row ? "Original" : "Window",
                                      row == 4 ? "Far" : row == 3 ? "2 players" : row == 2 ? "16:9" : row ? "60 fps" : "Fullscreen",
                                      "21:9"};
                for (int k = 0; k < n; k++) {
                    float cx = seg.x + seg.w / (2.0f * n) + k * (seg.w / (float)n), w = text_w(opt[k], 15, 0);
                    float d = pos - k, on = n == 2 ? (k ? pos : 1 - pos) : (d < 0 ? 1 + d : 1 - d);
                    text_vc(r, opt[k], cx - w / 2, seg.y, seg.h, 15, mix(C_MUTED, C_TEXT, on), on > 0.5f);
                }
            }

            /* internal resolution and anti-aliasing: multi-position switches */
            for (int row = 0; row < 3; row++) {
                static const char *const res_opt[5] = {"1x", "2x", "3x", "4x", "Auto"};
                static const char *const aa_opt[4] = {"Off", "2x", "4x", "8x"};
                static const char *const up_opt[3] = {"Off", "2x", "4x"};
                int item = row == 2 ? ITEM_UP : row ? ITEM_AA : ITEM_RES, n = row == 2 ? 3 : row ? 4 : 5;
                const char *const *opt = row == 2 ? up_opt : row ? aa_opt : res_opt;
                SDL_FRect card = row == 2 ? L.up_card : row ? L.aa_card : L.res_card;
                SDL_FRect seg = row == 2 ? L.up_seg : row ? L.aa_seg : L.res_seg;
                float pos = row == 2 ? up_pos : row ? aa_pos : res_pos;
                panel(r, card, 10, mix(C_CARD, C_CARD_HI, hov[item]), mix(C_FRAME_DIM, C_FRAME, hov[item]));
                text_vc(r, row == 2 ? "Textures" : row ? "Anti-aliasing" : "Resolution", card.x + 24, card.y, card.h, 17, C_TEXT, 0);
                if (row == 2) snprintf(tmp, sizeof tmp, "%s", g_up ? "Upscaled (xBR)" : "Original");
                else if (row) snprintf(tmp, sizeof tmp, "%s", g_aa ? "Smooths edges (MSAA)" : "Jagged edges");
                else if (g_res) snprintf(tmp, sizeof tmp, "%dx%d", (g_wide == 2 ? 3360 : g_wide ? 2560 : 1920) * g_res / 3, 480 * g_res);
                else snprintf(tmp, sizeof tmp, "Fits the screen");
                text_vc(r, tmp, card.x + (row == 2 ? 114 : row ? 140 : 132), card.y, card.h, 13, C_FAINT, 0);
                FOCUS(item, 10);
                rrect(r, seg, 10, C_TRACK);
                float cw = seg.w / n;
                SDL_FRect knob = {seg.x + 4 + pos * ((seg.w - 8) / n), seg.y + 4, (seg.w - 8) / n, seg.h - 8};
                rrect(r, knob, 7, C_ACCENT);
                for (int k = 0; k < n; k++) {
                    float cx = seg.x + cw / 2 + k * cw, w = text_w(opt[k], 15, 0);
                    float d = pos - k, on = d < 0 ? 1 + d : 1 - d;
                    if (on < 0) on = 0;
                    text_vc(r, opt[k], cx - w / 2, seg.y, seg.h, 15, mix(C_MUTED, C_TEXT, on), on > 0.5f);
                }
            }

            /* play and quit */
            float pulse = disc_ok ? 0.5f + 0.5f * sinf((float)now / 520.0f) : 0;
            if (disc_ok) glow(r, L.play.x + L.play.w / 2, L.play.y + L.play.h / 2, 260, alpha(C_ACCENT, 0.18f + 0.10f * pulse));
            SDL_Color pc = disc_ok ? mix(C_ACCENT, C_ACCENT_HI, hov[ITEM_PLAY]) : (SDL_Color){30, 40, 66, 255};
            FOCUS(ITEM_CONTROLS, 14);
            panel(r, L.controls, 12, mix(C_CARD, C_CARD_HI, hov[ITEM_CONTROLS]), mix(C_FRAME, C_ACCENT_HI, hov[ITEM_CONTROLS]));
            text_vc(r, "Change controls", L.controls.x + (L.controls.w - text_w("Change controls", 17, 0)) / 2, L.controls.y, L.controls.h, 17, C_TEXT, 0);
            FOCUS(ITEM_PLAY, 16);
            rrect(r, L.play, 16, pc);
            if (disc_ok) { /* a band of light that sweeps across now and then */
                float sw = fmodf((float)now / 1800.0f, 1.6f) - 0.3f; /* -0.3 .. 1.3 */
                if (sw > 0 && sw < 1) {
                    float bx = L.play.x + sw * (L.play.w - 40) + 6;
                    SDL_FPoint band[4] = {{bx + 14, L.play.y + 1}, {bx + 34, L.play.y + 1}, {bx + 20, L.play.y + L.play.h - 1}, {bx, L.play.y + L.play.h - 1}};
                    poly(r, band, 4, alpha(C_TEXT, 0.22f));
                }
            }
            float pw = text_w("PLAY", 26, 3.0f);
            g_shear = 0.2f;
            text_ex(r, "PLAY", L.play.x + (L.play.w - pw) / 2 - 20, L.play.y + L.play.h / 2 - 26 * 0.56f, 26,
                    disc_ok ? C_TEXT : C_FAINT, 3.0f, 1);
            g_shear = 0;
            if (disc_ok) badge(r, "START", L.play.x + L.play.w - 74, L.play.y + L.play.h / 2, (SDL_Color){200, 222, 255, 200}, 0);
            FOCUS(ITEM_MODS, 16);
            panel(r, L.mods, 14, mix(C_CARD, C_CARD_HI, hov[ITEM_MODS]), mix(C_FRAME, C_ACCENT_HI, hov[ITEM_MODS]));
            text_vc(r, "Mods", L.mods.x + (L.mods.w - text_w("Mods", 18, 0)) / 2, L.mods.y, L.mods.h, 18, C_TEXT, 0);
            if (SHOW_ONLINE) {
                FOCUS(ITEM_ONLINE, 16);
                panel(r, L.online, 14, mix(C_CARD, C_CARD_HI, hov[ITEM_ONLINE]), mix(C_FRAME, C_ACCENT_HI, hov[ITEM_ONLINE]));
                text_vc(r, "LAN", L.online.x + (L.online.w - text_w("LAN", 18, 0)) / 2, L.online.y, L.online.h, 18, C_TEXT, 0);
            }
            FOCUS(ITEM_QUIT, 16);
            panel(r, L.quit, 14, mix(C_CARD, C_CARD_HI, hov[ITEM_QUIT]), mix(C_FRAME_DIM, C_FRAME, hov[ITEM_QUIT]));
            text_vc(r, "Quit", L.quit.x + (L.quit.w - text_w("Quit", 18, 0)) / 2, L.quit.y, L.quit.h, 18, C_MUTED, 0);

            static const char *const h[] = {"A", "Select", "B", "Back", "#START", "Play", "#F11", "Fullscreen", "Y", "Update"};
            hints(r, h, updater_state() == UPD_AVAILABLE || updater_state() == UPD_FAILED ? 10 : 8);
            #undef FOCUS
        } else if (screen == SCREEN_MODS) {
            SDL_FRect bk = browse_back();
            rrect(r, bk, 12, mhover == -2 ? C_CARD_HI : C_CARD);
            text_vc(r, LARROW " Back", bk.x + 16, bk.y, bk.h, 15, C_TEXT, 0);
            g_shear = 0.2f;
            text_ex(r, "Mods", 62, 92, 30, C_TEXT, -0.2f, 1);
            g_shear = 0;
            hgradient(r, (SDL_FRect){64, 126, 240, 2}, alpha(C_RING, 0.9f), alpha(C_RING, 0));
            text(r, "Each mod is a folder in the mods folder, laid out like the disc's files. Lower in the list wins.", 64, 134, 15, C_MUTED);
            SDL_FRect list = browse_list();
            panel(r, list, 16, C_CARD, C_FRAME);
            int rows = mods_rows(), n = mods_count();
            for (int k = 0; k < BROWSE_ROWS && mscroll + k < rows; k++) {
                int i = mscroll + k;
                SDL_FRect row = {list.x + 8, list.y + 8 + k * ROW_H, list.w - 16 - 10, ROW_H - 4};
                if (i == msel && (focus_visible || mhover == i)) rrect(r, row, 10, focus_visible ? (SDL_Color){16, 56, 86, 255} : C_CARD_HI);
                if (i < n) {
                    int on = mods_on(i);
                    SDL_FRect sw = {row.x + 10, row.y + (row.h - 22) / 2, 44, 22}; /* the switch */
                    rrect(r, sw, 11, on ? C_ACCENT : C_TRACK);
                    circle(r, on ? sw.x + sw.w - 11 : sw.x + 11, sw.y + 11, 8, on ? C_TEXT : C_MUTED);
                    char files[48];
                    snprintf(files, sizeof files, "%d file%s", mods_files(i), mods_files(i) == 1 ? "" : "s");
                    float fw = text_w(files, 14, 0);
                    ellipsize(tmp, sizeof tmp, mods_name(i), 17, row.w - 90 - fw - 24, 0);
                    text_vc(r, tmp, row.x + 68, row.y, row.h, 17, on ? C_TEXT : C_MUTED, on);
                    text_vc(r, files, row.x + row.w - fw - 12, row.y, row.h, 14, C_FAINT, 0);
                } else {
                    icon_folder(r, row.x + 22, row.y + row.h / 2 - 9, C_AMBER);
                    text_vc(r, "Open the mods folder", row.x + 68, row.y, row.h, 17, C_TEXT, 0);
                }
            }
            char folder[1100];
            mods_folder(folder, sizeof folder);
            if (!n) { /* no mods: what to do, inside the list (under the folder row) */
                float ny = list.y + 8 + ROW_H * (rows ? rows : 0) + 14;
                text(r, "No mods yet: put each mod in its own folder in the mods folder, then come back here.", list.x + 20, ny, 14, C_MUTED);
                ellipsize(tmp, sizeof tmp, folder, 14, list.w - 40, 1);
                text(r, tmp, list.x + 20, ny + 22, 14, C_FAINT);
            } else {
                ellipsize(tmp, sizeof tmp, folder, 14, VW - 128, 1);
                text(r, tmp, 64, list.y + list.h + 10, 14, C_FAINT);
            }
            static const char *const h[] = {"A", "On / Off", "#LB/RB", "Move", "B", "Back", "#START", "Play"};
            hints(r, h, disc_ok ? 8 : 6);
        } else if (screen == SCREEN_CONTROLS) {
            SDL_FRect bk = browse_back();
            rrect(r, bk, 12, ctl_hover == -2 ? C_CARD_HI : C_CARD);
            text_vc(r, LARROW " Back", bk.x + 16, bk.y, bk.h, 15, C_TEXT, 0);
            g_shear = 0.2f;
            text_ex(r, "Controls", 62, 92, 30, C_TEXT, -0.2f, 1);
            g_shear = 0;
            hgradient(r, (SDL_FRect){64, 126, 240, 2}, alpha(C_RING, 0.9f), alpha(C_RING, 0));
            text(r, ctl_keys ? "The GameCube's controls on the keyboard (player 1), with up to two keys each."
                             : "The GameCube's controls on your controller. Every controller uses the same choice.", 64, 136, 15, C_MUTED);
            panel(r, grow((SDL_FRect){640, 88, 256, 34}, 3), 8, C_TRACK, C_FRAME_DIM);
            for (int i = 0; i < 2; i++) {
                const char *t = i ? "Keyboard" : "Controller";
                SDL_FRect b = ctl_tab(i);
                if (cur_row == -1 && focus_visible && i == ctl_keys) rrect(r, grow(b, 2), 10, C_RING);
                if (i == ctl_keys) rrect(r, b, 8, C_ACCENT);
                else if (ctl_hover == CTL_HIT_TAB + i) rrect(r, b, 8, C_CARD_HI);
                text_vc(r, t, b.x + (b.w - text_w(t, 15, 0)) / 2, b.y, b.h, 15, i == ctl_keys ? C_TEXT : C_MUTED, 0);
            }
            for (int i = 0; i < CTL_COUNT; i++) {
                SDL_FRect b = ctl_row(i);
                rrect(r, b, 8, C_CARD);
                text_vc(r, controls_label(i), b.x + 14, b.y, b.h, 15, C_TEXT, 0);
                for (int k = 0; k <= ctl_keys; k++) {
                    SDL_FRect c = ctl_cell(i, ctl_keys, k);
                    int here = cur_row == i % CTL_ROWS && cur_col == (i / CTL_ROWS) * (1 + ctl_keys) + k, waiting = cap == i && cap_slot == k;
                    char name[64];
                    if (waiting) snprintf(name, sizeof name, "%s", ctl_keys ? "Press a key" : "Press a button, trigger or stick");
                    else if (ctl_keys) controls_key_name(i, k, name, sizeof name);
                    else controls_pad_name(i, g_npads ? g_pads[0] : NULL, name, sizeof name);
                    if (here && focus_visible) rrect(r, grow(c, 2), 7, C_RING);
                    rrect(r, c, 6, waiting ? mix(C_CARD_HI, C_ACCENT, 0.5f + 0.5f * sinf((float)now / 200.0f))
                                   : (here && focus_visible) || ctl_hover == CTL_HIT(i, k) ? C_CARD_HI : C_TRACK);
                    char fit[64];
                    ellipsize(fit, sizeof fit, name[0] ? name : "-", 14, c.w - 16, 0);
                    text_vc(r, fit, c.x + (c.w - text_w(fit, 14, 0)) / 2, c.y, c.h, 14, name[0] ? waiting ? C_TEXT : C_ACCENT_HI : C_FAINT, 0);
                }
            }
            SDL_FRect rs = ctl_reset();
            if (cur_row == CTL_ROWS && focus_visible) rrect(r, grow(rs, 2), 12, C_RING);
            panel(r, rs, 10, ctl_hover == CTL_HIT_RESET ? C_CARD_HI : C_CARD, C_FRAME);
            text_vc(r, "Reset to defaults", rs.x + (rs.w - text_w("Reset to defaults", 15, 0)) / 2, rs.y, rs.h, 15, C_TEXT, 0);
            if (cap >= 0) {
                snprintf(tmp, sizeof tmp, "Waiting for %s...  Esc cancels, or wait %d s", controls_label(cap), ((int)(cap_until - now) + 900) / 1000);
                text_vc(r, tmp, rs.x + rs.w + 20, rs.y, rs.h, 15, C_AMBER, 0);
            } else text_vc(r, ctl_said, rs.x + rs.w + 20, rs.y, rs.h, 15, ctl_said_ok ? C_GREEN : C_AMBER, 0);
            const char *const h[] = {"A", "Change", "B", "Back", "#Del", ctl_keys ? "No key" : "No button"};
            hints(r, h, 6);
        } else if (screen == SCREEN_NET) {
            SDL_FRect bk = browse_back();
            rrect(r, bk, 12, C_CARD);
            text_vc(r, LARROW " Back", bk.x + 16, bk.y, bk.h, 15, C_TEXT, 0);
            g_shear = 0.2f;
            text_ex(r, "LAN play", 62, 92, 30, C_TEXT, -0.2f, 1);
            g_shear = 0;
            hgradient(r, (SDL_FRect){64, 126, 240, 2}, alpha(C_RING, 0.9f), alpha(C_RING, 0));
            text(r, "Everyone plays from their own copy of the game, on the same local network.", 64, 134, 15, C_MUTED);
            char nmsg[200];
            int ns = netplay_status(nmsg, sizeof nmsg);
            float ring_k = 3.0f + 0.8f * sinf((float)now / 260.0f);
            /* host */
            SDL_FRect hc = net_host_card(), seg = net_players_seg(), hb = net_host_btn();
            panel(r, hc, 16, net_sel == 0 && !net_busy ? C_CARD_HI : C_CARD, C_FRAME);
            text_ex(r, "Host a game", 88, 184, 18, C_TEXT, 0, 1);
            text_vc(r, "Players", 88, seg.y, seg.h, 15, C_MUTED, 0);
            rrect(r, seg, 12, C_TRACK);
            for (int k = 0; k < 3; k++) {
                SDL_FRect part = {seg.x + 4 + k * (seg.w - 8) / 3, seg.y + 4, (seg.w - 8) / 3, seg.h - 8};
                if (g_net_players == k + 2) rrect(r, part, 9, C_ACCENT);
                char num[4];
                snprintf(num, sizeof num, "%d", k + 2);
                text_vc(r, num, part.x + (part.w - text_w(num, 16, 0)) / 2, part.y, part.h, 16, g_net_players == k + 2 ? C_TEXT : C_MUTED, 0);
            }
            if (net_sel == 0 && focus_visible && !net_busy) rrect(r, grow(hb, ring_k), 12 + ring_k, alpha(C_RING, 0.95f));
            rrect(r, hb, 12, net_hover == 0 ? C_ACCENT_HI : C_ACCENT);
            text_vc(r, "Host", hb.x + (hb.w - text_w("Host", 17, 0)) / 2, hb.y, hb.h, 17, C_TEXT, 1);
            char addr_line[260];
            snprintf(addr_line, sizeof addr_line, "Your address: %s", my_addr);
            ellipsize(tmp, sizeof tmp, addr_line, 14, hc.w - 48, 0);
            text(r, tmp, 88, 260, 14, C_MUTED);
            /* join */
            SDL_FRect jc = net_join_card(), af = net_addr_field(), jb = net_join_btn();
            panel(r, jc, 16, net_sel == 1 && !net_busy ? C_CARD_HI : C_CARD, C_FRAME);
            text_ex(r, "Join a game", 88, 312, 18, C_TEXT, 0, 1);
            rrect(r, af, 10, C_TRACK);
            if (g_net_addr[0]) {
                ellipsize(tmp, sizeof tmp, g_net_addr, 17, af.w - 28, 0);
                float tw = text_w(tmp, 17, 0);
                text_vc(r, tmp, af.x + 12, af.y, af.h, 17, C_TEXT, 0);
                if (net_sel == 1 && !net_busy && (now / 500) % 2) rrect(r, (SDL_FRect){af.x + 14 + tw, af.y + 10, 2, af.h - 20}, 1, C_TEXT);
            } else {
                text_vc(r, "Type the host's address", af.x + 12, af.y, af.h, 16, C_FAINT, 0);
            }
            if (net_sel == 1 && focus_visible && !net_busy) rrect(r, grow(jb, ring_k), 12 + ring_k, alpha(C_RING, 0.95f));
            rrect(r, jb, 12, g_net_addr[0] ? (net_hover == 1 ? C_ACCENT_HI : C_ACCENT) : C_TRACK);
            text_vc(r, "Join", jb.x + (jb.w - text_w("Join", 17, 0)) / 2, jb.y, jb.h, 17, g_net_addr[0] ? C_TEXT : C_FAINT, 1);
            /* status */
            if (nmsg[0] && (net_busy || ns != 0)) {
                SDL_Color sc = ns == -1 ? C_RED : ns == 2 ? C_GREEN : C_MUTED;
                char line[260];
                snprintf(line, sizeof line, "%s%s", nmsg, net_busy ? (now / 400 % 4 == 0 ? "" : now / 400 % 4 == 1 ? "." : now / 400 % 4 == 2 ? ".." : "...") : "");
                circle(r, 68, 427, 4, sc);
                ellipsize(tmp, sizeof tmp, line, 15, VW - 140, 0);
                text(r, tmp, 78, 418, 15, sc);
            }
            text(r, "Everyone needs this same version. The host's save and frame rate are used.", 64, 452, 14, C_FAINT);
            text(r, "On Steam Deck, Steam + X opens the keyboard. The host may need to allow the game in its firewall.", 64, 474, 14, C_FAINT);
            static const char *const hb_[] = {"A", "Host / Join", "B", "Back", "#Left/Right", "Players"};
            static const char *const hc_[] = {"A", "Cancel", "B", "Cancel"};
            if (net_busy) hints(r, hc_, 4);
            else hints(r, hb_, 6);
        } else {
            /* the built-in browser */
            SDL_FRect bk = browse_back();
            rrect(r, bk, 12, bhover == -2 ? C_CARD_HI : C_CARD);
            text_vc(r, LARROW " Back", bk.x + 16, bk.y, bk.h, 15, C_TEXT, 0);
            g_shear = 0.2f;
            text_ex(r, "Choose your game disc", 62, 92, 30, C_TEXT, -0.2f, 1);
            g_shear = 0;
            hgradient(r, (SDL_FRect){64, 126, 240, 2}, alpha(C_RING, 0.9f), alpha(C_RING, 0));
            ellipsize(tmp, sizeof tmp, g_cwd[0] ? g_cwd : "Places", 15, VW - 128, 1);
            text(r, tmp, 64, 134, 15, C_MUTED);
            SDL_FRect list = browse_list();
            panel(r, list, 16, C_CARD, C_FRAME);
            for (int k = 0; k < BROWSE_ROWS && scroll + k < g_nentries; k++) {
                int i = scroll + k;
                Entry *en = &g_entries[i];
                SDL_FRect row = {list.x + 8, list.y + 8 + k * ROW_H, list.w - 16 - 10, ROW_H - 4};
                if (i == bsel && (focus_visible || bhover == i)) rrect(r, row, 10, focus_visible ? (SDL_Color){16, 56, 86, 255} : C_CARD_HI);
                float iy = row.y + row.h / 2;
                SDL_Color tc = C_TEXT;
                const char *tag = "";
                switch (en->kind) {
                case K_DIR: icon_folder(r, row.x + 14, iy - 9, C_AMBER); tag = "Folder"; break;
                case K_PLACE: icon_place(r, row.x + 14, iy - 10, C_ACCENT_HI); break;
                case K_UP: icon_folder(r, row.x + 14, iy - 9, C_MUTED); tc = C_MUTED; break;
                case K_DISC: icon_disc(r, row.x + 25, iy, 11, C_ACCENT, C_CARD); tag = "Disc image"; break;
                case K_COMPRESSED: icon_disc(r, row.x + 25, iy, 11, C_FAINT, C_CARD); tc = C_MUTED; tag = "Compressed: convert to ISO"; break;
                default: break;
                }
                float tagw = tag[0] ? text_w(tag, 14, 0) : 0;
                ellipsize(tmp, sizeof tmp, en->name, 17, row.w - 60 - tagw - 24, 0);
                text_vc(r, tmp, row.x + 50, row.y, row.h, 17, tc, en->kind == K_DISC);
                if (tag[0]) text_vc(r, tag, row.x + row.w - tagw - 12, row.y, row.h, 14, C_FAINT, 0);
            }
            if (g_nentries > BROWSE_ROWS) { /* scroll bar */
                float track_h = BROWSE_ROWS * ROW_H, bar_h = track_h * BROWSE_ROWS / g_nentries;
                if (bar_h < 24) bar_h = 24;
                float by = list.y + 8 + (track_h - bar_h) * scroll / (float)(g_nentries - BROWSE_ROWS);
                rrect(r, (SDL_FRect){list.x + list.w - 12, by, 5, bar_h}, 2.5f, (SDL_Color){90, 110, 160, 255});
            }
            if (!msg_ok && msg[0]) {
                circle(r, 68, 538, 4, C_RED);
                ellipsize(tmp, sizeof tmp, msg, 14, VW - 140, 0);
                text(r, tmp, 78, 529, 14, C_RED);
            }
            static const char *const h[] = {"A", "Open", "B", "Up a folder", "#LB/RB", "Page", "#START", "Play"};
            hints(r, h, disc_ok ? 8 : 6);
        }

        if (dialog_open) { /* waiting for the system dialog */
            SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(r, 2, 4, 10, 170);
            SDL_RenderFillRectF(r, &(SDL_FRect){0, 0, VW, VH});
            SDL_FRect box = {VW / 2 - 230, VH / 2 - 60, 460, 120};
            panel(r, box, 18, C_CARD, C_FRAME);
            const char *a = "Choose your disc image", *b = "in the file dialog that opened.";
            text_ex(r, a, box.x + (box.w - text_w(a, 22, 0)) / 2, box.y + 30, 22, C_TEXT, 0, 1);
            text(r, b, box.x + (box.w - text_w(b, 16, 0)) / 2, box.y + 66, 16, C_MUTED);
        }

        if (take_shot) { /* SFA_LAUNCHER_SCRIPT: the frame as drawn, before it's presented */
            take_shot = 0;
            int w = 0, h = 0;
            SDL_GetRendererOutputSize(r, &w, &h);
            SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ARGB8888);
            char path[64];
            snprintf(path, sizeof path, "build/" RT_GAME_ID "/launcher_%02d.bmp", shot_n++);
            if (s && SDL_RenderReadPixels(r, NULL, SDL_PIXELFORMAT_ARGB8888, s->pixels, s->pitch) == 0) SDL_SaveBMP(s, path);
            if (s) SDL_FreeSurface(s);
        }
        SDL_RenderPresent(r);
        if (!(SDL_GetWindowFlags(win) & SDL_WINDOW_INPUT_FOCUS)) SDL_Delay(30);
    }
    #undef OPEN_PICKER
    if (g_dialog_thread) SDL_DetachThread(g_dialog_thread); /* quit while the dialog is open */
    save_settings();
    while (g_npads) pads_remove(SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pads[0])));
    SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER); /* the game starts it again on its input thread (video.c) */
    for (int i = 0; i < 2; i++) if (g_ftex[i]) SDL_DestroyTexture(g_ftex[i]);
    if (g_round) SDL_DestroyTexture(g_round);
    if (g_glow) SDL_DestroyTexture(g_glow);
    g_ftex[0] = g_ftex[1] = g_round = g_glow = NULL;
    SDL_DestroyRenderer(r);
    SDL_DestroyWindow(win);
    free(g_entries);
    g_entries = NULL;
    g_nentries = g_cap_entries = 0;
    if (result == 1) {
        snprintf(disc_out, disc_n, "%s", g_disc);
        *fullscreen_io = g_fullscreen;
    }
    return result;
}
