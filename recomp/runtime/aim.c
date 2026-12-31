/* aim.c - instant aim in online matches (netplay.c).
 *
 * Online, a stick movement reaches the game some frames later (the control delay), the same on every machine.
 * This machine already knows its own movements for those frames, so it works out how far they will turn the
 * player's camera and turns the picture by that much now: turning answers at once. Only the picture: nothing in
 * the game's memory changes, so the machines stay in step. A shot is fired the same number of frames after the
 * button as the turn, so it goes where the picture pointed when the button was pressed.
 *
 * On foot, measured (degrees a frame; the stick's y never tilts the view, and with L held x sidesteps): the stick
 * gives a turn rate, which is smoothed twice (A, B) into the body's turning, and the camera closes a share C of the
 * angle between them each frame. The body's and the camera's real directions and the body's rate are read from the
 * game every frame, and only the frames still on their way are worked out, so no error builds up. When the game
 * turns less than it should (being knocked down, dead, paused), g_gain follows it. In a vehicle or through a scope
 * nothing is predicted. With Z held (standing and aiming) x turns the same way; y, which tilts the view, isn't predicted. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "funcs.h"
#include "runtime.h"
#include "gx.h"

extern uint32_t g_game_state;
int netplay_local_port(void);
static uint32_t g_n;
static int8_t g_sx, g_sy, g_cx, g_cy;
static uint16_t g_b;
static float rdfl(uint32_t a) { return u2f(rd32(a)); }

#define AIM_MAX 24 /* frames predicted at most */
static uint8_t g_pend[AIM_MAX][12]; /* this player's controller in the frames to come */
static int g_npend;
static int g_have_now;
static float g_s_raw, g_v_raw, g_gain = 1.0f, g_body_last; /* the turn asked for, smoothed once and twice */
static uint32_t g_player_last;
static float g_shown, g_step; /* the direction shown last (degrees), and how far it's turning a frame */
static int g_showing;
static float g_cross_now, g_cross_then; /* the crosshair in the game's view, and in the turned one */
#define DEG 57.29578f
/* the crosshair's place, measured: pixels (of 640) from the middle for that lead (degrees) and turn rate (a frame);
 * the 16:9 picture is 4/3 as wide, so there it's 3/4 as many */
static float cross(float lag, float rate, int f60) {
    return (f60 ? -8.1f * lag - 21.8f * rate : -8.6f * lag - 5.6f * rate) * (g_widescreen ? 0.75f : 1);
}

static int rate60(void) { return rd32(0x80385AF4u) != 30; }
/* the turn rate a controller state asks for */
static float asked(const uint8_t *pad, int fps60) {
    int x = (int8_t)pad[2], a = x < 0 ? -x : x;
    if (pad[1] & 0x40) return 0; /* L: sidestep */
    float g = 0.0211f * ((float)a - 7.2f);
    if (g <= 0) return 0;
    if (g > 1.68f) g = 1.68f;
    if (!fps60) g *= 2;
    return x > 0 ? -g : g;
}
/* netplay.c, each frame: the controller the game gets now and those of the next n frames */
void aim_inputs(const uint8_t *now, const uint8_t (*next)[12], int n) {
    int f60 = rate60();
    if (n > AIM_MAX) n = AIM_MAX;
    memcpy(g_pend, next, (size_t)n * 12);
    g_npend = n;
    g_have_now = 1;
    float u = asked(now, f60);
    g_s_raw += (u - g_s_raw) * (f60 ? 0.5f : 0.55f);
    g_v_raw += (g_s_raw - g_v_raw) * (f60 ? 0.31f : 0.54f);
}
static float wrapd(float a) { while (a > 180) a -= 360; while (a < -180) a += 360; return a; }

/* The frame is about to be sent: the turn (degrees) to add to the view of the player at `obj` on `port`. */
static float predict(uint32_t obj, int port, int on_foot) {
    if (!g_have_now || !on_foot || !ppc_is_ram(obj)) { g_player_last = 0; g_showing = 0; return 0; }
    g_have_now = 0;
    uint32_t v = 0x8029B2F0u + (uint32_t)port * 0xBCu; /* the view: axes at +0x2C (right, up, back), position +0x50 */
    float body = atan2f(rdfl(obj + 0x60), rdfl(obj + 0x68)) * DEG;
    float cam = atan2f(rdfl(v + 0x44), rdfl(v + 0x4C)) * DEG;
    float rate = wrapd(body - g_body_last);
    int fresh = g_player_last != obj;
    g_body_last = body;
    g_player_last = obj;
    float lag = wrapd(body + 180.0f - cam);
    if (!isfinite(rate) || !isfinite(lag) || fresh || fabsf(rate) > 8 || fabsf(lag) > 15) { g_showing = 0; return 0; } /* (9.5 at most in play) */
    /* how much of the turn asked for the game really makes; back to all of it while nothing's asked for */
    if (fabsf(g_v_raw) > 0.3f) {
        float r = rate / g_v_raw;
        r = r < 0 ? 0 : r > 1.1f ? 1.1f : r;
        g_gain += (r - g_gain) * 0.3f;
    } else if (fabsf(g_s_raw) < 0.05f) g_gain += (1 - g_gain) * 0.05f;
    int f60 = rate60();
    float A = f60 ? 0.5f : 0.55f, B = f60 ? 0.31f : 0.54f, C = f60 ? 0.15f : 0.298f;
    float s = g_s_raw * g_gain, turn = 0;
    g_cross_now = cross(lag, rate, f60);
    for (int i = 0; i < g_npend; i++) {
        s += (asked(g_pend[i], f60) * g_gain - s) * A;
        rate += (s - rate) * B;
        lag += rate;
        float d = lag * C;
        lag -= d;
        turn += d;
        g_step = d;
    }
    /* When the control delay changes, the frames to come do too, all at once: the difference is spread over some
     * frames, or the picture would jump. */
    float to = cam + turn;
    if (g_showing && g_npend) {
        float miss = wrapd(to - (g_shown + g_step));
        if (fabsf(miss) < 25) to -= miss * 0.8f;
    }
    g_shown = wrapd(to);
    g_showing = 1;
    turn = wrapd(to - cam);
    g_cross_then = cross(lag, rate, f60);
    return turn > 60 ? 60 : turn < -60 ? -60 : turn;
}

int g_instant_aim = 1;

/* The flat pictures that go with this player's view: where in the frame's drawing the game wrote them (hle_overrides.txt),
 * noted as it draws the view, and what they're placed by. */
static uint32_t g_me_view = 99;
static struct { uint32_t lo, hi; } g_at_cross, g_at_spark;
#define MARKS 16
static struct { uint32_t lo, hi; float p[3]; } g_mark[MARKS]; /* on a place in the world: the lock-on ring, others' diamonds */
static int g_nmark, g_lock; /* (g_lock: 1 + which is the ring) */
static float g_cross_x, g_view_m[16]; /* the crosshair's x; the game's view of the world */
static uint32_t dl_now(void) { return rd32(rd32(0x80386AF0u) + 8) & 0x3FFFFFFu; }
void aim_view_begin(int port) { /* bots.c: this player's view is about to be updated */
    uint32_t me = rd32(0x80385D38u) - 1u;
    if ((uint32_t)port != me) return;
    g_me_view = me;
    memset(&g_at_cross, 0, sizeof g_at_cross);
    memset(&g_at_spark, 0, sizeof g_at_spark);
    g_nmark = g_lock = 0;
}
static int my_view(void) {
    extern int g_net_solo;
    return g_net_solo && g_game_state == 22 && rd32(0x80385B14u) == g_me_view && g_me_view + 1 == rd32(0x80385D38u);
}
int rt_skip_800335CC(Ctx *c) {
    static int inside;
    if (inside || !my_view()) return 0;
    uint32_t lo = dl_now();
    inside = 1;
    rt_call(c, 0x800335CCu); /* (the function itself: this hook lets it run while inside) */
    inside = 0;
    uint32_t hi = dl_now();
    if (hi > lo) { g_at_cross.lo = lo; g_at_cross.hi = hi; }
    return 1;
}
/* runs fn, which draws something on the place in the world at `at` */
static void draw_mark(Ctx *c, uint32_t fn, uint32_t at) {
    float p[3];
    for (uint32_t i = 0; i < 3; i++) p[i] = rdfl(at + 4 * i);
    for (uint32_t i = 0; i < 16; i++) { /* the world to the view (0x802FA2B0), then to the screen (0x802FA270) */
        g_view_m[i] = 0;
        for (uint32_t k = 0; k < 4; k++) g_view_m[i] += rdfl(0x802FA2B0u + 16 * (i / 4) + 4 * k) * rdfl(0x802FA270u + 16 * k + 4 * (i % 4));
    }
    uint32_t lo = dl_now();
    rt_call(c, fn);
    uint32_t hi = dl_now();
    if (hi <= lo || g_nmark == MARKS) return;
    g_mark[g_nmark].lo = lo; g_mark[g_nmark].hi = hi;
    memcpy(g_mark[g_nmark++].p, p, sizeof p);
}
int rt_skip_800372E0(Ctx *c) {
    static int inside;
    if (inside || !my_view()) return 0;
    if (c->lr != 0x80033C24u) {
        if (c->lr == 0x80033C50u) g_cross_x = (float)(int32_t)c->r[4];
        return 0;
    }
    int n = g_nmark;
    inside = 1;
    draw_mark(c, 0x800372E0u, c->r[1] + 0x50);
    inside = 0;
    if (g_nmark > n) g_lock = g_nmark;
    return 1;
}
int rt_skip_8005AE7C(Ctx *c) {
    static int inside;
    if (inside || !my_view() || !ppc_is_ram(c->r[4])) return 0;
    inside = 1;
    draw_mark(c, 0x8005AE7Cu, c->r[4]);
    inside = 0;
    return 1;
}
int rt_skip_800EA074(Ctx *c) {
    static int inside;
    if (inside || !my_view()) return 0;
    uint32_t lo = dl_now();
    inside = 1;
    rt_call(c, 0x800EA074u);
    inside = 0;
    uint32_t hi = dl_now();
    if (hi > lo) { g_at_spark.lo = lo; g_at_spark.hi = hi; }
    return 1;
}
/* a place in the world on the screen (pixels of 640 x 448), as the game works it out (fn_8015EB54) */
static int on_screen(const float *p, float *x, float *y) {
    const float *m = g_view_m;
    float w = m[3] * p[0] + m[7] * p[1] + m[11] * p[2] + m[15];
    if (!(w > 0.01f)) return 0;
    *x = (m[0] * p[0] + m[4] * p[1] + m[8] * p[2] + m[12]) / w;
    *y = (m[1] * p[0] + m[5] * p[1] + m[9] * p[2] + m[13]) / w;
    return isfinite(*x) && isfinite(*y);
}
static void add_move(GxTurn *t, uint32_t lo, uint32_t hi, float dx, float dy) {
    if (hi <= lo) return;
    t->move[t->nmove].lo = lo; t->move[t->nmove].hi = hi;
    t->move[t->nmove].dx = dx; t->move[t->nmove].dy = dy;
    t->nmove++;
}
/* what moves, and how far, with the view of the player at obj turned by deg */
static void moves(GxTurn *t, uint32_t obj, float deg) {
    t->nmove = 0;
    float dx = g_cross_then - g_cross_now, lx = dx, ly = 0, a = -deg / DEG, ox = rdfl(obj + 0x70), oz = rdfl(obj + 0x78);
    for (int i = 0; i < g_nmark; i++) { /* the world goes round the player the other way. (Before the crosshair: the ring's among it) */
        const float *p = g_mark[i].p;
        float x = p[0] - ox, z = p[2] - oz, x0 = 0, y0 = 0, x1, y1, mx = 2000, my = 0; /* (2000: behind the camera now) */
        float q[3] = {ox + x * cosf(a) + z * sinf(a), p[1], oz + z * cosf(a) - x * sinf(a)};
        if (on_screen(p, &x0, &y0) && on_screen(q, &x1, &y1)) { mx = x1 - x0; my = y1 - y0; }
        add_move(t, g_mark[i].lo, g_mark[i].hi, mx, my);
        if (i + 1 == g_lock) { lx = mx; ly = my; }
        if (getenv("SFA_AIM_LOG")) printf("[mark] %u %d%s at %.1f %.1f move %.1f %.1f\n", g_n, i, i + 1 == g_lock ? " ring" : "", x0, y0, mx, my);
    }
    add_move(t, g_at_spark.lo, g_at_spark.hi, lx, ly);
    add_move(t, g_at_cross.lo, g_at_cross.hi, dx, 0);
    if (getenv("SFA_AIM_LOG")) printf("[move] %u deg %.3f cross %.1f now %.1f then %.1f\n", g_n, deg, g_cross_x, g_cross_now, g_cross_then);
}

/* bots.c, as the frame is sent: how the picture of this player's view is turned (GxTurn), 0: not */
int aim_turn(uint32_t obj, int port, int on_foot, GxTurn *t) {
    static int env = -1;
    if (env < 0) { env = getenv("SFA_INSTANT_AIM") ? atoi(getenv("SFA_INSTANT_AIM")) != 0 : 1; if (!env) g_instant_aim = 0; }
    g_cross_now = g_cross_then = 0;
    /* through a sniper scope the camera is at the player's eyes (0.3 from them, else about 4) and turns its own way */
    uint32_t vp = 0x8029B2F0u + (uint32_t)port * 0xBCu + 0x50u;
    if (on_foot && ppc_is_ram(obj) && hypotf(rdfl(vp) - rdfl(obj + 0x70), rdfl(vp + 8) - rdfl(obj + 0x78)) < 1.0f) on_foot = 0;
    float deg = predict(obj, port, on_foot);
    if (!g_instant_aim || (fabsf(deg) < 0.01f && fabsf(g_cross_then - g_cross_now) < 0.2f)) return 0;
    uint32_t v = 0x8029B2F0u + (uint32_t)port * 0xBCu;
    float ax[3][3], piv[3], u[3], w[3];
    for (int k = 0; k < 3; k++) {
        for (int i = 0; i < 3; i++) ax[k][i] = rdfl(v + 0x2C + 4 * (uint32_t)(3 * k + i));
        u[k] = ax[k][1]; /* the world's up, as the view sees it */
        w[k] = rdfl(obj + 0x70 + 4 * (uint32_t)k) - rdfl(v + 0x50 + 4 * (uint32_t)k);
    }
    for (int k = 0; k < 3; k++) piv[k] = ax[k][0] * w[0] + ax[k][1] * w[1] + ax[k][2] * w[2];
    moves(t, obj, deg);
    /* the camera goes round the player by deg: what it sees goes round by -deg */
    float a = -deg / DEG, c = cosf(a), n = sinf(a), k1 = 1 - c;
    float m[3][3] = {{c + u[0] * u[0] * k1, u[0] * u[1] * k1 - u[2] * n, u[0] * u[2] * k1 + u[1] * n},
                     {u[1] * u[0] * k1 + u[2] * n, c + u[1] * u[1] * k1, u[1] * u[2] * k1 - u[0] * n},
                     {u[2] * u[0] * k1 - u[1] * n, u[2] * u[1] * k1 + u[0] * n, c + u[2] * u[2] * k1}};
    for (int r = 0; r < 3; r++) {
        for (int i = 0; i < 3; i++) t->m[r][i] = m[r][i];
        t->m[r][3] = piv[r] - (m[r][0] * piv[0] + m[r][1] * piv[1] + m[r][2] * piv[2]);
        if (!isfinite(t->m[r][3])) return 0;
    }
    if (getenv("SFA_AIM_LOG")) printf("[turn] %u %.3f gain %.2f lag %.3f %.3f ahead %d\n", g_n, deg, g_gain, g_cross_now, g_cross_then, g_npend);
    return 1;
}

/* (testing) SFA_TEST_STICK=<frame>:<x>:<y>:<c x>:<c y>:<buttons hex>,...: in a match, port 1's controller from that
 * frame of the match on. SFA_TEST_LATE=<n>: the game gets it n frames later, as online. SFA_AIM_LOG=1: the views and
 * the turns. SFA_INSTANT_AIM=0: no instant aim. */
/* SFA_TEST_FACE=<degrees>: from frame 360 on it weaves that far to each side of the nearest other player instead, put next
 * to them, with Z held for 4 seconds of every 8. */
uint32_t bots_player_obj(int port);
static void face_pad(uint32_t t, uint8_t *p) {
    uint32_t me = rd32(0x80385D38u) - 1u, o = me < 4 ? bots_player_obj((int)me) : 0;
    float best = 1e9f, yaw = 0;
    uint32_t near_ = 0;
    if (!ppc_is_ram(o)) return;
    for (int k = 0; k < 4; k++) {
        uint32_t e = bots_player_obj(k);
        if (k == (int)me || !ppc_is_ram(e)) continue;
        float dx = rdfl(e + 0x70) - rdfl(o + 0x70), dz = rdfl(e + 0x78) - rdfl(o + 0x78), d = hypotf(dx, dz);
        if (d < best) { best = d; near_ = e; yaw = atan2f(dx, dz) * DEG; }
    }
    if (best > 1e8f) return;
    if (best > 30 && t % 60 == 0) { /* put next to them (every copy of the position in the object) */
        uint32_t was[3], to[3];
        float at[3] = {12, 1, 6};
        if (getenv("SFA_TEST_FACE_AT")) sscanf(getenv("SFA_TEST_FACE_AT"), "%f:%f:%f", at, at + 1, at + 2);
        for (uint32_t i = 0; i < 3; i++) {
            was[i] = rd32(o + 0x70 + 4 * i);
            to[i] = f2u(rdfl(near_ + 0x70 + 4 * i) + at[i]);
        }
        for (uint32_t f = 0; f < 0xC00; f += 4)
            if (fabsf(rdfl(o + f) - u2f(was[0])) < 0.6f && fabsf(rdfl(o + f + 4) - u2f(was[1])) < 2.5f && fabsf(rdfl(o + f + 8) - u2f(was[2])) < 0.6f) {
                printf("[face] copy +%X\n", f);
                for (uint32_t i = 0; i < 3; i++) wr32(o + f + 4 * i, to[i]);
            }
    }
    float err = wrapd(yaw + (float)atof(getenv("SFA_TEST_FACE")) * sinf((float)t * 0.06f) - atan2f(rdfl(o + 0x60), rdfl(o + 0x68)) * DEG);
    float x = -err * 9;
    p[2] = (uint8_t)(int8_t)(x > 100 ? 100 : x < -100 ? -100 : x);
    if (getenv("SFA_TEST_FACE_HOLD") && t % 240 > 20) { unsigned b = (unsigned)strtoul(getenv("SFA_TEST_FACE_HOLD"), NULL, 16); p[0] |= (uint8_t)(b >> 8); p[1] |= (uint8_t)b; if (b & 0x20) p[7] = 255; }
    if (t % 480 >= 240) { p[1] |= 0x10; p[3] = (uint8_t)(int8_t)(40 * sinf((float)t * 0.03f)); }
    if (t % 60 == 0) printf("[face] %u me %.1f %.1f nearest %.1f err %.1f\n", g_n, rdfl(o + 0x70), rdfl(o + 0x78), best, err);
}
static void test_pad(uint32_t t, uint8_t *p) {
    memset(p, 0, 12);
    for (const char *e = getenv("SFA_TEST_STICK"); e && *e;) {
        unsigned at = 0, b = 0;
        int x = 0, y = 0, cx = 0, cy = 0;
        if (sscanf(e, "%u:%d:%d:%d:%d:%x", &at, &x, &y, &cx, &cy, &b) == 6 && t >= at) {
            p[0] = (uint8_t)(b >> 8); p[1] = (uint8_t)b;
            p[2] = (uint8_t)x; p[3] = (uint8_t)y; p[4] = (uint8_t)cx; p[5] = (uint8_t)cy;
        }
        e = strchr(e, ',');
        if (e) e++;
    }
}
void aim_test_pads(uint32_t status) {
    static int on = -1, late;
    static uint32_t n;
    if (on < 0) {
        on = getenv("SFA_TEST_STICK") != NULL;
        late = getenv("SFA_TEST_LATE") ? atoi(getenv("SFA_TEST_LATE")) : 0;
        if (late < 0 || late > AIM_MAX) late = 0;
    }
    if (!on || g_game_state != 22) { n = 0; return; }
    uint32_t t = n++;
    if (t < 30) return;
    uint8_t p[12], next[AIM_MAX][12];
    test_pad(t - (uint32_t)late, p);
    for (int i = 0; i < late; i++) test_pad(t - (uint32_t)late + 1 + (uint32_t)i, next[i]);
    if (getenv("SFA_TEST_FACE") && t >= 360) {
        static uint8_t q[AIM_MAX + 1][12]; /* the newest is the one pressed now, `late` frames before the game gets it */
        memmove(q, q + 1, sizeof q - 12);
        memset(q[AIM_MAX], 0, 12);
        face_pad(t, q[AIM_MAX]);
        memcpy(p, q[AIM_MAX - late], 12);
        for (int i = 0; i < late; i++) memcpy(next[i], q[AIM_MAX - late + 1 + i], 12);
    }
    for (uint32_t i = 0; i < 10; i++) wr8(status + i, p[i]);
    extern int g_netplay;
    if (!g_netplay) aim_inputs(p, (const uint8_t (*)[12])next, late);
}
void aim_log_pads(uint32_t status) {
    g_n++;
    g_b = rd16(status); g_sx = (int8_t)rd8(status + 2); g_sy = (int8_t)rd8(status + 3);
    g_cx = (int8_t)rd8(status + 4); g_cy = (int8_t)rd8(status + 5);
}
/* the frame is being sent: this machine's player's view */
void aim_log_view(uint32_t player, int port) {
    static int on = -1;
    if (on < 0) on = getenv("SFA_AIM_LOG") != NULL;
    if (!on || g_game_state != 22) return;
    uint32_t v = 0x8029B2F0u + (uint32_t)port * 0xBCu;
    extern volatile uint32_t g_video_frame_number;
    printf("[vf] %u %u\n", g_n, g_video_frame_number);
    printf("[aim] %u %04X %d %d %d %d |", g_n, g_b, g_sx, g_sy, g_cx, g_cy);
    for (int i = 0; i < 12; i++) printf(" %.5f", rdfl(v + 0x2C + 4 * (uint32_t)i));
    printf(" |");
    if (ppc_is_ram(player)) for (int i = 0; i < 16; i++) printf(" %.4f", rdfl(player + 0x40 + 4 * (uint32_t)i));
    printf("\n");
}

