/* bots.c - computer players for VS mode.
 *
 * The game has no computer opponents in VS (the attract-mode matches are a pre-rendered movie), so a
 * bot is a stand-in controller: it reads the players' state from the game's memory and works the
 * stick and buttons of an empty port, the way a person would.
 *
 * What the game keeps per VS player (found from RAM snapshots of a match; see recomp/README.md):
 *   - the player object is the first argument of fn_8007FE88, called once per player per frame
 *     (the entry hook below records it); its controller port is the byte at +0x1FA
 *   - +0x60: facing direction (unit x, y, z); +0x70: position (x, y, z), y up
 *   - +0xDE: health (16 bits; 480 when full, a blaster hit takes 60)
 *   - +0xF0: the vehicle it's aboard (see "vehicles" below)
 * Controls on foot: the stick's x turns (right = counter-clockwise seen from above, i.e. from +x
 * towards +z), its y walks forward/back along the facing; A fires, B jumps, Z gets into a vehicle.
 * A player on foot aims with their own camera, so every player's camera has to keep updating (see
 * solo_view: one person against bots sees only their own view).
 *
 * Bots find their way with a map they learn as the match goes (see "the map, learned from where
 * players walk" below). A third of them like the Arwing and a third the Landmaster: they go for a free
 * one just after they appear or when nobody is near (see fly() and drive()).
 * SFA_BOTS=<ports> (e.g. "234") makes those ports bots during VS matches; for testing,
 * SFA_BOTS_FLY=1 sends every bot for an Arwing, SFA_BOTS_DRIVE=1 for a Landmaster,
 * (with SFA_BOTS_WARP=1: put right next to it), SFA_BOTS_NO_VEHICLES=1 for neither, and SFA_BOTS_DEBUG=1 logs
 * what each bot is doing, the scores, all damage taken and how well each weapon hits ([eff]).
 * On foot, bots also pick up items and use the weapons that work for them (see "weapons and items").
 * For testing: SFA_BOTS_NO_ITEMS=1 (no going for items), SFA_BOTS_GIVE=<weapon>:<ammo>,... (each bot
 * gets these when it appears), SFA_BOTS_WEAPON=<weapon> (use that one), SFA_BOTS_FIRE=tap|hold|charge,
 * SFA_BOTS_CYCLE=1 (stand still and go through those weapons, 2 s each),
 * SFA_BOTS_NO_DODGE=1 or =<ports> (no jumping when hit, for all bots or those). The debug log also gives
 * damage taken by each player, how well each bot hits ([effp]) and why a bot died ("out:", "FELL").
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "funcs.h"
#include "runtime.h"
#include "gx.h"

#define NPLAYERS 4
extern uint32_t g_game_state; /* hle.c: 22 = a VS match */

static uint32_t g_obj[NPLAYERS];   /* the player objects of the match in progress, by port */
static uint32_t g_obj_frame[NPLAYERS];
static uint32_t g_frame;            /* counts calls of the frame hook below */
static uint32_t g_damage;           /* (debug) health lost by all players */
static uint32_t g_damage_to[4];     /* (debug) ...by each */

static float rdf(uint32_t a) {
    uint32_t w = rd32(a);
    float f;
    memcpy(&f, &w, 4);
    return f;
}

/* ---- the map, learned from where players walk -----------------------------------------------------
 * Space is cut into cells (8 x 6 x 8 units, y up). Every 200 ms each player's cell is noted; moving
 * from one cell to a neighbouring one (less than 25 units, so not a respawn) proves that step can be
 * walked, and becomes a one-way link (one way because drops can't be climbed back). A bot finds its way
 * to a target by a breadth-first search over these links. The graph starts empty with each map and
 * grows as everyone (bots included) moves around. */
#define NAV_MAX 4096
#define NAV_LINKS 8
#define NAV_HASH 8192
typedef struct {
    int16_t cx, cy, cz;
    uint16_t nlinks;
    float x, y, z; /* where players actually stood in this cell (running average) */
    uint32_t samples;
    uint16_t link[NAV_LINKS];
} NavNode;
static NavNode g_nav[NAV_MAX];
static int g_nnav;
static int16_t g_nav_hash[NAV_HASH];
static int g_nav_stage = -1;
static int g_last_node[NPLAYERS] = {-1, -1, -1, -1};
static float g_last_pos[NPLAYERS][3];

/* Drops: where a bot walked off and fell to its death. Learned like the map (a bot dies after its height
 * fell more than 8 units in its last second; the spot it fell from is kept), and avoided from then on. */
#define HAZ_MAX 64
static float g_haz[HAZ_MAX][3];
static int g_nhaz;

static void haz_add(float x, float y, float z) {
    for (int i = 0; i < g_nhaz; i++)
        if (fabsf(g_haz[i][0] - x) < 4 && fabsf(g_haz[i][2] - z) < 4 && fabsf(g_haz[i][1] - y) < 3) return;
    int i = g_nhaz < HAZ_MAX ? g_nhaz++ : (int)(x * 7 + z * 13) & (HAZ_MAX - 1);
    g_haz[i][0] = x; g_haz[i][1] = y; g_haz[i][2] = z;
}

/* a known drop within r of (x, z) at about height y */
static int haz_near(float x, float y, float z, float r) {
    for (int i = 0; i < g_nhaz; i++)
        if (fabsf(g_haz[i][1] - y) < 4 && hypotf(g_haz[i][0] - x, g_haz[i][2] - z) < r) return 1;
    return 0;
}

static void nav_reset(void) {
    g_nhaz = 0;
    g_nnav = 0;
    memset(g_nav_hash, 0xFF, sizeof g_nav_hash);
    for (int p = 0; p < NPLAYERS; p++) g_last_node[p] = -1;
}

static int nav_cell(float x, float y, float z, int16_t c[3]) {
    c[0] = (int16_t)floorf(x / 8.0f);
    c[1] = (int16_t)floorf(y / 6.0f);
    c[2] = (int16_t)floorf(z / 8.0f);
    uint32_t h = ((uint32_t)c[0] * 73856093u) ^ ((uint32_t)c[1] * 19349663u) ^ ((uint32_t)c[2] * 83492791u);
    return (int)(h & (NAV_HASH - 1));
}

static int nav_find(float x, float y, float z, int add) {
    int16_t c[3];
    int h = nav_cell(x, y, z, c);
    for (int i = 0; i < NAV_HASH; i++, h = (h + 1) & (NAV_HASH - 1)) {
        int n = g_nav_hash[h];
        if (n < 0) {
            if (!add || g_nnav == NAV_MAX) return -1;
            n = g_nnav++;
            NavNode *nd = &g_nav[n];
            memset(nd, 0, sizeof *nd);
            nd->cx = c[0]; nd->cy = c[1]; nd->cz = c[2];
            g_nav_hash[h] = (int16_t)n;
            return n;
        }
        if (g_nav[n].cx == c[0] && g_nav[n].cy == c[1] && g_nav[n].cz == c[2]) return n;
    }
    return -1;
}

static void nav_link(int a, int b) {
    NavNode *n = &g_nav[a];
    for (int i = 0; i < n->nlinks; i++) if (n->link[i] == b) return;
    if (n->nlinks < NAV_LINKS) n->link[n->nlinks++] = (uint16_t)b;
}

/* the nearest known node to a point (its own cell first), within 20 units */
static int nav_nearest(float x, float y, float z) {
    int n = nav_find(x, y, z, 0);
    if (n >= 0) return n;
    float best = 20.0f * 20.0f;
    for (int i = 0; i < g_nnav; i++) {
        float dx = g_nav[i].x - x, dy = (g_nav[i].y - y) * 2.0f, dz = g_nav[i].z - z;
        float d = dx * dx + dy * dy + dz * dz;
        if (d < best) { best = d; n = i; }
    }
    return n;
}

/* the known cell nearest (x, y, z) within r (height counting like distance), or -1 */
static int nav_near(float x, float y, float z, float r) {
    int n = -1;
    float best = r * r;
    for (int i = 0; i < g_nnav; i++) {
        float dx = g_nav[i].x - x, dy = g_nav[i].y - y, dz = g_nav[i].z - z;
        float d = dx * dx + dy * dy + dz * dz;
        if (d < best) { best = d; n = i; }
    }
    return n;
}

/* record where player p is now (called every 200 ms) */
static void nav_note(int p, float x, float y, float z) {
    int n = nav_find(x, y, z, 1);
    if (n < 0) return;
    NavNode *nd = &g_nav[n];
    nd->samples++;
    float k = 1.0f / (float)(nd->samples < 16 ? nd->samples : 16);
    nd->x += (x - nd->x) * k; nd->y += (y - nd->y) * k; nd->z += (z - nd->z) * k;
    int last = g_last_node[p];
    float dx = x - g_last_pos[p][0], dy = y - g_last_pos[p][1], dz = z - g_last_pos[p][2];
    if (last >= 0 && last != n && dx * dx + dy * dy + dz * dz < 25.0f * 25.0f) nav_link(last, n);
    g_last_node[p] = n;
    g_last_pos[p][0] = x; g_last_pos[p][1] = y; g_last_pos[p][2] = z;
}

/* breadth-first search from a to b; returns the node to head for next (a few steps along the path,
 * for smoother walking), or -1 when b can't be reached over known links. *len (if given) gets the
 * path's length, from cell to cell. */
static int nav_route(int a, int b, float *len_out) {
    static int16_t prev[NAV_MAX];
    static uint16_t queue[NAV_MAX];
    if (len_out) *len_out = 0.0f;
    if (a < 0 || b < 0) return -1;
    if (a == b) return b;
    for (int i = 0; i < g_nnav; i++) prev[i] = -1;
    int head = 0, tail = 0;
    queue[tail++] = (uint16_t)a;
    prev[a] = (int16_t)a;
    while (head < tail) {
        int n = queue[head++];
        if (n == b) break;
        for (int i = 0; i < g_nav[n].nlinks; i++) {
            int m = g_nav[n].link[i];
            if (prev[m] >= 0) continue;
            prev[m] = (int16_t)n;
            queue[tail++] = (uint16_t)m;
        }
    }
    if (prev[b] < 0) return -1;
    int path[NAV_MAX], len = 0;
    float total = 0.0f;
    for (int n = b; n != a; n = prev[n]) {
        path[len++] = n;
        const NavNode *p = &g_nav[prev[n]], *q = &g_nav[n];
        total += sqrtf((p->x - q->x) * (p->x - q->x) + (p->y - q->y) * (p->y - q->y) + (p->z - q->z) * (p->z - q->z));
    }
    if (len_out) *len_out = total;
    return path[len - 1 - (len > 2 ? 1 : 0)]; /* the second step when there is one */
}
static int nav_next(int a, int b) { return nav_route(a, b, NULL); }

/* m2:fn_6_2BE4: the VS character-select screen's update, once a frame while it's open. */
static uint64_t g_charsel_tb, g_charsel_open_tb;
static uint32_t g_charsel_obj; /* the screen object (the hook's argument) */
static uint32_t g_charsel_session; /* counts openings of the screen */
void rt_hook_90C02BE4(Ctx *c) {
    extern int g_story_select_open; /* story co-op uses the screen (coop.c): no bots there */
    if (g_story_select_open) return;
    uint64_t t = rt_timebase();
    if (!g_charsel_tb || t - g_charsel_tb > 40500000ull) { /* opened (closed for over a second before) */
        g_charsel_session++;
        g_charsel_open_tb = t;
    }
    g_charsel_tb = t;
    g_charsel_obj = c->r[3];
    static int dbg = -1;
    if (dbg < 0) dbg = getenv("SFA_CS_DEBUG") != NULL;
    if (dbg && ppc_is_ram(g_charsel_obj)) {
        static uint32_t last[4][15];
        for (int i = 0; i < 4; i++) {
            uint32_t s = g_charsel_obj + 0x2DC + 0x3C * (uint32_t)i, w[15];
            int changed = 0;
            for (int k = 0; k < 15; k++) { w[k] = rd32(s + 4 * (uint32_t)k); changed |= w[k] != last[i][k] && k != 2 && k != 7; }
            if (changed) {
                printf("[cs] %u ms slot %d:", (uint32_t)(t / 40500ull), i + 1);
                for (int k = 0; k < 15; k++) printf(" %08x", w[k]);
                printf("\n");
                fflush(stdout);
            }
            (void)changed;
            memcpy(last[i], w, sizeof w);
        }
    }
}

static int charsel_open(void) { return g_charsel_tb && rt_timebase() - g_charsel_tb < 40500000ull / 5; }
/* ms since the screen opened (the timebase runs at 40.5 MHz) */
static uint32_t charsel_age_ms(void) { return (uint32_t)((rt_timebase() - g_charsel_open_tb) / 40500ull); }

/* One person against bots: their view over the whole screen. The VS views are drawn by the camera
 * objects' update, fn_8003ED3C (one per player, its port at +0x114): normally each gets its part of the
 * split screen (from the layout at 0x802A2B60 +0x153/+0x155), but while the word at 0x80385D38 is n
 * (not 0) only player n's camera is drawn, over the whole screen, and the HUD is laid out for one view
 * (0x80385D3C, the number of views, follows it). The game itself only clears it (when a match is set
 * up, fn_8003E968). So in a VS match where every player but one is a bot, it's set to that person's
 * port + 1, every frame, and the views are laid out by the hook below. SFA_VS_SPLIT=1 keeps the split
 * screen; netplay does too (the game must run the same on every machine). */
extern int g_netplay;
static uint32_t g_match_ports; /* ports with a player in the match in progress */
static int g_solo;              /* solo_view has set 0x80385D38 */
static int bot_mask(void);
/* Netplay: every machine shows its own player over the whole screen. The copies must stay identical (the game
 * keeps things like screen positions per view in memory), so the game runs the same everywhere: every player's
 * view is laid out as the whole screen (rectangle, zoom), all are drawn in full and widened alike for 16:9
 * (hle.c: wide_view), and what differs is only which view's drawing is shown: the others' draws are recorded
 * but not drawn (see "Whose drawing it is" below), and 0x80385D38 (one view's HUD) names this machine's player.
 * SFA_VS_SPLIT=1 keeps the split screen. */
int g_net_solo;
extern int netplay_local_port(void);
/* A match opens with a fly-over of the map (its own camera, the fifth: port 4 at +0x114), and only then do the
 * players' cameras start; while 0x80385D38 is set the game draws only that player's camera, so the fly-over
 * was black (until A skipped it). So 0x80385D38 is set only once a player's camera has been updated in this
 * match (rt_hook_8003ED3C notes it). */
static int g_player_cams; /* a player's camera has been updated in this match */
int g_rwatch_reset; /* (debug: the read watch in runtime.c starts its list afresh once it's 1) */
static void solo_view(void) {
    if (!g_player_cams) return;
    static int split = -1;
    if (split < 0) split = getenv("SFA_VS_SPLIT") && atoi(getenv("SFA_VS_SPLIT")) != 0;
    if (split) return;
    static int test = -2; /* SFA_NET_SOLO=<port> (testing): the netplay view without netplay */
    if (test == -2) test = getenv("SFA_NET_SOLO") ? atoi(getenv("SFA_NET_SOLO")) - 1 : -1;
    if (g_netplay || test >= 0) {
        int me = g_netplay ? netplay_local_port() : test;
        if (me < 0 || me >= NPLAYERS || !(g_match_ports >> me & 1)) return;
        wr32(0x80385D38u, (uint32_t)me + 1);
        g_solo = 1;
        g_net_solo = 1;
        return;
    }
    uint32_t people = g_match_ports & ~(uint32_t)bot_mask();
    if (!people || (people & (people - 1))) return; /* none, or more than one */
    int who = 0;
    while (!(people >> who & 1)) who++;
    wr32(0x80385D38u, (uint32_t)who + 1);
    g_solo = 1;
}

/* fn_8003ED3C(camera object): a VS view's update. With 0x80385D38 set, the game updates only the shown
 * player's camera, but a player on foot aims with their camera, so the others' would stop aiming (their
 * shots go wherever the camera last looked). So the layout is set here instead: the view's layout is
 * worked out only when its +0x24C differs from 0x80385D38 (then kept), giving the target rectangle
 * +0x250 x, +0x254 y, +0x258 width, +0x25C height, +0x260 a zoom (1 for the whole screen, 0.85 for a
 * part) and +0x264 "draw this view"; +0x6C..+0x78 is the rectangle in use, moving towards the target.
 * The person's view gets the whole screen; every other player's is still updated, into a small
 * rectangle past the picture's right and bottom edges (a negative position is taken as 0), where
 * nothing it draws can be seen. Cameras past the 4 players' are left to the game. */
/* Whose drawing it is (netplay). A view's update draws its 3D and its HUD (crosshair, radar, gauges) into display
 * lists, which it adds to the frame's four lists of them; the whole frame is sent later, list by list, so every
 * view's HUD comes after all the views' 3D. An entry (12 bytes: display list, next, size) is always taken from the
 * top of the frame's half of the buffer downwards (the word at 0x802FB050 +0x28, or +0x2C for the other half), so
 * all the entries a view makes lie between where the top was as its update began and where it is once the view is
 * flushed at the end. When the frame is sent, the entries of the other players' views are marked for the renderer
 * not to be shown (gx_hide). Only what drawing leaves in the game's memory differs, so the
 * machines stay in step. */
static uint32_t g_vn_hi[NPLAYERS], g_vn_lo[NPLAYERS]; /* a view's entries: lo <= address < hi */
static int g_vn_view = -1; /* the view being updated */
static uint32_t dl_top(void) { return rd32(0x802FB050u + 0x28u + 4u * (rd32(0x80386920u) & 1u)); }
void aim_view_begin(int port);
void rt_time_freeze(int on); /* threads.c */
int net_behind(void);        /* netplay.c */
static void view_nodes_begin(int port) {
    aim_view_begin(port);
    g_vn_view = port;
    g_vn_hi[port] = g_vn_lo[port] = dl_top();
}
int rt_skip_80177604(Ctx *c) {
    static int inside;
    if (inside || g_vn_view < 0 || c->lr != 0x8003F1C0u) return 0;
    inside = 1;
    if (g_net_solo) rt_time_freeze(1);
    rt_call(c, 0x80177604u); /* (the function itself: this hook lets it run while inside) */
    if (g_net_solo) rt_time_freeze(0);
    inside = 0;
    g_vn_lo[g_vn_view] = dl_top();
    g_vn_view = -1;
    return 1;
}
uint32_t bots_player_obj(int port) { return g_match_ports >> port & 1 ? g_obj[port] : 0; } /* (aim.c, testing) */
static int g_vn_hidden, g_vn_turned, g_vn_turn_on;
static int g_drop; /* this frame's picture is left out: this machine is behind (netplay.c, net_behind) */
static GxTurn g_vn_turn; /* instant aim (aim.c): this machine's player's view, turned */
int aim_turn(uint32_t obj, int port, int on_foot, GxTurn *t);
static int pose_on_foot(int port);
void aim_log_view(uint32_t player, int port);
void view_nodes_send(void) { /* the frame starts being sent (coop.c: fn_801751BC) */
    if (g_vn_turned) { g_vn_turned = 0; gx_turn(NULL); }
    uint32_t me = rd32(0x80385D38u) - 1u;
    if (me < NPLAYERS) aim_log_view(g_obj[me], (int)me);
    g_vn_turn_on = g_net_solo && g_game_state == 22 && me < NPLAYERS && aim_turn(g_obj[me], (int)me, pose_on_foot((int)me), &g_vn_turn);
    if (g_net_solo && g_game_state == 22 && g_drop) { g_vn_hidden = 1; gx_hide(3); return; } /* (3: and the frame isn't shown) */
    if (!g_vn_hidden) return;
    g_vn_hidden = 0;
    gx_hide(0);
}
void rt_hook_8015BBF0(Ctx *c) { /* GXCallDisplayList */
    uint32_t solo = rd32(0x80385D38u), n = c->r[30];
    if (!g_net_solo || c->lr != 0x80175244u || g_game_state != 22 || !solo) return;
    if (g_drop) return;
    int hide = 0;
    for (uint32_t p = 0; p < NPLAYERS; p++)
        if (p != solo - 1 && n >= g_vn_lo[p] && n < g_vn_hi[p]) hide = 1;
    if (hide != g_vn_hidden) gx_hide(g_vn_hidden = hide);
    int turn = g_vn_turn_on && solo <= NPLAYERS && n >= g_vn_lo[solo - 1] && n < g_vn_hi[solo - 1];
    if (turn != g_vn_turned) { g_vn_turned = turn; gx_turn(turn ? &g_vn_turn : NULL); }
}

static int g_hidden_view; /* the view being updated now is a bot's, not shown */
void coop_note_camera(uint32_t cam);
void rt_hook_8003ED3C(Ctx *c) {
    uint32_t cam = c->r[3], solo = rd32(0x80385D38u);
    if (ppc_is_ram(cam)) coop_note_camera(cam);
    g_hidden_view = 0;
    if (g_game_state == 22 && ppc_is_ram(cam) && rd32(cam + 0x114) < NPLAYERS && !g_player_cams) {
        g_player_cams = 1; /* the fly-over is over (see solo_view) */
        if (getenv("SFA_BOTS_DEBUG")) { printf("[bots] frame %u: the players' cameras start\n", g_frame); fflush(stdout); }
    }
    if (!g_solo || !solo || solo > NPLAYERS || !ppc_is_ram(cam)) return;
    uint32_t idx = rd32(cam + 0x114);
    if (idx >= NPLAYERS) {
        if (g_net_solo && g_game_state == 22 && !g_player_cams) g_drop = net_behind(); /* the fly-over */
        return;
    }
    g_hidden_view = idx != solo - 1;
    static int dbg = -1, dbg_n;
    if (dbg < 0) dbg = getenv("SFA_NET_SOLO_DEBUG") != NULL;
    if (dbg && g_net_solo && dbg_n < 60) { dbg_n++; printf("[solo] view of player %u (camera %08x)%s\n", idx + 1, cam, g_hidden_view ? " hidden" : ""); }
    float r[5] = {0.0f, 0.0f, 640.0f, 448.0f, 1.0f}; /* the person's: the whole screen */
    if (idx != solo - 1) { r[0] = 1000.0f; r[1] = 1000.0f; r[2] = 64.0f; r[3] = 44.0f; r[4] = 0.85f; }
    if (g_net_solo) { r[0] = r[1] = 0.0f; r[2] = 640.0f; r[3] = 448.0f; r[4] = 1.0f; } /* netplay: all alike */
    if (g_net_solo) view_nodes_begin((int)idx);
    if (g_net_solo && idx == solo - 1) g_drop = net_behind();
    wr32(cam + 0x24C, solo);
    for (int k = 0; k < 5; k++) wr32(cam + 0x250 + 4 * (uint32_t)k, f2u(r[k]));
    wr32(cam + 0x264, 1);
    if (idx != solo - 1 || g_net_solo) for (int k = 0; k < 4; k++) wr32(cam + 0x6C + 4 * (uint32_t)k, f2u(r[k]));
}

/* fn_8003CA20(list): draws the view being updated; fn_8003ED3C calls it (returning to 0x8003F1B0) once
 * the camera is set up. It walks a list of draw passes (next at +0x18, order byte +0xD, flags +6, callback
 * +0x2C called with the pass: the level's pieces, effects, the HUD's 3D parts, each player and vehicle...)
 * and calls each one whose flag 1 is set, while the order stays above the first pass's. A bot's view
 * isn't shown, yet drawing it cost as much as the person's: with three bots the game thread spent most
 * of each frame on views nobody sees and held only about 53 fps with the 60 fps option on. Skipping them
 * outright cut the bots' hits to about a third, though: drawing a player (fn_80077F1C) also places their
 * model, which their shots start from. So for a bot's view the walk is done here with only the passes
 * that also have flag 2 (players and vehicles: fn_80077F1C, fn_8004AC68, fn_8002BF4C, fn_80044A18), and
 * the function then does nothing itself. Measured on Katina Outpost: 60 fps with the game thread idle a
 * third of the time, and the bots' damage as in full matches. SFA_VS_DRAW_HIDDEN=1 (testing) draws
 * those views in full. */
/* Netplay: drawing the level (fn_80072658, a pass per piece) is nearly nine tenths of a view's work, 3 ms of the 16.7
 * for each other player's view on a slow PC, and nothing but itself and the graphics state uses what it writes to the
 * game's memory (checked by marking all of it and logging who reads it: only drawing). So it's left out of the views
 * that aren't shown, and of this player's own in a frame whose picture is left out (g_drop). The other passes always
 * run: some place models that shots start from (below). SFA_NET_DRAW_ALL=1 (testing) draws it all. */
static int g_net_walk; /* in a view's walk now */
int rt_skip_80072658(Ctx *c) {
    (void)c;
    static int all = -1;
    if (all < 0) all = getenv("SFA_NET_DRAW_ALL") != NULL;
    return g_net_solo && g_net_walk && (g_hidden_view || g_drop) && !all;
}
int rt_skip_8003CA20(Ctx *c) {
    static int draw = -1;
    if (g_net_solo) { /* netplay: every pass, but no game time passes, and not the level (rt_skip_80072658) */
        if (g_net_walk || c->lr != 0x8003F1B0u) return 0;
        g_net_walk = 1;
        rt_time_freeze(1);
        rt_call(c, 0x8003CA20u);
        rt_time_freeze(0);
        g_net_walk = 0;
        return 1;
    }
    if (draw < 0) draw = getenv("SFA_VS_DRAW_HIDDEN") && atoi(getenv("SFA_VS_DRAW_HIDDEN")) != 0;
    if (!g_hidden_view || draw || g_net_solo || c->lr != 0x8003F1B0u) return 0;
    uint32_t n = c->r[3], ret = c->lr;
    if (!ppc_is_ram(n)) return 1;
    int first = rd8(n + 0xD);
    for (int k = 0; k < 4096; k++) {
        uint32_t cb = rd32(n + 0x2C), fl = rd16(n + 6);
        if (cb && (fl & 3) == 3) {
            c->r[3] = n;
            c->lr = 0x8003CA68u; /* (as from the game's own call) */
            rt_call(c, cb);
        }
        n = rd32(n + 0x18);
        if (!ppc_is_ram(n) || first >= (int)rd8(n + 0xD)) break;
    }
    c->lr = ret;
    return 1;
}

/* fn_801020C8(camera): draws the sniper scope in a view (its button hints too). It has two layouts, in a table
 * at 0x8025CDF0: one player's over the whole screen (+0x50: centered at 320,224) and a split screen's (+0x450:
 * smaller, centered at 160,112, plus the view's corner from 0x802D7E28/0x802D7E38, which is the screen's
 * top-left corner for player 1). It takes the split screen's in VS (0x802A2B60 +0x13D = 1), so with the one view
 * over the whole screen the scope sat in the middle of the top-left quarter. So while that view is shown, the
 * function sees one player (+0x13D 0, +0x13F at most 1, +0x153 players 1) and its one-player layout, and the
 * three bytes are put back afterwards. */
int rt_skip_801020C8(Ctx *c) {
    static int inside;
    if (inside || g_game_state != 22 || !g_solo || !rd32(0x80385D38u)) return 0;
    uint32_t b = 0x802A2B60u;
    uint8_t mode = rd8(b + 0x13D), coop = rd8(b + 0x13F), players = rd8(b + 0x153);
    wr8(b + 0x13D, 0);
    if (coop > 1) wr8(b + 0x13F, 1);
    wr8(b + 0x153, 1);
    inside = 1;
    rt_call(c, 0x801020C8u); /* (the function itself: this hook lets it run while inside) */
    inside = 0;
    wr8(b + 0x13D, mode);
    wr8(b + 0x13F, coop);
    wr8(b + 0x153, players);
    return 1;
}

/* fn_8007FE88(player): the per-player update in VS (and elsewhere). */
static void veh_report(void);
/* (debug) per weapon: ms spent firing lined up at someone, and the health they lost meanwhile */
static uint32_t g_eff_ms[18], g_eff_dmg[18], g_effp_ms[4], g_effp_dmg[4];
void coop_note_update(uint32_t obj);
void rt_hook_8007FE88(Ctx *c) {
    uint32_t obj = c->r[3];
    if (!ppc_is_ram(obj)) return;
    coop_note_update(obj);
    uint32_t port = rd8(obj + 0x1FA);
    if (port >= NPLAYERS) return;
    {
        static uint8_t chars[NPLAYERS] = {0xFF, 0xFF, 0xFF, 0xFF};
        uint8_t ch = rd8(obj + 0x1FB);
        if (ch != chars[port] && getenv("SFA_BOTS_DEBUG")) {
            chars[port] = ch;
            printf("[bots] player %u plays character %u\n", port + 1, ch);
            fflush(stdout);
        }
    }
    if (port == 0) {
        g_frame++;
        static uint32_t next_report; /* with SFA_BOTS: the score table (0x802A2E63, one byte per port) */
        if (getenv("SFA_BOTS_DEBUG") && g_frame >= next_report) {
            next_report = g_frame + 300;
            printf("[bots] frame %u: scores %u %u %u %u; damage %u; map %d cells, %d drops\n", g_frame, rd8(0x802A2E63u),
                   rd8(0x802A2E64u), rd8(0x802A2E65u), rd8(0x802A2E66u), g_damage, g_nnav, g_nhaz);
            veh_report();
            printf("[bots]   damage taken by player: %u %u %u %u\n", g_damage_to[0], g_damage_to[1], g_damage_to[2], g_damage_to[3]);
            for (int p = 1; p < 4; p++)
                if (g_effp_ms[p]) printf("[effp] player %d: fired %.1f s, %u damage, %.0f per s\n", p + 1, g_effp_ms[p] / 1000.0,
                                         g_effp_dmg[p], g_effp_dmg[p] * 1000.0 / g_effp_ms[p]);
            for (int w = 0; w < 18; w++)
                if (g_eff_ms[w]) printf("[eff] weapon %d: fired %.1f s, %u damage, %.0f per s\n", w, g_eff_ms[w] / 1000.0,
                                        g_eff_dmg[w], g_eff_dmg[w] * 1000.0 / g_eff_ms[w]);
            fflush(stdout);
        }
    }
    { /* (debug) all damage taken, from the players' health */
        static int16_t last_hp[NPLAYERS]; static uint32_t last_obj[NPLAYERS];
        int16_t hp = (int16_t)rd16(obj + 0xDE);
        if (obj == last_obj[port] && hp < last_hp[port]) { g_damage += (uint32_t)(last_hp[port] - hp); g_damage_to[port] += (uint32_t)(last_hp[port] - hp); }
        last_hp[port] = hp; last_obj[port] = obj;
    }
    g_obj[port] = obj;
    g_obj_frame[port] = g_frame;
    if (g_game_state == 22) g_match_ports |= 1u << port;
    else g_match_ports = g_player_cams = 0;
    if (g_game_state != 22) return;
    if (port == 0) solo_view();
    int stage = rd8(0x802A2B60u + 0x13C);
    if (stage != g_nav_stage) { g_nav_stage = stage; nav_reset(); } /* a new map: learn it from scratch */
    if ((g_frame + (uint32_t)port) % 6 == 0) { /* every 200 ms at 30 fps */
        float x = rdf(obj + 0x70), y = rdf(obj + 0x74), z = rdf(obj + 0x78);
        if (isfinite(x) && isfinite(y) && isfinite(z)) nav_note((int)port, x, y, z);
    }
}


/* ---- vehicles --------------------------------------------------------------------------------------
 * The vehicles in VS are objects of their own, found by their per-frame updates (entry hooks below):
 * the Arwing's (fn_8004AE38; it is built by fn_8004A790) and the Landmaster's (fn_8002D590; built by
 * fn_8002C0E8). (fn_800514B8 and fn_80055A4C, built by fn_80050F24 and fn_800554C8, are vehicles used
 * outside VS.) The VS spawner (module m0, fn_4_2C7C) puts them on a map's spawn points; which kinds a
 * map may have is a bit mask in its stage-table entry (byte 6, copied to 0x802A2E46: 2 = Landmaster,
 * 4 = Arwing; Katina Outpost has both). Like the players they keep a 3x4 matrix at +0x40 (rows: left,
 * up, forward) and their position at +0x70. A player aboard one keeps its own object, frozen where it
 * got in, with the vehicle's address at +0xF0. Z next to a vehicle (the game shows "PRESS Z") gets in.
 * The Arwing, measured: the stick's x turns as on foot and its y pitches (up = nose down; the pitch stops
 * near 40 degrees and levels out when let go), A fires, X slows down and lands; it cruises at about 37
 * units a second. */
enum { VEH_ARWING = 0, VEH_OTHER1, VEH_OTHER2, VEH_LANDMASTER };
#define VEH_MAX 32
typedef struct { uint32_t obj, frame; int kind; } Vehicle;
static Vehicle g_veh[VEH_MAX];
static int g_nveh;

static void veh_note(uint32_t obj, int kind) {
    if (!ppc_is_ram(obj)) return;
    int i, stale = -1;
    for (i = 0; i < g_nveh && g_veh[i].obj != obj; i++)
        if (g_frame - g_veh[i].frame > 300) stale = i;
    if (i == g_nveh) { /* a new one (or one rebuilt at the same address) */
        if (g_nveh < VEH_MAX) g_nveh++;
        else if (stale >= 0) i = stale;
        else return;
        g_veh[i].obj = obj;
    }
    g_veh[i].kind = kind;
    g_veh[i].frame = g_frame;
}
void rt_hook_8004AE38(Ctx *c) { veh_note(c->r[3], VEH_ARWING); }
void rt_hook_800514B8(Ctx *c) { veh_note(c->r[3], VEH_OTHER1); }
void rt_hook_80055A4C(Ctx *c) { veh_note(c->r[3], VEH_OTHER2); }
void rt_hook_8002D590(Ctx *c) { veh_note(c->r[3], VEH_LANDMASTER); }

/* the vehicle at obj, if it's still running: its kind, else -1 */
static int veh_kind(uint32_t obj) {
    if (!obj) return -1;
    for (int i = 0; i < g_nveh; i++)
        if (g_veh[i].obj == obj && g_frame - g_veh[i].frame <= 30) return g_veh[i].kind;
    return -1;
}

/* where a player is and which way it points: its own body, or the vehicle it's aboard */
typedef struct { float x, y, z, fx, fy, fz; uint32_t veh; int kind; } Pose;

static int pose(int port, Pose *p) {
    uint32_t o = g_obj[port];
    if (!o || g_frame - g_obj_frame[port] > 30) return 0; /* not updated lately: gone */
    uint32_t v = rd32(o + 0xF0);
    int kind = ppc_is_ram(v) ? veh_kind(v) : -1;
    uint32_t b = kind >= 0 ? v : o;
    p->veh = kind >= 0 ? v : 0;
    p->kind = kind;
    p->x = rdf(b + 0x70);
    p->y = rdf(b + 0x74);
    p->z = rdf(b + 0x78);
    p->fx = rdf(b + 0x60);
    p->fy = rdf(b + 0x64);
    p->fz = rdf(b + 0x68);
    return isfinite(p->x) && isfinite(p->y) && isfinite(p->z) && isfinite(p->fx) && isfinite(p->fy) &&
           isfinite(p->fz);
}

static int pose_on_foot(int port) {
    Pose p;
    return pose(port, &p) && p.kind < 0 && !ppc_is_ram(rd32(g_obj[port] + 0xF0));
}

/* a player's health (on foot), or -1 */
static int other_hp(int port) {
    uint32_t o = g_obj[port];
    if (!o || g_frame - g_obj_frame[port] > 30 || veh_kind(rd32(o + 0xF0)) >= 0) return -1;
    return (int16_t)rd16(o + 0xDE);
}

/* someone is aboard the vehicle at v */
static int veh_taken(uint32_t v) {
    for (int p = 0; p < NPLAYERS; p++) {
        uint32_t o = g_obj[p];
        if (o && g_frame - g_obj_frame[p] <= 30 && rd32(o + 0xF0) == v) return 1;
    }
    return 0;
}

/* (debug) the vehicles running now */
static void veh_report(void) {
    for (int i = 0; i < g_nveh; i++)
        if (g_frame - g_veh[i].frame <= 30)
            printf("[bots]   vehicle %08x kind %d at (%.0f, %.0f, %.0f)%s\n", g_veh[i].obj, g_veh[i].kind,
                   rdf(g_veh[i].obj + 0x70), rdf(g_veh[i].obj + 0x74), rdf(g_veh[i].obj + 0x78),
                   veh_taken(g_veh[i].obj) ? " taken" : "");
}

/* a vehicle of this kind is on the map now */
static int veh_on_map(int kind) {
    for (int i = 0; i < g_nveh; i++)
        if (g_veh[i].kind == kind && g_frame - g_veh[i].frame <= 30) return 1;
    return 0;
}

/* the lowest ground any player has stood on in this map (from the learned map) */
static float floor_y(void) {
    float lo = 1e30f;
    for (int i = 0; i < g_nnav; i++) if (g_nav[i].y < lo) lo = g_nav[i].y;
    return lo < 1e29f ? lo : 0.0f;
}

typedef struct {
    float last_x, last_z;
    uint32_t still_since, last_check;
    uint32_t wander_until; /* walking off on its own heading after getting stuck */
    uint32_t ignore_until[NPLAYERS]; /* targets it couldn't get at (behind a wall, another floor) */
    uint32_t idle_since;             /* when it last moved, walking or not */
    float hist[4][3];                /* its position over the last second (every 250 ms), oldest first */
    int alive;
    float wander_x, wander_z;
    uint32_t rng;
    int likes;                       /* the vehicle it goes for when one is free nearby (-1: none) */
    uint32_t veh_goal, veh_goal_since, veh_skip; /* the Arwing it's walking to, since when; one it gave up on */
    uint32_t charge_since;           /* flying: holding A for a charged shot since */
    uint32_t fly_check, climb_until; /* flying: last progress check; climbing away from an obstacle until */
    uint32_t extend_until;           /* flying: straight on, away from a target too close to turn onto */
    uint32_t last_stuck;             /* driving: when it last ran into something */
    uint32_t alive_since;            /* when it (re)appeared */
    uint32_t veh_pause_until;        /* no Arwings until then (couldn't get to one) */
    float fly_last[3];
    uint32_t unstick_until, turn_since; float turn_fx, turn_fz; /* stuck: backing off and jumping until */
    uint32_t fire_since, last_fire; int fire_target, fire_hp; /* shooting at fire_target since, its health then */
    uint32_t chase_since; int chase_target; float chase_dist; /* flying: chasing chase_target, nearest so far */
    uint32_t item_goal, item_id, item_since;      /* on foot: the item it's walking to (object, its id), since */
    int item_kind; float item_x, item_z;          /* (debug) that item's kind and place */
    int last_hp;                                  /* its health last frame (a player gone with health left fell) */
    uint32_t dodge_until, hit_at; int dodge_hp;   /* dodging: the next jump; when it was last hit; its health */
    uint32_t item_skip[4]; uint32_t item_skip_until[4]; /* items it couldn't get to, and until when */
    uint32_t switch_at;                           /* when it last pressed up on the D-pad (next weapon) */
    uint32_t charge_from;                         /* on foot: holding A for a charged shot since */
    int given;                                    /* (testing) SFA_BOTS_GIVE applied to this life */
} BotMind;

static uint32_t next_rand(BotMind *m) {
    m->rng = m->rng * 1664525u + 1013904223u;
    return m->rng >> 8;
}
static BotMind g_mind[NPLAYERS];
static int g_eff_last_hp[NPLAYERS][NPLAYERS]; static uint32_t g_eff_last_ms[NPLAYERS];

/* ---- weapons and items (on foot) ------------------------------------------------------------------
 * A player's weapons: the byte at +0x200 is the one in hand (0 = the blaster), and the ammo of weapon w is
 * the 16-bit number at +0x21A + 2w (-1: unlimited, the blaster; 0: not carried). Up on the D-pad takes the
 * next weapon carried, down the one before, in the order listed at +0x202. The weapons' table is at
 * 0x8022BB20, 0x24 bytes each: +4 ammo a pickup gives, +8 the most a player can carry.
 *
 * The items lying about: game info (0x802A2B60) +0x184 heads a group of objects (+8: how many), linked by
 * +0x18; an item's byte +4 is 9, +0x168 its kind (16 bits) and +0x80 its position. A player on foot takes
 * one by walking within 3 of it (fn_80022BF0, from the player's update fn_8007871C; fn_80084434 then
 * gives what it holds). Kinds 0-10 are weapons (k_item_weapon), 14-16 restore health, others are
 * power-ups (a barrier, a booster pack...). */
#define ITEMS_HEAD (0x802A2B60u + 0x184)
#define WEAPON_TABLE 0x8022BB20u
static const int8_t k_item_weapon[11] = {1, 2, 4, 5, 6, 8, 9, 14, 13, 7, 16};

static int weapon_ammo(uint32_t obj, int w) { return (int16_t)rd16(obj + 0x21A + 2 * (uint32_t)w); }
static int weapon_max(int w) { return (int16_t)rd16(WEAPON_TABLE + 0x24 * (uint32_t)w + 8); }

/* the items on the map now */
typedef struct { uint32_t obj, id; int kind; float x, y, z; } Item;
static int items_now(Item *out, int max) {
    uint32_t o = rd32(ITEMS_HEAD);
    if (!ppc_is_ram(o)) return 0;
    int n = 0, left = rd16(o + 8);
    while (left-- > 0 && n < max && ppc_is_ram(o = rd32(o + 0x18))) {
        if (rd8(o + 4) != 9) continue;
        Item *it = &out[n];
        it->obj = o; it->id = rd32(o); it->kind = rd16(o + 0x168);
        it->x = rdf(o + 0x80); it->y = rdf(o + 0x84); it->z = rdf(o + 0x88);
        if (isfinite(it->x) && isfinite(it->y) && isfinite(it->z) && it->kind < 0x1E) n++;
    }
    return n;
}

typedef struct WeaponUse WeaponUse;
static WeaponUse *weapon_use(int w);

/* how much a bot wants an item of this kind now (0: not at all) */
static int item_worth(uint32_t me_obj, int kind) {
    int hp = (int16_t)rd16(me_obj + 0xDE);
    if (kind >= 0 && kind <= 10) {
        int w = k_item_weapon[kind], a = weapon_ammo(me_obj, w), mx = weapon_max(w);
        if (!weapon_use(w)) return 0; /* one bots don't use */
        return a < 0 || (mx > 0 && a * 2 >= mx) ? 0 : a == 0 ? 3 : 1;
    }
    if (kind >= 14 && kind <= 16) return hp < 240 ? 5 : hp < 400 ? 1 : 0;
    return kind < 0x1E ? 1 : 0;
}

/* How each weapon is used: how far the target may be (lo-hi), how lined up it must be, how A is pressed,
 * and how much it's preferred (higher first; the blaster is 1). Measured as damage per second of firing
 * lined up (SFA_BOTS_DEBUG's [eff] lines, Katina Outpost): blaster taps 45, the Gatling held 50, the heavy
 * gun (14) 25, the homing launcher 23, the blaster charged 12, the sniper rifle 0 (bots line it up too
 * rarely). So the Gatling is first where it reaches, the homing launcher only for targets further than the
 * blaster does well at, and the others aren't used. */
enum { FIRE_TAP, FIRE_HOLD, FIRE_CHARGE };
struct WeaponUse { int8_t w, mode, pref; float lo, hi, deg, dy; };
static WeaponUse k_use[] = {
    /* w  mode        pref  lo    hi     deg  dy */
    {6, FIRE_HOLD, 8, 0, 120, 10, 25},   /* Gatling gun */
    {1, FIRE_TAP, 7, 120, 220, 25, 40},  /* homing launcher */
    {0, FIRE_TAP, 1, 0, 170, 12, 25},    /* blaster */
};

static WeaponUse *weapon_use(int w) {
    for (size_t i = 0; i < sizeof k_use / sizeof k_use[0]; i++) if (k_use[i].w == w) return &k_use[i];
    return NULL;
}

/* the weapon to use at this distance: the most preferred one carried (with ammo) that reaches */
static int weapon_pick(uint32_t obj, float dist) {
    static int force = -2;
    if (force == -2) force = getenv("SFA_BOTS_WEAPON") ? atoi(getenv("SFA_BOTS_WEAPON")) : -1;
    if (force >= 0 && force < 18 && weapon_ammo(obj, force) != 0) return force;
    int best = 0, bp = 0;
    for (size_t i = 0; i < sizeof k_use / sizeof k_use[0]; i++) {
        WeaponUse *u = &k_use[i];
        if (u->pref > bp && weapon_ammo(obj, u->w) != 0 && dist >= u->lo && dist <= u->hi) { best = u->w; bp = u->pref; }
    }
    return best;
}

/* On foot: picks the weapon for the target's distance (up on the D-pad until it's in hand: one press,
 * then 350 ms for it to show) and fires it when lined up. The blaster fires a shot a press, as fast as
 * presses go (every 200 ms; 8 hits take a player's 480 health); held, A charges a shot. */
static void foot_attack(BotMind *m, uint32_t obj, float deg, float dist, float dy, PadState *out, uint32_t now_ms) {
    int cur = rd8(obj + 0x200), want = weapon_pick(obj, dist);
    WeaponUse *cu = weapon_use(cur), *wu = weapon_use(want);
    /* the one in hand still reaches (with some slack) and isn't less preferred: keep it */
    if (cu && wu && cur != want && weapon_ammo(obj, cur) != 0 && cu->pref >= wu->pref && dist >= cu->lo - 10.0f &&
        dist <= cu->hi + 20.0f)
        want = cur;
    if (cur != want && weapon_ammo(obj, want) != 0) {
        if (now_ms - m->switch_at > 350) m->switch_at = now_ms;
        if (now_ms - m->switch_at < 100) out->buttons |= 0x8;
        m->charge_from = 0;
        return;
    }
    WeaponUse *u = weapon_use(cur);
    static WeaponUse other = {0, FIRE_TAP, 1, 0, 170, 12, 25};
    if (!u) u = &other;
    int mode = u->mode;
    static int fmode = -2;
    if (fmode == -2) {
        const char *e = getenv("SFA_BOTS_FIRE");
        fmode = !e ? -1 : !strcmp(e, "hold") ? FIRE_HOLD : !strcmp(e, "charge") ? FIRE_CHARGE : FIRE_TAP;
    }
    if (fmode >= 0) mode = fmode;
    int aimed = deg < u->deg && dist < u->hi + 20.0f && fabsf(dy) < u->dy;
    if (mode == FIRE_HOLD) {
        if (aimed) out->buttons |= 0x100;
    } else if (mode == FIRE_CHARGE) {
        /* hold A from roughly lined up; let go when lined up after a second (or after 3 s regardless) */
        if (!m->charge_from && deg < u->deg * 3 && dist < u->hi + 40.0f) m->charge_from = now_ms;
        if (m->charge_from) {
            uint32_t held = now_ms - m->charge_from;
            if ((held > 1000 && aimed) || held > 3000) m->charge_from = 0; /* let go: the shot */
            else out->buttons |= 0x100;
        }
    } else if (aimed && now_ms % 200 < 100) {
        out->buttons |= 0x100;
    }
}

/* Flying an Arwing towards (tx, ty, tz). It turns with the stick's x and pitches with its y (up = nose
 * down) towards a height: well above the map's lowest ground while the target is far (over the
 * buildings), just above the target when close, and never below the ground + 8. Hardly moving for half
 * a second means it flew into something: it climbs and turns for a second and a half. Lined up (within
 * about 7 degrees across and 11 up/down) and in range it fires as fast as presses go; roughly ahead it
 * holds A for a charged shot instead and lets go after a second. */
static int fly(int port, const Pose *me, float tx, float ty, float tz, PadState *out, uint32_t now_ms) {
    BotMind *m = &g_mind[port];
    float dx = tx - me->x, dy = ty - me->y, dz = tz - me->z;
    float horiz = sqrtf(dx * dx + dz * dz), dist = sqrtf(horiz * horiz + dy * dy);
    float flen = sqrtf(me->fx * me->fx + me->fz * me->fz);
    float yaw = 0.0f;
    if (flen > 1e-3f && horiz > 1e-3f)
        yaw = atan2f((me->fx * dz - me->fz * dx) / (flen * horiz), (me->fx * dx + me->fz * dz) / (flen * horiz));
    float ground = floor_y();
    if (now_ms - m->fly_check >= 500) {
        float mx = me->x - m->fly_last[0], my = me->y - m->fly_last[1], mz = me->z - m->fly_last[2];
        if (m->fly_check && now_ms - m->fly_check < 1000 && mx * mx + my * my + mz * mz < 4.0f * 4.0f)
            m->climb_until = now_ms + 1500;
        m->fly_last[0] = me->x; m->fly_last[1] = me->y; m->fly_last[2] = me->z;
        m->fly_check = now_ms;
    }
    float want = ty + 3.0f;
    if (horiz > 90.0f) want = (ty > ground ? ty : ground) + 25.0f;
    if (want < ground + 8.0f) want = ground + 8.0f;
    float want_pitch = atan2f(want - me->y, horiz > 25.0f ? horiz : 25.0f);
    if (want_pitch > 0.6f) want_pitch = 0.6f;
    if (want_pitch < -0.6f) want_pitch = -0.6f;
    float fy = me->fy < -1.0f ? -1.0f : me->fy > 1.0f ? 1.0f : me->fy;
    float pitch = asinf(fy);
    int sy = (int)(-(want_pitch - pitch) * 220.0f);
    int sx = (int)(yaw * 160.0f);
    /* a target close by and off to the side can't be turned onto (the turn is wider): fly on, away from
     * it, and come back round from further out */
    if (horiz < 45.0f && fabsf(yaw) > 1.0f && now_ms >= m->extend_until + 1500) m->extend_until = now_ms + 3000;
    if (now_ms < m->extend_until) {
        if (horiz > 100.0f) m->extend_until = 0;
        else sx = 0;
    }
    if (now_ms < m->climb_until) { sy = -100; sx = 100; }
    out->stick_x = (int8_t)(sx > 100 ? 100 : sx < -100 ? -100 : sx);
    out->stick_y = (int8_t)(sy > 100 ? 100 : sy < -100 ? -100 : sy);
    float aim_pitch = atan2f(dy, horiz > 1.0f ? horiz : 1.0f);
    int lined_up = fabsf(yaw) < 0.12f && fabsf(aim_pitch - pitch) < 0.2f;
    if (dist < 220.0f && lined_up) {
        m->charge_since = 0;
        if (now_ms % 160 < 80) out->buttons |= 0x100;
    } else if (dist < 260.0f && fabsf(yaw) < 0.5f) {
        if (!m->charge_since) m->charge_since = now_ms;
        if (now_ms - m->charge_since < 1000) out->buttons |= 0x100;
        else if (now_ms - m->charge_since > 1250) m->charge_since = 0;
    } else {
        m->charge_since = 0;
    }
    static int debug = -1;
    if (debug < 0) debug = getenv("SFA_BOTS_DEBUG") != NULL;
    static uint32_t last_dbg[NPLAYERS];
    if (debug && now_ms - last_dbg[port] >= 2500) {
        last_dbg[port] = now_ms;
        printf("[bot %d] flying at (%.0f, %.0f, %.0f) -> (%.0f, %.0f, %.0f) %.0f away, yaw %.0f, pitch %.0f (want %.0f)%s, "
               "stick %d,%d%s\n", port + 1, me->x, me->y, me->z, tx, ty, tz, dist, yaw * 57.3f, pitch * 57.3f,
               want_pitch * 57.3f, now_ms < m->climb_until ? " climbing" : "", out->stick_x, out->stick_y,
               out->buttons & 0x100 ? " firing" : "");
        fflush(stdout);
    }
    return 1;
}


/* Driving a Landmaster at player `target` (at tx, ty, tz), by way of (gx, gz) (a step along the learned
 * map when the way isn't clear). Measured: the stick's x turns it on the spot (as on foot, about 170
 * degrees a second), its y drives (forward 20-27 units a second, back slower); A fires the cannon
 * straight ahead, B boosts, R (or L) hovers up. It turns towards where it's going, drives while roughly
 * facing it (and further than 30 from the target), and fires when it's lined up in
 * range (whether or not the way is clear: shells that don't land are dealt with below). Hardly moving for a second while driving means it ran into something: it backs off turning for
 * 0.7 s, then hovers forward for 0.8 s (twice within 6 s: it backs off for longer, drives off on a heading of its own for 2.5 s and leaves that target for 8 s). Shells that don't land (2.5 s of firing without the target's
 * health going down) mean something is in the way: it leaves that target for a while. */
static int drive(int port, const Pose *me, int target, float tx, float ty, float tz, float gx, float gz, int clear,
                 PadState *out, uint32_t now_ms) {
    BotMind *m = &g_mind[port];
    float flen = sqrtf(me->fx * me->fx + me->fz * me->fz);
    float dx = tx - me->x, dz = tz - me->z, dy = ty - me->y, dist = sqrtf(dx * dx + dz * dz);
    float ex = gx - me->x, ez = gz - me->z, edist = sqrtf(ex * ex + ez * ez);
    if (flen < 1e-3f || dist < 1e-3f) return 1;
    if (dist < 70.0f && fabsf(dy) < 6.0f) clear = 1; /* close by on the same level: straight at them */
    float aim = atan2f((me->fx * dz - me->fz * dx) / (flen * dist), (me->fx * dx + me->fz * dz) / (flen * dist));
    float ang = aim;
    if (edist > 1.0f && !clear)
        ang = atan2f((me->fx * ez - me->fz * ex) / (flen * edist), (me->fx * ex + me->fz * ez) / (flen * edist));
    int forward = fabsf(ang) < 0.6f && (dist > 30.0f || !clear);
    if (now_ms < m->wander_until && now_ms >= m->climb_until) { /* driving off on a heading of its own */
        ang = atan2f((me->fx * m->wander_z - me->fz * m->wander_x) / flen, (me->fx * m->wander_x + me->fz * m->wander_z) / flen);
        forward = fabsf(ang) < 0.6f;
    }
    if (now_ms - m->fly_check >= 500) {
        float mx = me->x - m->fly_last[0], mz = me->z - m->fly_last[2];
        if (m->fly_check && now_ms - m->fly_check < 1000 && m->fly_last[1] > 0.5f && mx * mx + mz * mz < 2.0f * 2.0f &&
            now_ms >= m->climb_until + 1000) {
            m->climb_until = now_ms + 1500;
            /* stuck again soon after the last time: that target can't be got at from here for now; back
             * off for longer and then drive off somewhere else for 2.5 s */
            if (now_ms - m->last_stuck < 6000) {
                m->ignore_until[target] = now_ms + 8000;
                m->climb_until = now_ms + 2000;
                float h = atan2f(me->fz, me->fx) + 1.57f + (float)(next_rand(m) % 1000) / 1000.0f * 3.14f;
                m->wander_x = cosf(h);
                m->wander_z = sinf(h);
                m->wander_until = m->climb_until + 2500;
            }
            m->last_stuck = now_ms;
        }
        m->fly_last[0] = me->x; m->fly_last[2] = me->z;
        m->fly_last[1] = forward ? 1.0f : 0.0f; /* (whether it was trying to drive) */
        m->fly_check = now_ms;
    }
    int sx = (int)(ang * 150.0f);
    out->stick_x = (int8_t)(sx > 100 ? 100 : sx < -100 ? -100 : sx);
    out->stick_y = forward ? 100 : 0;
    if (now_ms < m->climb_until) {
        if (m->climb_until - now_ms > 800) { out->stick_y = -100; out->stick_x = (m->rng >> 9 & 1) ? 100 : -100; }
        else { out->stick_y = 100; out->stick_x = 0; out->buttons |= 0x20; out->trigger_r = 255; }
    }
    if (fabsf(aim) < 0.12f && dist < 160.0f && fabsf(dy) < 20.0f && now_ms % 300 < 120) {
        out->buttons |= 0x100;
        m->last_fire = now_ms;
    }
    int hp = other_hp(target);
    if (now_ms - m->last_fire < 600 && hp >= 0) {
        if (!m->fire_since || m->fire_target != target) {
            m->fire_since = now_ms; m->fire_target = target; m->fire_hp = hp;
        } else if (now_ms - m->fire_since > 2500) {
            if (hp >= m->fire_hp) m->ignore_until[target] = now_ms + 6000;
            m->fire_since = now_ms; m->fire_hp = hp;
        }
    } else {
        m->fire_since = 0;
    }
    static int debug = -1;
    if (debug < 0) debug = getenv("SFA_BOTS_DEBUG") != NULL;
    static uint32_t last_dbg[NPLAYERS];
    if (debug && now_ms - last_dbg[port] >= 2500) {
        last_dbg[port] = now_ms;
        printf("[bot %d] driving at (%.0f, %.0f, %.0f) -> player %d at %.0f (dy %.0f)%s, angle %.0f%s, stick %d,%d%s\n",
               port + 1, me->x, me->y, me->z, target + 1, dist, dy, clear ? "" : " going round", ang * 57.3f,
               now_ms < m->climb_until ? " unsticking" : "", out->stick_x, out->stick_y,
               out->buttons & 0x100 ? " firing" : "");
        fflush(stdout);
    }
    return 1;
}


/* Which ports are bots. On the character-select screen, Z on any controller (or the keyboard) puts a
 * bot in the next free slot: a port with no controller that isn't a bot yet. A bot joins, takes the
 * character the person who added it chooses (or a random one; see "Choosing a bot's character" below)
 * and gets ready. A bot added once the screen is up joins at once (only one there as it opens waits for
 * the fade-in). L takes the last one added out again (see "Taking a bot out" below). Bots stay for the
 * next matches; backing out of the character screen (to stage select) takes them all out, so the next
 * visit starts with only the bots added then. After picking, a bot presses only A (the stick would
 * change the handicap), and B only to leave. SFA_BOTS=<ports> (testing, e.g. "234") starts with those
 * ports as bots. */
static int g_bots = -1;                 /* bitmask of bot ports */
static uint32_t g_rand = 0x2545F491u;

static uint32_t bots_rand(void) {
    g_rand ^= g_rand << 13; g_rand ^= g_rand >> 17; g_rand ^= g_rand << 5;
    return g_rand;
}
static uint32_t g_join_session[NPLAYERS];
static int g_steps[NPLAYERS];           /* right-presses still to make: the random character */
/* A bot follows its slot's step on the screen: the screen object (fn_6_2BE4's argument) has a slot per
 * port at +0x2DC, 0x3C bytes each, whose first word is the step: 1 empty, 3 choosing a character (A
 * joins), 8 the handicap (A picks the character), 9 and 10 an animation, 11 ready (A takes the handicap
 * as it is); B goes back a step. +0x11 is the character. A bot presses a button once its slot has been
 * at a step for CS_SETTLE ms, and presses again if the step (or for left/right, the character) hasn't
 * changed CS_RETRY ms later: a press during a step's animation is lost. It used to count its own presses
 * and keep them 1.5 s apart, which made the handicap and ready steps lag, and a lost press could leave it
 * a step out. */
enum { CS_EMPTY = 1, CS_CHOOSING = 3, CS_HANDICAP = 8, CS_READY = 11 };
#define CS_SETTLE 150
#define CS_RETRY 600
static uint32_t cs_slot(int port) { return g_charsel_obj + 0x2DC + 0x3C * (uint32_t)port; }
static int cs_state(int port) {
    if (!ppc_is_ram(g_charsel_obj)) return -1;
    return (int)rd32(cs_slot(port));
}
static int g_step_char[NPLAYERS] = {-1, -1, -1, -1}; /* a left/right press waiting to show: the character before */
static int g_st[NPLAYERS];
static uint32_t g_st_since[NPLAYERS], g_btn_at[NPLAYERS], g_btn_until[NPLAYERS];
static uint16_t g_btn[NPLAYERS];
/* Choosing a bot's character. Z adds a bot and hands its character choice to the person who pressed
 * it: their stick or D-pad left/right step the bot's character, A picks it, Z again picks one at random
 * (so Z, Z gives a random bot), and 20 s without a choice picks at random too. After A they set its
 * handicap the same way: left/right change it, A (or Z, or 20 s) takes it. Meanwhile their own slot sees
 * none of it. A bot with a random character takes its handicap as it is. */
enum { CHOICE_RANDOM, CHOICE_MANUAL, CHOICE_PICKED };
static int g_choice[NPLAYERS];          /* how this bot's character is chosen */
static int g_moves[NPLAYERS];           /* steps left (-) or right (+) still to press for it */
static uint32_t g_picked_ms[NPLAYERS];
static int g_ctrl_bot = -1, g_ctrl_human = -1; /* the bot being chosen for, and by whom */
static int g_ctrl_handicap;             /* ...its handicap now (its character is picked) */
static int g_hcap_moves[NPLAYERS];      /* handicap presses left (-) or right (+) still to make */
static int g_hcap_ok[NPLAYERS];         /* its handicap is set: A takes it */
static uint32_t g_ctrl_since;
static int g_prev_dir[NPLAYERS];
static int g_hold_off[NPLAYERS]; /* choosing just ended: keep the player's input off until all is released */

/* random: Z, the 20 s, or the screen closing; else A (the character picked: on to its handicap) */
static void end_choice(int random, uint32_t now_ms) {
    int b = g_ctrl_bot;
    if (b < 0) return;
    if (g_ctrl_handicap) {
        printf("[bots] player %d's handicap: set\n", b + 1);
    } else if (random) {
        g_choice[b] = CHOICE_RANDOM;
        g_steps[b] = (int)(bots_rand() % 6);
        g_hcap_moves[b] = 0;
        printf("[bots] player %d's character: random\n", b + 1);
    } else {
        g_choice[b] = CHOICE_PICKED;
        g_picked_ms[b] = now_ms;
        g_ctrl_handicap = 1;
        g_ctrl_since = now_ms;
        printf("[bots] player %d's character: chosen; now its handicap\n", b + 1);
        fflush(stdout);
        return;
    }
    fflush(stdout);
    g_hcap_ok[b] = 1;
    g_ctrl_bot = g_ctrl_human = -1;
    g_ctrl_handicap = 0;
}
/* Taking a bot out. L takes out the bot being chosen for, else the last one added (the highest port).
 * Its slot stays filled when its controller just goes away, so the bot first backs out of it with B,
 * a step at a time (ready -> handicap -> character -> empty), following its slot's step. One B too
 * many backs the whole screen out to stage select, so it presses B only while its slot is at one of
 * those three steps. */
static int g_leaving;                   /* bot ports backing out of their slots */
static void leave_done(int p) {
    g_leaving &= ~(1 << p);
    g_bots &= ~(1 << p);
    printf("[bots] player %d has left\n", p + 1);
    fflush(stdout);
}
static void remove_bot(int p) {
    if (p == g_ctrl_bot) { g_ctrl_bot = g_ctrl_human = -1; g_ctrl_handicap = 0; }
    g_leaving |= 1 << p;
    printf("[bots] player %d is no longer a computer player: it leaves its slot\n", p + 1);
    fflush(stdout);
}
static uint32_t g_human_ms[NPLAYERS];   /* when a real controller last reported on each port */
static uint16_t g_human_buttons[NPLAYERS];

static int bot_mask(void) {
    if (g_bots < 0) {
        g_bots = 0;
        const char *e = getenv("SFA_BOTS");
        for (; e && *e; e++)
            if (*e >= '1' && *e <= '4') g_bots |= 1 << (*e - '1');
    }
    return g_bots;
}

/* Backing out of the character screen takes the bots out. The screen closes either way: after a
 * person's START (the match starts) or after their B (back to stage select). So when it has closed, the
 * last of those two pressed on it decides, if it came within 1.5 s of the close. */
static uint32_t g_charsel_last_b, g_charsel_last_start; /* ms of a person's last B / START on the screen */
static uint32_t g_closed_session;

static void check_backed_out(uint32_t now_ms) {
    if (!g_charsel_session || charsel_open() || g_closed_session == g_charsel_session) return;
    g_closed_session = g_charsel_session;
    int backed = g_charsel_last_b > g_charsel_last_start && now_ms - g_charsel_last_b < 1500 + 400;
    if (backed && g_bots > 0) {
        g_bots = 0;
        printf("[bots] left the character screen: computer players removed\n");
        fflush(stdout);
    }
}

int bots_active(int port) { return (bot_mask() >> port) & 1; }

/* After a match: the results screen (game state 25, module m3) and the END MENU that its START opens (retry,
 * select player, select stage, exit) take only the winner's controller, so when a bot won, a person had no
 * way out. So from the end of a match until the next character screen (or match), the bots press what a
 * person presses there: A, B, START, up and down. The other menus then read only the first controller
 * (m3:fn_7_9424 reads port 1's START, for one), so the copies make no difference there. */
#define MIRROR_BUTTONS (0x1000 | 0x100 | 0x200 | 0x8 | 0x4)
static int8_t g_human_stick_y[NPLAYERS];
static int g_after_match, g_was_match;
static uint32_t g_match_end_ms;
static void note_match(uint32_t now_ms) {
    if (g_game_state == 22) { g_was_match = 1; g_after_match = 0; }
    else if (g_was_match) { g_was_match = 0; g_after_match = 1; g_match_end_ms = now_ms; }
    if (charsel_open()) g_after_match = 0;
}

/* video.c: what a real controller (or the keyboard) on a port pressed this frame. While its player is
 * choosing a bot's character, the presses go to the bot instead and are cleared here. */
void bots_human_input(int port, PadState *in, uint32_t now_ms) {
    if (port < 0 || port >= NPLAYERS) return;
    uint16_t buttons = in->buttons;
    uint16_t pressed = buttons & ~g_human_buttons[port];
    g_human_buttons[port] = buttons;
    if (port == 0 && charsel_open() && getenv("SFA_BOTS_L_AT")) { /* (testing) L at these ms after the screen opens */
        static uint32_t done_session, done_mask;
        if (done_session != g_charsel_session) { done_session = g_charsel_session; done_mask = 0; }
        int at[4] = {0}, n = sscanf(getenv("SFA_BOTS_L_AT"), "%d,%d,%d,%d", &at[0], &at[1], &at[2], &at[3]);
        for (int i = 0; i < n; i++)
            if (!(done_mask >> i & 1) && charsel_age_ms() >= (uint32_t)at[i]) {
                done_mask |= 1u << i;
                pressed |= 0x40;
                printf("[bots] (test) L at %u ms\n", charsel_age_ms());
                fflush(stdout);
            }
    }
    note_match(now_ms);
    if (port == 0 && g_after_match && getenv("SFA_TEST_AFTER_MATCH")) {
        /* (testing) SFA_TEST_AFTER_MATCH=<ms>:<button hex>,...: port 1 presses these that long after a match */
        uint32_t t = now_ms - g_match_end_ms;
        for (const char *e = getenv("SFA_TEST_AFTER_MATCH"); e && *e;) {
            unsigned at = 0, b = 0;
            if (sscanf(e, "%u:%x", &at, &b) == 2 && t >= at && t < at + 120) {
                buttons |= (uint16_t)b;
                in->buttons |= (uint16_t)b;
                printf("[bots] (test) buttons %x %u ms after the match\n", b, t);
                fflush(stdout);
            }
            e = strchr(e, ',');
            if (e) e++;
        }
    }
    if (port == 0 && g_game_state == 22 && g_player_cams && getenv("SFA_TEST_IN_MATCH")) {
        /* (testing) SFA_TEST_IN_MATCH=<ms>:<button hex>[:<hold ms>],...: port 1 presses these that long after the
         * players' cameras start */
        static uint32_t since;
        static int was;
        if (!was) { was = 1; since = now_ms; }
        uint32_t t = now_ms - since;
        for (const char *e = getenv("SFA_TEST_IN_MATCH"); e && *e;) {
            unsigned at = 0, b = 0, hold = 120;
            if (sscanf(e, "%u:%x:%u", &at, &b, &hold) >= 2 && t >= at + 1500 && !g_rwatch_reset) g_rwatch_reset = 1;
            if (sscanf(e, "%u:%x:%u", &at, &b, &hold) >= 2 && t >= at && t < at + hold) {
                buttons |= (uint16_t)b;
                in->buttons |= (uint16_t)b;
                if (b & 0x40) in->trigger_l = 200;
                if (b & 0x20) in->trigger_r = 200;
            }
            e = strchr(e, ',');
            if (e) e++;
        }
    }
    g_human_stick_y[port] = in->stick_y;
    g_human_ms[port] = now_ms;
    g_human_buttons[port] = buttons;
    int dir = (buttons & 0x2) || in->stick_x > 60 ? 1 : (buttons & 0x1) || in->stick_x < -60 ? -1 : 0;
    int new_dir = dir != g_prev_dir[port] ? dir : 0;
    g_prev_dir[port] = dir;
    if (!charsel_open()) {
        if (g_ctrl_bot >= 0) end_choice(1, now_ms); /* the screen went: leave it to chance */
        if (port == 0) check_backed_out(now_ms);    /* port 1 always reports, every frame */
        return;
    }
    if (g_hold_off[port]) { /* the press that ended a choice (or added a bot) is still held */
        if (!buttons && !dir) g_hold_off[port] = 0;
        else {
            in->buttons = 0;
            in->stick_x = in->stick_y = in->substick_x = in->substick_y = 0;
            in->trigger_l = in->trigger_r = 0;
            return;
        }
    }
    if (g_ctrl_bot >= 0 && port == g_ctrl_human) { /* choosing a bot's character */
        int *moves = g_ctrl_handicap ? &g_hcap_moves[g_ctrl_bot] : &g_moves[g_ctrl_bot];
        if (new_dir && *moves * new_dir < 8) *moves += new_dir;
        if (pressed & 0x40) remove_bot(g_ctrl_bot);                      /* L: not this bot after all */
        else if (pressed & 0x100) end_choice(0, now_ms);                 /* A: this one */
        else if (pressed & 0x10) end_choice(1, now_ms);                  /* Z: a random one */
        else if (now_ms - g_ctrl_since > 20000) end_choice(1, now_ms);   /* nothing chosen */
        if (g_ctrl_bot < 0) g_hold_off[port] = 1; /* chosen: the rest of this press stays off too */
        in->buttons = 0; /* none of it reaches the player's own slot */
        in->stick_x = in->stick_y = in->substick_x = in->substick_y = 0;
        in->trigger_l = in->trigger_r = 0;
        return;
    }
    if (pressed & 0x200) g_charsel_last_b = now_ms;
    if (pressed & 0x1000) g_charsel_last_start = now_ms;
    int mask = bot_mask();
    if ((pressed & 0x40) && (mask & ~g_leaving)) { /* L takes the last bot out */
        int p = NPLAYERS - 1;
        while (!((mask & ~g_leaving) >> p & 1)) p--;
        remove_bot(p);
        g_hold_off[port] = 1;
        in->buttons = 0;
        in->trigger_l = 0;
        return;
    }
    if (!(pressed & 0x10) || g_ctrl_bot >= 0) return; /* Z adds a bot (one being chosen at a time) */
    g_rand ^= now_ms * 2654435761u;
    for (int p = 1; p < NPLAYERS; p++) {
        int has_controller = g_human_ms[p] && now_ms - g_human_ms[p] < 1000;
        if (has_controller || (mask >> p & 1)) continue;
        g_bots |= 1 << p; /* a new bot in the first free slot */
        g_join_session[p] = 0;
        g_choice[p] = CHOICE_MANUAL;
        g_moves[p] = 0;
        g_hcap_moves[p] = g_hcap_ok[p] = 0;
        g_ctrl_handicap = 0;
        g_ctrl_bot = p;
        g_ctrl_human = port;
        g_ctrl_since = now_ms;
        g_hold_off[port] = 1; /* the Z itself doesn't reach the game */
        in->buttons = 0;
        printf("[bots] player %d is now a computer player; player %d chooses its character\n", p + 1, port + 1);
        fflush(stdout);
        return;
    }
}

/* Fill a bot port's controller for this frame; returns 0 when there's no match to play. */
int bots_pad(int port, PadState *out, uint32_t now_ms) {
    if (!bots_active(port)) return 0;
    if (g_game_state != 22) {
        g_match_ports = g_player_cams = 0;
        /* menus: a connected controller that presses nothing, except on the character-select screen.
         * There, each time the screen opens: A to join, the stick right a random number of times
         * (a random character), then A now and then to pick it and get ready */
        memset(out, 0, sizeof *out);
        out->connected = 1;
        note_match(now_ms);
        if (!charsel_open()) {
            if (g_leaving >> port & 1) leave_done(port);
            for (int p = 0; g_after_match && p < NPLAYERS; p++) /* a person's presses (see "After a match") */
                if (!(bot_mask() >> p & 1) && g_human_ms[p] && now_ms - g_human_ms[p] < 1000) {
                    out->buttons |= g_human_buttons[p] & MIRROR_BUTTONS;
                    if (g_human_stick_y[p] > 60 || g_human_stick_y[p] < -60) out->stick_y = g_human_stick_y[p];
                }
            return (g_bots >> port) & 1;
        }
        if (g_join_session[port] != g_charsel_session) {
            g_join_session[port] = g_charsel_session;
            g_steps[port] = (int)(bots_rand() % 6);
            if (getenv("SFA_BOTS_STEPS")) g_steps[port] = atoi(getenv("SFA_BOTS_STEPS")); /* (testing) */
            if (g_choice[port] == CHOICE_MANUAL && g_ctrl_bot != port) g_choice[port] = CHOICE_RANDOM;
            g_st[port] = -2;
            g_btn_at[port] = g_btn_until[port] = 0;
            g_step_char[port] = -1;
            if (g_ctrl_bot != port) { g_hcap_ok[port] = 1; g_hcap_moves[port] = 0; } /* (a later visit: as it is) */
        }
        int st = cs_state(port);
        if (st != g_st[port]) {
            if (getenv("SFA_BOTS_DEBUG")) {
                printf("[bots] player %d's slot: step %d -> %d\n", port + 1, g_st[port], st);
                fflush(stdout);
            }
            g_st[port] = st;
            g_st_since[port] = now_ms;
        }
        if (now_ms < g_btn_until[port]) { /* a press in progress */
            out->buttons |= g_btn[port];
            if (g_btn[port] & 0x3) out->stick_x = (int8_t)(g_btn[port] & 0x2 ? 100 : -100);
            return 1;
        }
        /* settled at this step, and no press made at it yet (or one CS_RETRY ago that it ignored) */
        int can = now_ms - g_st_since[port] >= CS_SETTLE &&
                  (g_btn_at[port] < g_st_since[port] || now_ms - g_btn_at[port] >= CS_RETRY);
        uint16_t press = 0;
        if (g_leaving >> port & 1) { /* taken out: back out of the slot, one B a step, then gone */
            if (st == CS_EMPTY) { leave_done(port); return 0; }
            if (can && (st == CS_CHOOSING || st == CS_HANDICAP || st == CS_READY)) press = 0x200;
        } else if (st == CS_EMPTY) {
            if (can) press = 0x100; /* join */
            g_step_char[port] = -1;
        } else if (st == CS_HANDICAP && now_ms - g_st_since[port] >= CS_SETTLE) {
            g_step_char[port] = -1;
            if (g_hcap_moves[port] && now_ms - g_btn_at[port] >= 250) { /* the person changing it */
                int dir = g_hcap_moves[port] > 0 ? 1 : -1;
                g_hcap_moves[port] -= dir;
                g_btn[port] = dir > 0 ? 0x2 : 0x1;
                g_btn_at[port] = now_ms;
                g_btn_until[port] = now_ms + 70;
                out->buttons |= g_btn[port];
                out->stick_x = (int8_t)(dir * 100);
                return 1;
            }
            if (g_hcap_ok[port] && !g_hcap_moves[port] && now_ms - g_btn_at[port] >= 200 &&
                (g_btn_at[port] < g_st_since[port] || (g_btn[port] & 0x3) || now_ms - g_btn_at[port] >= CS_RETRY))
                press = 0x100; /* take it */
        } else if (st == CS_CHOOSING && now_ms - g_st_since[port] >= CS_SETTLE) {
            int *left = g_choice[port] == CHOICE_RANDOM ? &g_steps[port] : &g_moves[port];
            int ch = rd8(cs_slot(port) + 0x11);
            if (g_step_char[port] >= 0 && ch != g_step_char[port]) { /* the last step showed */
                *left -= *left > 0 ? 1 : *left < 0 ? -1 : 0;
                g_step_char[port] = -1;
            }
            if (*left && (g_step_char[port] < 0 || now_ms - g_btn_at[port] >= CS_RETRY)) { /* the next character */
                int dir = *left > 0 ? 1 : -1;
                g_step_char[port] = ch;
                g_btn[port] = dir > 0 ? 0x2 : 0x1;
                g_btn_at[port] = now_ms;
                g_btn_until[port] = now_ms + 70;
                out->buttons |= g_btn[port];
                out->stick_x = (int8_t)(dir * 100);
                return 1;
            }
            int chosen = g_choice[port] == CHOICE_RANDOM ||
                         (g_choice[port] == CHOICE_PICKED && now_ms - g_picked_ms[port] >= 100);
            if (chosen && !*left && g_step_char[port] < 0 && now_ms - g_btn_at[port] >= 150 &&
                (g_btn_at[port] < g_st_since[port] || (g_btn[port] & 0x3) || now_ms - g_btn_at[port] >= CS_RETRY))
                press = 0x100; /* pick it */
        }
        if (press) {
            g_btn[port] = press;
            g_btn_at[port] = now_ms;
            g_btn_until[port] = now_ms + 100;
            out->buttons |= press;
        }
        return 1;
    }
    if (!(bot_mask() >> port & 1)) return 0;
    Pose me, other;
    BotMind *m = &g_mind[port];
    memset(out, 0, sizeof *out);
    out->connected = 1;
    if (getenv("SFA_BOTS_IDLE")) return 1; /* (testing) in a match, bots press nothing */
    if (!pose(port, &me)) { /* no player object: defeated, waiting to come back -> press A */
        if (m->alive) { /* it just died: if it was falling, remember where it went over the edge */
            m->alive = 0;
            if (m->hist[0][1] - m->hist[3][1] > 8.0f) haz_add(m->hist[0][0], m->hist[0][1], m->hist[0][2]);
            if (getenv("SFA_BOTS_DEBUG")) {
                printf("[bot %d] out: health was %d, dropped %.0f in its last second, at (%.0f, %.0f, %.0f)%s\n", port + 1,
                       m->last_hp, m->hist[0][1] - m->hist[3][1], m->hist[3][0], m->hist[3][1], m->hist[3][2],
                       m->last_hp > 0 ? " -- FELL" : "");
                fflush(stdout);
            }
        }
        m->veh_goal = 0;
        m->item_goal = 0;
        m->charge_from = 0;
        m->given = 0;
        if (now_ms % 600 < 150) out->buttons |= 0x100;
        return 1;
    }
    if (!me.veh) m->last_hp = (int16_t)rd16(g_obj[port] + 0xDE);
    if (!m->rng) m->rng = 0x9E3779B9u * (uint32_t)(port + 1) ^ now_ms;
    if (!m->alive) { /* (back) in the game: start its history afresh */
        m->alive = 1;
        m->alive_since = now_ms;
        for (int k = 0; k < 4; k++) { m->hist[k][0] = me.x; m->hist[k][1] = me.y; m->hist[k][2] = me.z; }
        /* a third of the time it likes the Arwing, a third the Landmaster, a third neither */
        static const int pick[3] = {-1, VEH_ARWING, VEH_LANDMASTER};
        m->likes = pick[next_rand(m) % 3];
        if (getenv("SFA_BOTS_FLY")) m->likes = VEH_ARWING;
        if (getenv("SFA_BOTS_DRIVE")) m->likes = VEH_LANDMASTER;
    }
    if (m->given && !me.veh && getenv("SFA_BOTS_CYCLE")) { /* (testing) through every weapon carried, 2 s each, a shot with each */
        wr16(g_obj[port] + 0xDE, 480); /* (its own shots hurt it) */
        uint32_t t = g_frame % 120;
        static int last = -1;
        int w = rd8(g_obj[port] + 0x200);
        if (w != last) { printf("[bot %d] frame %u: weapon %d in hand\n", port + 1, g_frame, last = w); fflush(stdout); }
        if (t < 6) out->buttons |= 0x8;
        else if (t >= 60 && t < 70) out->buttons |= 0x100;
        return 1;
    }
    if (!m->given && !me.veh && getenv("SFA_BOTS_GIVE")) { /* (testing) SFA_BOTS_GIVE=<weapon>:<ammo>,... */
        m->given = 1;
        for (const char *e = getenv("SFA_BOTS_GIVE"); e && *e;) {
            int w = 0, a = 0;
            if (sscanf(e, "%d:%d", &w, &a) == 2 && w > 0 && w < 18) wr16(g_obj[port] + 0x21A + 2 * (uint32_t)w, (uint16_t)a);
            e = strchr(e, ',');
            if (e) e++;
        }
    }

    /* target: the nearest other player (wherever they are: on foot or aboard a vehicle) */
    int target = -1;
    float best = 1e30f, tx = 0, tz = 0, ty = 0;
    float route = -1.0f; /* on foot: the walking distance to the target over the learned map (-1: unknown) */
    int ground = !me.veh || me.kind == VEH_LANDMASTER; /* on foot or driving: the learned map helps */
    int my_node = ground ? nav_nearest(me.x, me.y, me.z) : -1;
    for (int pass = 0; pass < 2 && target < 0; pass++) /* second pass: everyone is ignored, take any */
        for (int p = 0; p < NPLAYERS; p++) {
            if (p == port || !pose(p, &other) || (pass == 0 && now_ms < m->ignore_until[p])) continue;
            if (pass == 0 && me.kind == VEH_LANDMASTER && other.kind == VEH_ARWING) continue;
            float hy = ground ? 3.0f : 1.0f; /* on the ground, height counts extra: another floor is far */
            float dx = other.x - me.x, dy = (other.y - me.y) * hy, dz = other.z - me.z;
            float d = sqrtf(dx * dx + dy * dy + dz * dz), r = -1.0f;
            if (my_node >= 0 && !other.veh) { /* how far it really is to walk there, if the map knows */
                if (nav_route(my_node, nav_nearest(other.x, other.y, other.z), &r) >= 0) { if (r > d) d = r; }
                else {
                    r = -1.0f;
                    if (fabsf(other.y - me.y) > 6.0f) d *= 3.0f; /* another floor, no known way up: last */
                }
            }
            if (d * d < best) { best = d * d; target = p; tx = other.x; ty = other.y; tz = other.z; route = r; }
        }
    if (me.veh) {
        if (me.kind != VEH_ARWING && me.kind != VEH_LANDMASTER) { /* (not one bots can use) get out */
            if (now_ms % 2000 < 150) out->buttons |= 0x10;
            return 1;
        }
        if (target < 0) return 1;
        /* a chase that isn't closing in (the Arwings fly at one speed: someone flying away stays as far):
         * no nearer after 5 s while over 120 away -> leave them for 8 s and take someone else */
        float d = sqrtf(best);
        if (target != m->chase_target || d < 120.0f || d < m->chase_dist - 15.0f) {
            m->chase_target = target; m->chase_dist = d; m->chase_since = now_ms;
        } else if (now_ms - m->chase_since > 5000) {
            m->ignore_until[target] = now_ms + 8000;
            m->chase_since = now_ms;
        }
        if (me.kind == VEH_LANDMASTER) {
            /* in the open (the way there about as long as the straight line): straight at them, else
             * along the learned map */
            float gx = tx, gz = tz, straight = sqrtf(best);
            int clear = route < 0.0f ? fabsf(ty - me.y) < 6.0f : route < straight * 1.4f + 10.0f;
            if (!clear) {
                int wp = nav_next(my_node, nav_nearest(tx, ty, tz));
                if (wp >= 0) { gx = g_nav[wp].x; gz = g_nav[wp].z; }
            }
            return drive(port, &me, target, tx, ty, tz, gx, gz, clear, out, now_ms);
        }
        return fly(port, &me, tx, ty, tz, out, now_ms);
    }

    /* a vehicle: a bot that likes one goes for a free one nearby, just after it appears or when nobody is
     * close (the other kind when the map has none of the one it likes) */
    int want = m->likes;
    if (want >= 0 && !veh_on_map(want)) want = want == VEH_ARWING ? VEH_LANDMASTER : VEH_ARWING;
    if (m->veh_goal && (veh_kind(m->veh_goal) != want || veh_taken(m->veh_goal) ||
                        now_ms - m->veh_goal_since > 15000)) {
        if (now_ms - m->veh_goal_since > 15000) { /* couldn't get there: not for a while */
            m->veh_skip = m->veh_goal;
            m->veh_pause_until = now_ms + 30000;
        }
        m->veh_goal = 0;
    }
    if (!m->veh_goal && m->likes >= 0 && getenv("SFA_BOTS_WARP")) { /* (testing) at once, wherever it is */
        for (int i = 0; i < g_nveh; i++)
            if (g_veh[i].kind == want && g_frame - g_veh[i].frame <= 30 && !veh_taken(g_veh[i].obj)) m->veh_goal = g_veh[i].obj;
        m->veh_goal_since = now_ms;
    }
    if (!m->veh_goal && m->likes >= 0 && now_ms >= m->veh_pause_until && !getenv("SFA_BOTS_NO_VEHICLES") && (target < 0 || best > 45.0f * 45.0f || now_ms - m->alive_since < 10000)) {
        float vbest = 140.0f * 140.0f;
        for (int i = 0; i < g_nveh; i++) {
            uint32_t v = g_veh[i].obj;
            if (g_veh[i].kind != want || g_frame - g_veh[i].frame > 30 || v == m->veh_skip || veh_taken(v))
                continue;
            int claimed = 0; /* another bot is on its way to it */
            for (int p = 0; p < NPLAYERS; p++) if (p != port && g_mind[p].veh_goal == v) claimed = 1;
            float vx = rdf(v + 0x70) - me.x, vy = (rdf(v + 0x74) - me.y) * 3.0f, vz = rdf(v + 0x78) - me.z;
            float d = vx * vx + vy * vy + vz * vz;
            if (!claimed && d < vbest) { vbest = d; m->veh_goal = v; }
        }
        if (m->veh_goal) m->veh_goal_since = now_ms;
    }
    /* an item: one it wants within 120 (health first when hurt), when nobody is near or the item is nearer
     * than whoever is (the way there over the learned map); it gives up on one after 12 s */
    Item items[48];
    int nitems = items_now(items, 48), fetch = 0;
    if (m->item_goal) {
        int still = 0;
        for (int i = 0; i < nitems; i++) if (items[i].obj == m->item_goal && items[i].id == m->item_id) still = 1;
        if (!still && getenv("SFA_BOTS_DEBUG")) {
            float d = hypotf(m->item_x - me.x, m->item_z - me.z);
            printf("[bot %d] item kind %d %s (%.0f away)\n", port + 1, m->item_kind, d < 6.0f ? "taken" : "gone", d);
            fflush(stdout);
        }
        if (!still || m->veh_goal) m->item_goal = 0;
        else if (now_ms - m->item_since > 12000) {
            m->item_skip[now_ms / 7 % 4] = m->item_goal; m->item_skip_until[now_ms / 7 % 4] = now_ms + 30000;
            m->item_goal = 0;
        }
    }
    static int no_items = -1;
    if (no_items < 0) no_items = getenv("SFA_BOTS_NO_ITEMS") != NULL;
    if (!m->veh_goal && !no_items && (!m->item_goal || now_ms - m->item_since > 1000)) {
        float ibest = 1e30f; uint32_t pick = 0, pick_id = 0;
        float enemy = target >= 0 ? sqrtf(best) : 1e9f;
        for (int i = 0; i < nitems; i++) {
            Item *it = &items[i];
            int skip = 0;
            for (int k = 0; k < 4; k++) if (m->item_skip[k] == it->obj && now_ms < m->item_skip_until[k]) skip = 1;
            int worth = item_worth(g_obj[port], it->kind);
            if (skip || !worth) continue;
            int claimed = 0; /* another bot is on its way to it (and nearer) */
            for (int p = 0; p < NPLAYERS; p++) if (p != port && g_mind[p].item_goal == it->obj) claimed = 1;
            float dx = it->x - me.x, dy = (it->y - me.y) * 3.0f, dz = it->z - me.z, d = sqrtf(dx * dx + dy * dy + dz * dz);
            if (my_node >= 0) {
                float r;
                if (nav_route(my_node, nav_near(it->x, it->y, it->z, 20.0f), &r) >= 0 && r > d) d = r;
            }
            if (claimed || d > 120.0f) continue;
            /* worth 5 (health when hurt) always; else only when the nearest player is further than 45, or
             * further than the item and it's close */
            if (worth < 5 && enemy < 45.0f && !(d < 25.0f && d < enemy)) continue;
            float score = d / (float)worth;
            if (score < ibest) { ibest = score; pick = it->obj; pick_id = it->id; }
        }
        if (pick && pick != m->item_goal) { m->item_goal = pick; m->item_id = pick_id; m->item_since = now_ms; }
        for (int i = 0; i < nitems; i++)
            if (items[i].obj == m->item_goal) { m->item_kind = items[i].kind; m->item_x = items[i].x; m->item_z = items[i].z; }
        else if (!pick) m->item_goal = 0;
    }
    int boarding = 0, press_z = 0;
    if (m->item_goal && !m->veh_goal) {
        for (int i = 0; i < nitems; i++)
            if (items[i].obj == m->item_goal) { tx = items[i].x; ty = items[i].y; tz = items[i].z; }
        boarding = fetch = 1;
        if (target < 0) target = port; /* (only used as an index below) */
    }
    if (m->veh_goal) {
        float vx = rdf(m->veh_goal + 0x70), vy = rdf(m->veh_goal + 0x74), vz = rdf(m->veh_goal + 0x78);
        float d = sqrtf((vx - me.x) * (vx - me.x) + (vy - me.y) * (vy - me.y) + (vz - me.z) * (vz - me.z));
        if (d > 17.0f && getenv("SFA_BOTS_WARP")) { /* (testing) right next to it at once */
            /* (a side a second: one may be blocked) */
            float side = (g_frame / 60 & 1) ? 1.0f : -1.0f;
            uint32_t row = m->veh_goal + ((g_frame / 120 & 1) ? 0x40 : 0x60); /* its left, or forward */
            d = veh_kind(m->veh_goal) == VEH_LANDMASTER ? 15.0f : 5.0f;
            float to[3] = {vx + side * d * rdf(row), vy, vz + side * d * rdf(row + 8)};
            for (uint32_t i = 0, w; i < 3; i++) {
                memcpy(&w, &to[i], 4);
                wr32(g_obj[port] + 0x70 + 4 * i, w);
                wr32(g_obj[port] + 0x80 + 4 * i, w);
            }
        }
        if (veh_kind(m->veh_goal) == VEH_LANDMASTER) {
            /* the Landmaster's hull keeps a player about 13 off its middle: press Z from 18, still walking
             * up to it */
            press_z = d < 18.0f;
        } else if (d < 7.0f) { /* there: Z gets in */
            if (now_ms % 600 < 150) out->buttons |= 0x10;
            return 1;
        }
        boarding = 1;
        tx = vx; ty = vy; tz = vz;
        if (target < 0) target = port; /* (only used as an index below) */
    }
    if (target < 0) return 1;

    float dx = tx - me.x, dz = tz - me.z, dist = sqrtf(dx * dx + dz * dz);
    float flen = sqrtf(me.fx * me.fx + me.fz * me.fz);
    if (flen < 1e-3f || dist < 1e-3f) return 1;
    /* angle from facing to the target: positive = counter-clockwise (x towards z) = stick right */
    float cross = (me.fx * dz - me.fz * dx) / (flen * dist), dot = (me.fx * dx + me.fz * dz) / (flen * dist);
    float ang = atan2f(cross, dot);
    float deg = fabsf(ang) * 57.3f;

    /* progress check every 250 ms: hardly moving while trying to walk means something is in the way */
    if (now_ms - m->last_check >= 250) {
        memmove(m->hist[0], m->hist[1], sizeof m->hist[0] * 3);
        m->hist[3][0] = me.x; m->hist[3][1] = me.y; m->hist[3][2] = me.z;
        if (hypotf(me.x - m->last_x, me.z - m->last_z) > 1.0f) m->still_since = m->idle_since = now_ms;
        m->last_x = me.x;
        m->last_z = me.z;
        m->last_check = now_ms;
    }

    float steer = ang; /* where to turn: the target, a waypoint on the way to it, or the wander heading */
    float dy = ty - me.y;
    /* in the open: the way there is about as long as the straight line (a way much longer means
     * something is in between: a wall, a floor) */
    int clear = boarding || (route < 0.0f ? fabsf(dy) < 4.0f : route < sqrtf(dist * dist + dy * dy) * 1.4f + 10.0f);
    int walk = deg < 50 && (dist > 18 || fabsf(dy) > 4 || boarding || !clear);
    if (!m->idle_since || (clear && !boarding && deg < 15 && dist < 170)) m->idle_since = now_ms; /* (busy shooting) */
    if (now_ms - m->idle_since > 3000 && now_ms >= m->wander_until) {
        /* standing still for 3 s (shooting at a wall, below a ledge...): leave that target for a while */
        if (fetch) {
            m->item_skip[now_ms / 7 % 4] = m->item_goal; m->item_skip_until[now_ms / 7 % 4] = now_ms + 30000;
            m->item_goal = 0;
        } else if (boarding) { m->veh_skip = m->veh_goal; m->veh_goal = 0; m->veh_pause_until = now_ms + 12000; }
        else m->ignore_until[target] = now_ms + 6000;
        float h = atan2f(me.fz, me.fx) + 1.57f + (float)(next_rand(m) % 1000) / 1000.0f * 3.14f;
        m->wander_x = cosf(h);
        m->wander_z = sinf(h);
        m->wander_until = now_ms + 2500;
        m->idle_since = now_ms;
    }
    if (dist > 30 || fabsf(dy) > 4 || !clear) { /* not right there: follow the learned map if it knows a way */
        /* (a vehicle may stand where nobody has walked yet: the way to the nearest place known) */
        int goal = boarding ? nav_near(tx, ty, tz, 40.0f) : nav_nearest(tx, ty, tz);
        int wp = nav_next(nav_nearest(me.x, me.y, me.z), goal);
        if (wp >= 0) {
            float wx = g_nav[wp].x - me.x, wz = g_nav[wp].z - me.z, wd = sqrtf(wx * wx + wz * wz);
            if (wd > 1.0f) {
                steer = atan2f((me.fx * wz - me.fz * wx) / (flen * wd), (me.fx * wx + me.fz * wz) / (flen * wd));
                walk = fabsf(steer) < 0.9f;
            }
        }
    }
    if (now_ms < m->wander_until) {
        float wx = m->wander_x, wz = m->wander_z;
        steer = atan2f((me.fx * wz - me.fz * wx) / flen, (me.fx * wx + me.fz * wz) / flen);
        walk = fabsf(steer) < 0.9f;
    }
    if (walk && haz_near(me.x + me.fx / flen * 8.0f, me.y, me.z + me.fz / flen * 8.0f, 7.0f)) {
        /* a known drop ahead: turn back instead */
        float h = atan2f(me.fz, me.fx) + 3.14f + ((float)(next_rand(m) % 1000) / 1000.0f - 0.5f) * 1.5f;
        m->wander_x = cosf(h);
        m->wander_z = sinf(h);
        m->wander_until = now_ms + 1500;
        walk = 0;
    }
    if (walk) {
        out->stick_y = 100;
        if (now_ms - m->still_since > 1000) { /* walked into something: head off somewhere else */
            float h = atan2f(me.fz, me.fx) + 1.57f + (float)(next_rand(m) % 1000) / 1000.0f * 3.14f;
            m->wander_x = cosf(h);
            m->wander_z = sinf(h);
            m->wander_until = now_ms + 2000 + next_rand(m) % 1500;
            m->still_since = now_ms;
        }
    } else {
        m->still_since = now_ms;
    }
    int turn = (int)(steer * 120.0f); /* full deflection beyond ~48 degrees */
    out->stick_x = (int8_t)(turn > 100 ? 100 : turn < -100 ? -100 : turn);
    /* stuck: turning hard for 1.5 s without the facing changing, or walking for 2.5 s without getting
     * anywhere (wandering off included): back off and jump for 0.7 s */
    if (abs(out->stick_x) < 60 || fabsf(me.fx * m->turn_fz - me.fz * m->turn_fx) / flen > 0.2f) {
        m->turn_since = now_ms; m->turn_fx = me.fx / flen; m->turn_fz = me.fz / flen;
    }
    if (now_ms >= m->unstick_until + 2000 && (now_ms - m->turn_since > 1500 || (walk && now_ms - m->still_since > 2500))) {
        m->unstick_until = now_ms + 700;
        m->turn_since = now_ms;
        m->still_since = now_ms;
    }
    if (now_ms < m->unstick_until) {
        out->stick_y = -100;
        out->stick_x = (int8_t)((m->rng >> 9 & 1) ? 60 : -60);
        if (now_ms + 450 > m->unstick_until) out->buttons |= 0x200; /* B: jump */
    }
    if (press_z) {
        if (now_ms % 600 < 150) out->buttons |= 0x10;
        m->still_since = m->idle_since = now_ms; /* (pressed against the hull: not stuck) */
    }
    /* Dodging: in a fight (someone on foot within 130, lined up), a bot that was hit in the last 1.5 s jumps
     * (B) now and then, 0.6-1.6 s apart, still facing its target and firing. (Strafing with L was tried
     * first: shots fired around it hardly ever hit, 2 damage a second of firing against 23 for bots that
     * didn't, and the strafing bots were hit more, not less.) Jumping in place can't take it over an edge. */
    /* (testing) SFA_BOTS_NO_DODGE=1: no dodging; =<ports>, e.g. 34: not those players */
    const char *nd = getenv("SFA_BOTS_NO_DODGE");
    int no_dodge = nd && (!strcmp(nd, "1") || strchr(nd, '1' + port));
    {
        int hp_now = (int16_t)rd16(g_obj[port] + 0xDE);
        if (m->dodge_hp && hp_now < m->dodge_hp) m->hit_at = now_ms;
        m->dodge_hp = hp_now;
    }
    if (!no_dodge && !boarding && clear && target != port && other_hp(target) > 0 && dist < 130.0f && deg < 20.0f &&
        m->hit_at && now_ms - m->hit_at < 1500 && now_ms >= m->unstick_until) {
        if (now_ms >= m->dodge_until) m->dodge_until = now_ms + 600 + next_rand(m) % 1000;
        if (m->dodge_until - now_ms < 120) out->buttons |= 0x200;
    }
    if (!boarding && clear) {
        foot_attack(m, g_obj[port], deg, dist, dy, out, now_ms);
        { /* (debug) efficiency per weapon */
            int w = rd8(g_obj[port] + 0x200) % 18, thp = other_hp(target);
            uint32_t dt = now_ms - g_eff_last_ms[port];
            if ((out->buttons & 0x100) && dt < 200 && thp >= 0) {
                g_eff_ms[w] += dt; g_effp_ms[port] += dt;
                if (thp < g_eff_last_hp[port][target]) {
                    g_eff_dmg[w] += (uint32_t)(g_eff_last_hp[port][target] - thp);
                    g_effp_dmg[port] += (uint32_t)(g_eff_last_hp[port][target] - thp);
                }
            }
            g_eff_last_hp[port][target] = thp; g_eff_last_ms[port] = now_ms;
        }
        /* shots that don't land: firing at someone for 2.5 s without their health (+0xDE: 480 when full,
         * a blaster shot takes 60) going down means something is in the way: leave them for a while */
        int hp = other_hp(target);
        if (out->buttons & 0x100) m->last_fire = now_ms;
        if (now_ms - m->last_fire < 400) {
            if (!m->fire_since || m->fire_target != target || hp < 0) {
                m->fire_since = now_ms; m->fire_target = target; m->fire_hp = hp;
            } else if (now_ms - m->fire_since > 2500) {
                if (hp >= m->fire_hp) {
                    m->ignore_until[target] = now_ms + 5000;
                    m->idle_since = now_ms - 3000; /* and move on from here */
                }
                m->fire_since = now_ms; m->fire_hp = hp;
            }
        } else {
            m->fire_since = 0;
        }
    }
    static int debug = -1; /* SFA_BOTS_DEBUG=1: each bot's view every 5 s */
    if (debug < 0) debug = getenv("SFA_BOTS_DEBUG") != NULL;
    static uint32_t last_dbg[NPLAYERS];
    if (debug && now_ms - last_dbg[port] >= 5000) {
        last_dbg[port] = now_ms;
        printf("[bot %d] at (%.0f, %.0f, %.0f) facing (%.2f, %.2f) -> %s %d at %.0f (dy %.0f), angle %.0f, %s%s, "
               "stick %d,%d\n", port + 1, me.x, me.y, me.z, me.fx, me.fz, fetch ? "item for" : boarding ? "vehicle for" : "player",
               boarding ? port + 1 : target + 1, dist, dy, ang * 57.3f,
               now_ms < m->wander_until ? "wandering" : clear ? "chasing" : "going round", walk ? " walking" : "", out->stick_x, out->stick_y);
        printf("[bot %d]   weapon %d (ammo %d), health %d%s\n", port + 1, rd8(g_obj[port] + 0x200),
               weapon_ammo(g_obj[port], rd8(g_obj[port] + 0x200)), (int16_t)rd16(g_obj[port] + 0xDE),
               fetch ? "" : "");
        fflush(stdout);
    }
    return 1;
}
