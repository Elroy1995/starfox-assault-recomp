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
 * nothing is predicted. */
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
/* the crosshair's place, measured: pixels (of 640) from the middle for that lead (degrees) and turn rate (a frame) */
static float cross(float lag, float rate, int f60) { return f60 ? -8.1f * lag - 21.8f * rate : -8.6f * lag - 5.6f * rate; }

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
    t->cross_x = 320.0f + g_cross_now;
    t->cross_dx = g_cross_then - g_cross_now;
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
