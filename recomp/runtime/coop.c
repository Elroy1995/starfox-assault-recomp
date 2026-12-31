/* coop.c - story co-op (test build): a second player, on controller 2, in the story's on-foot parts, with the
 * screen split in two. On with the start screen's "Story co-op: 2 players" (launcher.cfg coop=1) or SFA_COOP=1.
 *
 * Players are created by fn_800796A4(parent, port, character, pos, rot, vehicle): VS mode (m0) calls it once
 * per port, the story's on-foot modules (m8, m9) once, for port 0 (parent = game info +0x17C, character = game
 * info +0x143, pos/rot = 0x802A2B50, vehicle from fn_80050F24). Here, when the story creates player 1, player 2 is
 * created right after it on port 1, a little to the side, with no vehicle. Flight and other parts stay one player.
 * Testing: SFA_COOP_DUMP=1 logs, SFA_COOP_KILL1_AT / KILL2_AT=<updates> knock a player out, SFA_COOP_COUNT /
 * CAMFLAGS / CAM=0 leave out a part, SFA_COOP_CHAR=<0-3> (hle.c) skips player 2's picker. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include "runtime.h"
#include "gx.h"

uint32_t g_coop_p2; /* player 2's object, 0 when there is none */
static int g_coop_cams; /* this part's cameras include player 2's (rt_hook_8003E968) */
static int g_coop_regroup; /* a new part of the mission: player 2 and camera 2 to join player 1 first */
static int g_cam_watch; /* (SFA_COOP_DUMP) frames left to log camera 2 */
static int g_camdiff_in; /* (SFA_COOP_CAMDIFF) updates until the two cameras are compared */
static void coop_camdiff(void) {
    uint32_t c1 = rd32(0x802B2B00u), c2 = rd32(0x802B2B04u);
    for (uint32_t o = 0; c1 && c2 && o < 0x300; o += 4)
        if (rd32(c1 + o) != rd32(c2 + o)) printf("[coop]   camdiff +%03X: %08X %08X\n", o, rd32(c1 + o), rd32(c2 + o));
    fflush(stdout);
}
static int g_coop_made; /* player 2 was made for this part's cameras */
static uint32_t g_upd_calls, g_p2_stamp; /* players' updates so far; the count at player 2's last */
static uint32_t g_coop_wing2; /* a flight part: player 2's Arwing (else 0) */


static float rdf(uint32_t a) { uint32_t v = rd32(a); float f; memcpy(&f, &v, 4); return f; }

static int g_coop_m3; /* this stage is Mission 3's (stage table +0 == 2) */

/* (Testing only, SFA_COOP_M3=1: Mission 3 is on rails and stays one player otherwise.) There game info +0x14A
 * bit 4 makes the ordinary players' update (fn_8007871C), late update (fn_80078594) and draw (fn_80077F1C) return
 * at once: the players there are stand-ins, and the mission's own camera object (fn_800AC854, at 0x80386070)
 * carries player 1 along. For player 2's own calls the bits are off, so it walks as in Mission 2. */
static int coop_m3_call(Ctx *c, uint32_t fn) {
    static int inside;
    uint32_t gi = 0x802A2B60u;
    if (inside || !g_coop_m3 || !g_coop_p2 || c->r[3] != g_coop_p2 || !(rd16(gi + 0x14A) & 4)) return 0;
    /* Mission 3 sets 0x07FC there (Mission 2: 0): bit 4 stops the update and draw, bit 0x20 zeroes the controls
     * (fn_8007FE88, before it reads the pad), and the rest switch off other parts of the ordinary player; all
     * of them are off for player 2's own calls, so it plays as in Mission 2 */
    uint32_t lr = c->lr;
    uint16_t flags = rd16(gi + 0x14A), mask = 0x07FCu;
    wr16(gi + 0x14A, (uint16_t)(flags & ~mask));
    inside = 1;
    rt_call(c, fn);
    inside = 0;
    wr16(gi + 0x14A, (uint16_t)((rd16(gi + 0x14A) & ~mask) | (flags & mask)));
    c->lr = lr;
    return 1;
}
int rt_skip_8007871C(Ctx *c) { return coop_m3_call(c, 0x8007871Cu); }
int rt_skip_80078594(Ctx *c) { return coop_m3_call(c, 0x80078594u); }
int rt_skip_80077F1C(Ctx *c) { return coop_m3_call(c, 0x80077F1Cu); }

/* the screen layout: game info's ports, player count and index, and each camera's target and current rectangle */
static void coop_log_layout(const char *when) {
    uint32_t gi = 0x802A2B60u;
    printf("[coop] layout %s: ports %02X players %u index %u, count %u, 7E28 %.1f %.1f 7E38 %.1f %.1f\n", when,
           rd8(gi + 0x152), rd8(gi + 0x153), rd8(gi + 0x156), rd32(0x80385D3Cu), rdf(0x802D7E28u), rdf(0x802D7E2Cu),
           rdf(0x802D7E38u), rdf(0x802D7E3Cu));
    for (uint32_t i = 0; i < 2; i++) {
        uint32_t cam = rd32(0x802B2B00u + 4 * i);
        if (!cam) continue;
        printf("[coop]   camera %u %08X: flags %04X port %u target %.0f %.0f %.0f %.0f now %.0f %.0f %.0f %.0f "
               "zoom %.2f draw %u 24C %08X\n", i + 1, cam, rd16(cam + 6), rd32(cam + 0x114),
               rdf(cam + 0x250), rdf(cam + 0x254), rdf(cam + 0x258), rdf(cam + 0x25C), rdf(cam + 0x6C),
               rdf(cam + 0x70), rdf(cam + 0x74), rdf(cam + 0x78), rdf(cam + 0x260), rd32(cam + 0x264),
               rd32(cam + 0x24C));
    }
    fflush(stdout);
}

int g_coop_setting; /* the start screen's "Story co-op" (runtime.c, hidden for now): the first mission's answer */
static int g_coop_now = -1; /* this mission's: the in-game "How many players?" (coop_set_players), else -1 */

/* SFA_COOP=0/1 (testing) wins and isn't asked; else the players' answer before this mission */
static int coop_on(void) {
    static int env = -2;
    if (env == -2) env = getenv("SFA_COOP") ? atoi(getenv("SFA_COOP")) != 0 : -1;
    if (env >= 0) return env;
    return g_coop_now >= 0 ? g_coop_now : g_coop_setting;
}
int coop_enabled(void) { return coop_on(); }
int coop_forced(void) { return getenv("SFA_COOP") != NULL; }

/* Before a story mission (hle.c, from the in-game "How many players?"): two players or one for this mission. Going
 * back to one forgets the last mission's player 2 (its objects are gone with that mission). */
void coop_set_players(int two) {
    g_coop_now = two ? 1 : 0;
    if (!two) {
        g_coop_p2 = 0;
        g_coop_wing2 = 0;
        g_coop_made = 0;
        g_coop_cams = 0;
        g_coop_regroup = 0;
    }
    printf("[coop] this mission: %s\n", two ? "two players" : "one player");
    fflush(stdout);
}

/* Calls a game function from an entry hook (whose function's own arguments are still in the registers): the
 * registers are kept and put back afterwards. */
static uint32_t game_call(Ctx *c, uint32_t fn, uint32_t a, uint32_t b, uint32_t d, uint32_t e) {
    uint32_t r[32], cr = c->cr, lr = c->lr, ctr = c->ctr, ca = c->xer_ca, so = c->xer_so;
    Fpr f[32];
    memcpy(r, c->r, sizeof r);
    memcpy(f, c->f, sizeof f);
    c->r[3] = a; c->r[4] = b; c->r[5] = d; c->r[6] = e;
    rt_call(c, fn);
    uint32_t ret = c->r[3];
    memcpy(c->r, r, sizeof r);
    memcpy(c->f, f, sizeof f);
    c->cr = cr; c->lr = lr; c->ctr = ctr; c->xer_ca = ca; c->xer_so = so;
    return ret;
}

/* (testing) SFA_COOP_<name>=0 turns off one part of co-op; all are on by default */
static int part_on(const char *name) {
    char k[64];
    snprintf(k, sizeof k, "SFA_COOP_%s", name);
    const char *v = getenv(k);
    return !v || atoi(v) != 0;
}

int rt_skip_800796A4(Ctx *c) {
    static int inside;
    uint32_t gi = 0x802A2B60u;
    if (inside || !coop_on() || c->r[4] != 0 || rd8(gi + 0x13D) != 0) return 0; /* story (+0x13D 0), port 0 */
    if (!g_coop_cams) { /* a part whose cameras were made without player 2's */
        printf("[coop] player 1 created by %s, but this part's cameras have no player 2\n", rt_func_containing(c->lr));
        fflush(stdout);
        return 0;
    }
    /* player 1 made again in the same part (a retry, or a new section of a flight part): if player 2 is still
     * there (updated a moment ago, still in game info), it stays as it is; making another one beside it ran out of
     * the motion sets a player needs (fn_80094DE8 returned 0 and the setup crashed) */
    int remake = 0; /* a flight retry (set below) */
    if (g_coop_p2 && g_coop_made) {
        uint32_t since = g_upd_calls - g_p2_stamp, slot = rd32(gi + 0x48);
        printf("[coop] player 1 made again in this part: player 2 %08X last updated %u updates ago, game info has %08X\n",
               g_coop_p2, since, slot);
        fflush(stdout);
        /* (in flight a shot-down player 1 is made again while player 2 flies on; game info's port 2 block was
         * cleared with port 1's, so player 2 goes back into it) */
        /* in flight the game's retry (either Arwing shot down) deleted every Arwing, and each pilot with its own
         * (fn_8003CE84 on game info +0x188's group; a deleted object's id, +0, is FFFFFFFF): player 2 is made again
         * below, with a new Arwing, as at the part's start */
        int gone = rd32(g_coop_p2) == 0xFFFFFFFFu || (g_coop_wing2 && rd32(g_coop_wing2) == 0xFFFFFFFFu);
        printf("[coop]   player 2's id %08X, its Arwing's %08X\n", rd32(g_coop_p2),
               g_coop_wing2 ? rd32(g_coop_wing2) : 0u);
        if (c->r[8] && gone && part_on("REMAKE2")) {
            printf("[coop] flight retry: player 2 and its Arwing were removed with player 1's: making them again\n");
            fflush(stdout);
            /* a pilot whose Arwing was deleted can stay behind: deleted too (fn_8003CFD0(object list, object)), or
             * the new one finds no motion set left (fn_800797EC reads through a null one: a crash) */
            if (rd32(g_coop_p2) != 0xFFFFFFFFu && part_on("DEL2")) {
                game_call(c, 0x8003CFD0u, 0x802B2900u, g_coop_p2, 0, 0);
                printf("[coop]   player 2's old pilot deleted: id now %08X\n", rd32(g_coop_p2));
            }
            g_coop_p2 = 0;
            remake = 1;
        } else if (since < 8 && part_on("KEEP2")) {
            inside = 1;
            rt_call(c, 0x800796A4u); /* player 1, as the game asked */
            inside = 0;
            wr32(gi + 0x48, g_coop_p2);
            wr8(gi + 0x152, rd8(gi + 0x152) | 2);
            if (part_on("COUNT")) { wr8(gi + 0x153, 2); wr8(gi + 0x156, 1); }
            printf("[coop] player 2 stays (player 1 now %08X)\n", c->r[3]);
            fflush(stdout);
            return 1;
        }
    }
    uint32_t parent = c->r[3], ch = c->r[5], pos = c->r[6], rot = c->r[7], sp = c->r[1], lr = c->lr;
    uint32_t veh1 = c->r[8];
    inside = 1;
    rt_call(c, 0x800796A4u); /* player 1, as the game asked */
    uint32_t p1 = c->r[3];
    if (remake && part_on("SLOTS")) {
        /* the players' motion sets: four slots of 0x148C bytes at 802C4410 (in use: +0x1488), two per player
         * (+0x32C, +0x354; fn_80078A6C frees them). After a retry an old player's can still be held: every one the
         * new player 1 doesn't hold is let go, so player 2 finds two */
        uint32_t m1 = rd32(p1 + 0x32C), m2 = rd32(p1 + 0x354);
        for (uint32_t i = 0; i < 4; i++) {
            uint32_t slot = 0x802C4410u + i * 0x148Cu;
            int used = rd8(slot + 0x1488) != 0;
            printf("[coop]   motion slot %u %08X: %s%s\n", i, slot, used ? "in use" : "free",
                   slot == m1 || slot == m2 ? " (player 1)" : "");
            if (used && slot != m1 && slot != m2) wr8(slot + 0x1488, 0);
        }
        fflush(stdout);
    }
    /* player 2: its position and rotation in a scratch area of the caller's stack frame (below the stack
     * pointer, then the pointer is moved down past it, so the call's own frames go further down) */
    c->r[1] = sp - 0x80;
    uint32_t pos2 = c->r[1] + 0x20, rot2 = c->r[1] + 0x40;
    for (int i = 0; i < 3; i++) wr32(pos2 + 4u * (uint32_t)i, rd32(pos + 4u * (uint32_t)i));
    float x;
    uint32_t xb = rd32(pos2);
    memcpy(&x, &xb, 4);
    x += veh1 ? 20.0f : 3.0f; /* (Arwings further apart: 3 units had them bump into each other at the start) */
    memcpy(&xb, &x, 4);
    wr32(pos2, xb);
    for (int i = 0; i < 3; i++) wr16(rot2 + 2u * (uint32_t)i, rd16(rot + 2u * (uint32_t)i));
    wr32(c->r[1], sp); /* a back chain, as a real frame has */
    c->r[3] = parent;
    c->r[4] = 1;
    /* player 2's pilot (hle.c: picked with player 1's, its packs loaded with the stage), else Fox */
    extern int g_story_char2;
    c->r[5] = g_story_char2 >= 1 && g_story_char2 <= 5 ? (uint32_t)g_story_char2 : 0;
    (void)ch;
    c->r[6] = pos2;
    c->r[7] = rot2;
    c->r[8] = 0;
    g_coop_wing2 = 0;
    uint32_t kind1 = veh1 ? rd32(veh1 + 0x20) : 0; /* player 1's vehicle, by its update function */
    if (veh1 && part_on("FLIGHT") && kind1 != 0x800514B8u && kind1 != 0x8004AE38u) {
        printf("[coop] player 1's vehicle %08X (update %08X) is a kind player 2 can't be given: no vehicle\n", veh1, kind1);
        fflush(stdout);
    }
    if (veh1 && part_on("FLIGHT") && (kind1 == 0x800514B8u || kind1 == 0x8004AE38u)) {
        /* a flight part: player 2 gets a vehicle of its own, built the way player 1's was. Most story flight
         * parts (m9) use fn_80050F24(game info +0x188); Mission 8's Arwing is the VS one, fn_8004A790(game info
         * +0x188, pos, yaw, 0) (as fn_8003AB80 builds it) */
        uint32_t r4 = c->r[4], r5 = c->r[5], r6 = c->r[6], r7 = c->r[7];
        c->r[3] = rd32(gi + 0x188);
        if (kind1 == 0x8004AE38u) {
            c->r[4] = pos2;
            c->r[5] = (uint32_t)(int32_t)(int16_t)rd16(rot2 + 2);
            c->r[6] = 0;
            rt_call(c, 0x8004A790u);
        } else
            rt_call(c, 0x80050F24u);
        g_coop_wing2 = c->r[3];
        wr8(gi + 0x48 + 0x15, rd8(gi + 0x15));
        printf("[coop] flight part: player 1's Arwing %08X, player 2's %08X\n", veh1, g_coop_wing2);
        c->r[3] = parent; c->r[4] = r4; c->r[5] = r5; c->r[6] = r6; c->r[7] = r7;
        c->r[8] = g_coop_wing2;
    }
    rt_call(c, 0x800796A4u);
    g_coop_p2 = c->r[3];
    g_coop_made = 1;
    g_p2_stamp = g_upd_calls;
    /* game info keeps a 0x48-byte block per port (+0 the player, +0x14 lives, +0x18 health and its most);
     * the story fills in only port 0's: player 2 starts with as many lives as player 1 */
    wr16(0x802A2B60u + 0x48 + 0x14, rd16(0x802A2B60u + 0x14));
    if (g_coop_wing2) { /* and its Arwing's health and most (+0x1C/+0x1E), which the HUD shows in flight */
        printf("[coop] Arwing health: player 1 %d/%d, player 2 %d/%d\n", (int16_t)rd16(gi + 0x1C),
               (int16_t)rd16(gi + 0x1E), (int16_t)rd16(gi + 0x48 + 0x1C), (int16_t)rd16(gi + 0x48 + 0x1E));
        wr16(gi + 0x48 + 0x1C, rd16(gi + 0x1C));
        wr16(gi + 0x48 + 0x1E, rd16(gi + 0x1E));
    }
    /* the cameras are made later (fn_8003E968), one per port set in game info +0x152 */
    printf("[coop] ports %02X, players %u, indexes %u %u\n", rd8(0x802A2B60u + 0x152), rd8(0x802A2B60u + 0x153),
           rd8(0x802A2B60u + 0x155), rd8(0x802A2B60u + 0x156));
    wr8(0x802A2B60u + 0x152, rd8(0x802A2B60u + 0x152) | 2);
    if (part_on("COUNT")) { wr8(0x802A2B60u + 0x153, 2); wr8(0x802A2B60u + 0x156, 1); }
    printf("[coop] player 1 %08X, player 2 %08X\n", p1, g_coop_p2);
    /* camera 2 follows its Arwing (m9's kind; Mission 8's VS Arwing is followed through its pilot, as in VS) */
    if (g_coop_p2 && g_coop_wing2 && rd32(g_coop_wing2 + 0x20) == 0x800514B8u && rd32(0x802B2B04u) && part_on("CAM")) {
        c->r[3] = 1;
        c->r[4] = g_coop_wing2;
        rt_call(c, 0x800433ECu); /* fn_800433EC(port, vehicle), as m9 does for port 0 */
        printf("[coop] camera 2 follows player 2's Arwing\n");
    } else if (g_coop_wing2) { /* Mission 8's VS Arwing: its builder already set camera 2 on it (fn_80042068) */
        printf("[coop] camera 2 follows player 2's Arwing (set by the Arwing)\n");
    } else if (g_coop_p2 && rd32(0x802B2B04u) && part_on("CAM")) { /* camera 2 follows player 2 (VS on foot) */
        c->r[3] = 1;
        c->r[4] = g_coop_p2;
        c->f[1].ps0 = 0.0;
        rt_call(c, 0x80040EFCu);
        printf("[coop] camera 2 follows player 2\n");
    }
    coop_log_layout("first part");
    printf("[coop] camera table %08X %08X %08X %08X %08X, count %u\n", rd32(0x802B2B00u), rd32(0x802B2B04u),
           rd32(0x802B2B08u), rd32(0x802B2B0Cu), rd32(0x802B2B10u), rd32(0x80385D3Cu));
    fflush(stdout);
    c->r[1] = sp;
    c->r[3] = p1;
    c->lr = lr;
    inside = 0;
    return 1;
}

/* Player 2 back after a death. The story brings back only player 1 (its mission code), so: once player 2 has lain
 * dead (state +0x1FE 0x13, health 0) for a while and has a life left, it loses that life and appears beside player 1
 * through the players' own "put on foot" method, fn_80078B9C(player, pos, rot, from_vehicle): with from_vehicle 0
 * it is the drop-in a VS player respawns with (state 0x15, health filling up). */
static void coop_respawn_check(Ctx *c, uint32_t p2) {
    static uint32_t dead_for;
    uint32_t gi = 0x802A2B60u, p1 = rd32(gi);
    if (rd8(p2 + 0x1FE) != 0x13 || (int16_t)rd16(p2 + 0xDE) > 0) { dead_for = 0; return; }
    if (++dead_for < 120 || !p1 || p1 == p2) return; /* 4 s at 30 updates a second */
    int16_t lives = (int16_t)rd16(gi + 0x48 + 0x14);
    if (lives <= 0) {
        if (dead_for == 120) { printf("[coop] player 2 is out of lives\n"); fflush(stdout); }
        return;
    }
    dead_for = 0;
    wr16(gi + 0x48 + 0x14, (uint16_t)(lives - 1));
    /* the position and rotation in scratch space below the stack pointer, which is moved down past them */
    uint32_t sp = c->r[1];
    c->r[1] = sp - 0x100;
    wr32(c->r[1], sp);
    uint32_t pos = c->r[1] + 0x40, rot = c->r[1] + 0x60;
    float x = rdf(p1 + 0x70) + 3.0f;
    uint32_t xb;
    memcpy(&xb, &x, 4);
    wr32(pos, xb);
    wr32(pos + 4, rd32(p1 + 0x74));
    wr32(pos + 8, rd32(p1 + 0x78));
    for (uint32_t i = 0; i < 3; i++) wr16(rot + 2 * i, rd16(p1 + 0x154 + 2 * i));
    game_call(c, 0x80078B9Cu, p2, pos, rot, 0);
    c->r[1] = sp;
    /* it leaves the health at 0 (the story refills player 1's itself): full again, as game info's most (+0x1A) */
    uint16_t most = rd16(gi + 0x48 + 0x1A);
    if ((int16_t)most <= 0) most = 600;
    wr16(p2 + 0xDE, most);
    wr16(gi + 0x48 + 0x18, most);
    printf("[coop] player 2 back beside player 1 (%d lives left): state %02X health %d\n", lives - 1, rd8(p2 + 0x1FE),
           (int16_t)rd16(p2 + 0xDE));
    fflush(stdout);
}

/* A mission's next part keeps its players but moves player 1 to the part's start: player 2 is put beside it and
 * camera 2 set to follow it again (left where it was, camera 2's view asks for the last part's models, which are
 * gone: a crash), and only then turned back on (coop_note_update). */
static void coop_regroup(Ctx *c, uint32_t p2) {
    uint32_t p1 = rd32(0x802A2B60u);
    g_coop_regroup = 0;
    if (!p1 || p1 == p2) return;
    /* the part's stage setup (fn_8001D5B4) set the story's one port and player again: port 2 back, or camera 2
     * is never laid out (its rectangle stays empty) and drawing its view crashes */
    uint32_t gi = 0x802A2B60u;
    wr8(gi + 0x152, rd8(gi + 0x152) | 2);
    if (part_on("COUNT")) { wr8(gi + 0x153, 2); wr8(gi + 0x156, 1); }
    /* and the cameras' count, which fn_8003ECF8 took from game info +0x153 while that was 1 */
    if (rd32(0x80385D38u) == 0) wr32(0x80385D3Cu, rd8(gi + 0x153));
    /* camera 2's view rectangle, as the camera update (fn_8003ED3C) lays out a two-player screen: camera 1's
     * moved right by its width plus the 2-pixel margins (its own update does it again when it runs) */
    uint32_t cam1 = rd32(0x802B2B00u), cam2 = rd32(0x802B2B04u);
    if (cam1 && cam2 && part_on("LAYOUT") && rdf(cam1 + 0x258) > 0.0f) {
        float x2 = rdf(cam1 + 0x250) + rdf(cam1 + 0x258) + 2.0f;
        uint32_t xb2;
        memcpy(&xb2, &x2, 4);
        wr32(cam2 + 0x250, xb2);
        for (uint32_t o = 0x254; o <= 0x260; o += 4) wr32(cam2 + o, rd32(cam1 + o));
        wr32(cam2 + 0x6C, xb2);
        for (uint32_t o = 0x70; o <= 0x78; o += 4) wr32(cam2 + o, rd32(cam1 + o));
    }
    float x = rdf(p1 + 0x70) + 3.0f;
    uint32_t xb;
    memcpy(&xb, &x, 4);
    wr32(p2 + 0x70, xb);
    wr32(p2 + 0x74, rd32(p1 + 0x74));
    wr32(p2 + 0x78, rd32(p1 + 0x78));
    for (uint32_t i = 0; i < 3; i++) wr16(p2 + 0x154 + 2 * i, rd16(p1 + 0x154 + 2 * i));
    if (rd32(0x802B2B04u) && part_on("CAM")) {
        Fpr f1 = c->f[1];
        c->f[1].ps0 = 0.0;
        game_call(c, 0x80040EFCu, 1, p2, 0, 0); /* fn_80040EFC(port, player): follow on foot */
        c->f[1] = f1;
    }
    printf("[coop] new part: player 2 beside player 1, camera 2 following it again\n");
    coop_log_layout("new part");
    if (getenv("SFA_COOP_CAMDIFF")) g_camdiff_in = 150;
    fflush(stdout);
}

/* From the per-player update, fn_8007FE88 (bots.c): player 2's return after a death, camera 2 on while a part is
 * played, the test switches, and (SFA_COOP_DUMP) each player's state every 4 s. */
void coop_note_update(uint32_t obj) {
    if (!coop_on() || rd8(0x802A2B60u + 0x13D) != 0) return;
    uint32_t port = rd8(obj + 0x1FA);
    g_upd_calls++;
    if (obj == g_coop_p2) g_p2_stamp = g_upd_calls;
    static uint32_t n[4];
    if (port > 3) return;
    if (port == 1 && obj == g_coop_p2 && getenv("SFA_COOP_DUMP") && n[1] % 120 == 0)
    {
        extern uint32_t g_game_state;
        printf("[coop] player 2 (update %u): state %d pos %.1f %.1f %.1f +1FC %02X %02X; game info +14A %04X, game state %u\n",
               n[1], (int8_t)rd8(obj + 0x1FE), rdf(obj + 0x70), rdf(obj + 0x74), rdf(obj + 0x78), rd8(obj + 0x1FC),
               rd8(obj + 0x1FD), rd16(0x802A2B60u + 0x14A), g_game_state);
        if (g_coop_wing2) {
            uint32_t w1 = rd32(0x802A2B60u) ? rd32(rd32(0x802A2B60u) + 0xF0) : 0;
            printf("[coop]   cameras follow %08X %08X\n", rd32(0x802B2B00u) ? rd32(rd32(0x802B2B00u) + 0x150) : 0,
                   rd32(0x802B2B04u) ? rd32(rd32(0x802B2B04u) + 0x150) : 0);
            printf("[coop]   aboard %08X; Arwing 2 pos %.1f %.1f %.1f; player 1 aboard %08X at %.1f %.1f %.1f\n",
                   rd32(obj + 0xF0), rdf(g_coop_wing2 + 0x70), rdf(g_coop_wing2 + 0x74), rdf(g_coop_wing2 + 0x78), w1,
                   w1 ? rdf(w1 + 0x70) : 0.0f, w1 ? rdf(w1 + 0x74) : 0.0f, w1 ? rdf(w1 + 0x78) : 0.0f);
        }
    }
    if (port == 1 && obj == g_coop_p2 && rt_current_ctx()) {
        extern uint32_t g_game_state;
        if (g_coop_wing2) g_coop_regroup = 0; /* (flight: no regroup or respawn on foot; see the log) */
        else {
            if (g_coop_regroup && g_game_state == 16) coop_regroup(rt_current_ctx(), obj);
            coop_respawn_check(rt_current_ctx(), obj);
        }
    }
    if (port == 0 && g_coop_p2 && !g_coop_regroup && part_on("CAMFLAGS")) { /* turn camera 2 on like camera 1 (object flags +6, bit 0: update) */
        /* only while a part is played (state 16): in its closing scene (18) both cameras would draw the whole
         * screen, which overflows the display lists and crashes */
        extern uint32_t g_game_state;
        uint32_t c0 = rd32(0x802B2B00u), c1 = rd32(0x802B2B04u);
        uint16_t want = c0 && c1 ? (g_game_state == 16 ? rd16(c0 + 6) : (uint16_t)(rd16(c1 + 6) & ~1u)) : 0;
        if (c0 && c1 && rd16(c1 + 6) != want) {
            printf("[coop] camera flags %04X %04X -> camera 2 %04X (state %u)\n", rd16(c0 + 6), rd16(c1 + 6), want, g_game_state);
            wr16(c1 + 6, want);
            if (getenv("SFA_COOP_DUMP")) g_cam_watch = 6;
        }
        if (g_camdiff_in > 0 && --g_camdiff_in == 0) coop_camdiff();
        if (g_cam_watch > 0 && c1) {
            g_cam_watch--;
            printf("[coop] camera 2 after turning on: 24C %08X target %.0f %.0f %.0f %.0f now %.0f %.0f %.0f %.0f "
                   "zoom %.2f draw %u\n", rd32(c1 + 0x24C), rdf(c1 + 0x250), rdf(c1 + 0x254), rdf(c1 + 0x258),
                   rdf(c1 + 0x25C), rdf(c1 + 0x6C), rdf(c1 + 0x70), rdf(c1 + 0x74), rdf(c1 + 0x78), rdf(c1 + 0x260),
                   rd32(c1 + 0x264));
            fflush(stdout);
        }
    }
    if (port == 0 && getenv("SFA_COOP_KILL1_AT")) { /* (test) the same for player 1 */
        static int done1;
        Ctx *c = rt_current_ctx();
        if (c && !done1 && n[0] >= (uint32_t)atoi(getenv("SFA_COOP_KILL1_AT"))) {
            done1 = 1;
            game_call(c, 0x80083C70u, obj, 9999, 0, (uint32_t)-1);
            printf("[coop] test: player 1 hit for 9999: health %d, state %02X\n", (int16_t)rd16(obj + 0xDE), rd8(obj + 0x1FE));
        }
    }
    if (port == 1 && getenv("SFA_COOP_KILL2_AT")) { /* (test) an enemy's hit of 9999 on player 2 after that many updates */
        static int done;
        Ctx *c = rt_current_ctx();
        if (c && !done && n[1] >= (uint32_t)atoi(getenv("SFA_COOP_KILL2_AT"))) {
            done = 1;
            game_call(c, 0x80083C70u, obj, 9999, 0, (uint32_t)-1); /* fn_80083C70(player, damage, effect, attacker port) */
            printf("[coop] test: player 2 hit for 9999: health %d, state %02X\n", (int16_t)rd16(obj + 0xDE), rd8(obj + 0x1FE));
        }
    }
    if (n[port]++ % 120 || !getenv("SFA_COOP_DUMP")) return;
    if (port == 0) printf("[coop] camera flags %04X %04X\n", rd16(rd32(0x802B2B00u) + 6), rd16(rd32(0x802B2B04u) + 6));
    printf("[coop] slot %u:", port); /* the port's block of game info, 0x48 bytes */
    for (uint32_t i = 0; i < 0x48; i += 4) printf(" %08X", rd32(0x802A2B60u + port * 0x48u + i));
    printf("\n");
    printf("[coop] update port %u obj %08X: pos %.1f %.1f %.1f hp %d vehicle %08X\n", port, obj, rdf(obj + 0x70),
           rdf(obj + 0x74), rdf(obj + 0x78), (int16_t)rd16(obj + 0xDE), rd32(obj + 0xF0));
    fflush(stdout);
}

/* (SFA_COOP_DUMP) from the VS camera update, fn_8003ED3C (bots.c): which cameras a story stage updates */
void coop_note_camera(uint32_t cam) {
    if (!coop_on() || rd8(0x802A2B60u + 0x13D) != 0 || !getenv("SFA_COOP_DUMP")) return;
    uint32_t idx = rd32(cam + 0x114);
    static uint32_t n[8];
    if (idx > 7 || n[idx]++ % 300) return;
    printf("[coop] camera %u (%08X) target %.0f,%.0f %.0fx%.0f zoom %.2f draw %u; in use %.0f,%.0f %.0fx%.0f\n", idx, cam,
           rdf(cam + 0x250), rdf(cam + 0x254), rdf(cam + 0x258), rdf(cam + 0x25C), rdf(cam + 0x260), rd32(cam + 0x264),
           rdf(cam + 0x6C), rdf(cam + 0x70), rdf(cam + 0x74), rdf(cam + 0x78));
    fflush(stdout);
}

/* fn_8003E968(parent, ...): makes the cameras, one per port set in game info +0x152 (and the fly-over's). A story
 * stage calls it in its setup, before it creates the player: port 2's bit is set here, and with
 * SFA_COOP_COUNT=1 the player count (+0x153) too, which splits the screen. */
void rt_hook_8003E968(Ctx *c) {
    g_coop_p2 = 0; /* a new stage: its player 2, if any, is made after this */
    g_coop_regroup = 0;
    g_coop_wing2 = 0;
    g_coop_made = 0;
    g_coop_cams = 0;
    if (!coop_on() || rd8(0x802A2B60u + 0x13D) != 0) return;
    /* only the story modules that place a player on foot (m8, m9) get player 2; flight and others are left alone */
    const char *caller = rt_func_containing(c->lr);
    /* Mission 3 (stage table +0, mission - 1, is 2) is played by a stage object of its own (fn_800AC9B8); the
     * players made by fn_800796A4 are frozen stand-ins there (game info +0x14A bit 4), so a player 2 would never
     * move: that mission stays one player */
    uint32_t stage = rd8(0x802A2B60u + 0x13C);
    g_coop_m3 = stage < 64 && rd8(0x80223560u + stage * 0x14u) == 2;
    /* Mission 3 is an on-rails section (the game moves player 1 along a set path; aim, shoot, jump): a free-walking
     * player 2 is left behind, so it stays one player unless SFA_COOP_M3=1 (testing: player 2 walks there, see
     * coop_m3_call) */
    int mission3 = g_coop_m3 && !(getenv("SFA_COOP_M3") && atoi(getenv("SFA_COOP_M3")) != 0);
    if (mission3 || (strncmp(caller, "m8:", 3) && strncmp(caller, "m9:", 3))) {
        printf("[coop] cameras made by %s%s: not a part with players, no player 2\n", caller,
               mission3 ? " (Mission 3)" : "");
        fflush(stdout);
        /* one player (coop_stage_set may have put port 2 back for the last mission's player 2) */
        uint32_t gi = 0x802A2B60u;
        if (rd8(gi + 0x152) & 2) { wr8(gi + 0x152, rd8(gi + 0x152) & ~2u); wr8(gi + 0x153, 1); wr8(gi + 0x156, 0); }
        return;
    }
    g_coop_cams = 1;
    wr8(0x802A2B60u + 0x152, rd8(0x802A2B60u + 0x152) | 2);
    if (part_on("COUNT")) { wr8(0x802A2B60u + 0x153, 2); wr8(0x802A2B60u + 0x156, 1); }
    printf("[coop] cameras: ports %02X, players %u\n", rd8(0x802A2B60u + 0x152), rd8(0x802A2B60u + 0x153));
    fflush(stdout);
}

/* fn_800FC718(hud, which, fill): a health bar's fill, for the port being drawn (lbl_80385B14; the bars are drawn by
 * fn_800FBAE4, which keeps 0x70 bytes per port from hud +0x40, the shown fill first). Its story path
 * places it at the HUD's slide-in offset (lbl_803862D8 x, lbl_803862DC y) without the port's own HUD offset
 * (lbl_802D7E28[port] x, lbl_802D7E38[port] y), so player 2's fill would land on player 1's bar: here the
 * difference between the two ports' offsets is added for the call. */
int rt_skip_800FC718(Ctx *c) {
    static int inside;
    uint32_t port = rd32(0x80385B14u);
    if (inside || !g_coop_p2 || port != 1 || rd8(0x802A2B60u + 0x13D) != 0) return 0;
    uint32_t sx = rd32(0x803862D8u), sy = rd32(0x803862DCu), lr = c->lr;
    float dx = rdf(0x802D7E28u + 4) - rdf(0x802D7E28u), dy = rdf(0x802D7E38u + 4) - rdf(0x802D7E38u);
    float x = rdf(0x803862D8u) + dx, y = rdf(0x803862DCu) + dy;
    uint32_t xb, yb;
    memcpy(&xb, &x, 4);
    memcpy(&yb, &y, 4);
    static int logged;
    if (!logged++) { printf("[coop] player 2's health bar moved by %.1f, %.1f\n", dx, dy); fflush(stdout); }
    wr32(0x803862D8u, xb);
    wr32(0x803862DCu, yb);
    inside = 1;
    rt_call(c, 0x800FC718u);
    inside = 0;
    wr32(0x803862D8u, sx);
    wr32(0x803862DCu, sy);
    c->lr = lr;
    return 1;
}

/* From the game's state machine (hle.c): a part is over (its closing scene, 18; the next stage's loading, 21 and
 * 14). */
/* After the stage setup, fn_8001D5B4 (hle.c), which makes the story one player (port mask 1, count 1) for every
 * part. A mission's next part keeps its players, and what the part builds while it loads is built per player (the
 * HUD's and other per-port state a camera's view draws with: camera 2's view crashed on what had been built for
 * one player), so player 2's port goes back at once. A new mission's cameras start over (rt_hook_8003E968). */
void coop_stage_set(void) {
    uint32_t gi = 0x802A2B60u;
    if (!g_coop_p2 || !coop_on() || rd8(gi + 0x13D) != 0 || !part_on("EARLYPORTS")) return;
    wr8(gi + 0x152, rd8(gi + 0x152) | 2);
    if (part_on("COUNT")) { wr8(gi + 0x153, 2); wr8(gi + 0x156, 1); }
    printf("[coop] stage %u set: two players again\n", rd8(gi + 0x13C));
    fflush(stdout);
}

void coop_state_changed(uint32_t st) {
    if (g_coop_p2 && (st == 18 || st == 21 || st == 14)) {
        /* the players carry on into the mission's next part (its cameras and players aren't made again; a new
         * mission's are, and rt_hook_8003E968 starts over then): camera 2 is only off until play resumes */
        uint32_t c1 = rd32(0x802B2B04u); /* closing scenes draw with one camera, full screen */
        if (c1) wr16(c1 + 6, (uint16_t)(rd16(c1 + 6) & ~1u));
        g_coop_regroup = 1;
        printf("[coop] part over (state %u): camera 2 off until play resumes\n", st);
        fflush(stdout);
    }
    if (st == 19 && coop_on() && rd8(0x802A2B60u + 0x13D) == 0 && (rd8(0x802A2B60u + 0x152) & 2)) {
        /* the mission's results: one player again, as the story has it (with two the results screen drew a split
         * view and never came up); the next mission's stage setup and cameras start co-op over */
        uint32_t gi = 0x802A2B60u, c1 = rd32(0x802B2B04u);
        wr8(gi + 0x152, rd8(gi + 0x152) & ~2u);
        wr8(gi + 0x153, 1);
        wr8(gi + 0x156, 0);
        if (rd32(0x80385D38u) == 0) wr32(0x80385D3Cu, 1);
        if (c1) wr16(c1 + 6, (uint16_t)(rd16(c1 + 6) & ~1u));
        uint32_t c0 = rd32(0x802B2B00u);
        if (c0) wr32(c0 + 0x24C, 0xFFFFFFFFu); /* camera 1 laid out again, for one player (fn_8003ED3C) */
        g_coop_p2 = 0;
        g_coop_regroup = 0;
        printf("[coop] mission results: one player\n");
        fflush(stdout);
    }
    if (g_coop_p2 && (st == 14 || st == 15) && part_on("EARLYPORTS")) {
        /* the next part's stage setup (fn_8001D5B4) made the story one player again; its objects are built while
         * it loads, per camera, so two players again before that (or camera 2 draws what was only built for 1) */
        uint32_t gi = 0x802A2B60u;
        wr8(gi + 0x152, rd8(gi + 0x152) | 2);
        if (part_on("COUNT")) { wr8(gi + 0x153, 2); wr8(gi + 0x156, 1); }
        if (rd32(0x80385D38u) == 0) wr32(0x80385D3Cu, rd8(gi + 0x153));
        printf("[coop] part loading (state %u): two players again\n", st);
        fflush(stdout);
    }
}

/* (SFA_COOP_DLSTAT) fn_801751BC: sends the frame's display lists; logs how full the frame's half of the 3 MB
 * display-list buffer (two GDLObjs at 0x802FB050: start, length, ptr, top) got, at each new most. */
void view_nodes_send(void);
void rt_time_freeze(int on); /* threads.c */
static void dl_send(void);
int rt_skip_801751BC(Ctx *c) {
    static int inside;
    extern int g_net_solo;
    if (inside) return 0;
    dl_send();
    if (!g_net_solo) return 0;
    inside = 1; /* (netplay: how much there is to send differs from machine to machine) */
    rt_time_freeze(1);
    rt_call(c, 0x801751BCu);
    rt_time_freeze(0);
    inside = 0;
    return 1;
}
static void dl_send(void) {
    static int on = -1;
    static uint32_t most;
    view_nodes_send(); /* (netplay: whose drawing is shown, bots.c) */
    if (on < 0) on = getenv("SFA_COOP_DLSTAT") != NULL;
    if (!on) return;
    uint32_t o = 0x802FB050u + rd32(0x80386920u) * 0x10u;
    uint32_t used = rd32(o + 8) - rd32(o), len = rd32(o + 4);
    if (used > most + most / 10 || used > len) {
        most = used;
        extern uint32_t g_game_state;
        printf("[coop] display lists: %u of %u bytes (state %u, stage %u)\n", used, len, g_game_state,
               rd8(0x802A2B60u + 0x13C));
        fflush(stdout);
    }
}

/* fn_80174078(size, a, b), from main at boot: allocates the display-list buffer (3 MB, split into two halves, one
 * frame each) and sets up the graphics. Two views of a big room (Mission 2's second part) overflow a 1.5 MB half
 * (measured 1.55 MB just before a crash; one view of a closing scene already takes 1.33 MB), and the frame's list
 * of display lists runs into garbage. The buffer is nearly 8 MB in the top of the 32 MB the runtime maps (the last
 * STORY_PILOT_ROOM bytes are for the other story pilots' models: hle.c),
 * which the game (told it has 24 MB) never uses: 4 MB a frame. It's set up at boot whether or not anyone picks two
 * players later (the in-game "How many players?" comes before each mission). */
int rt_skip_80174078(Ctx *c) {
    if (!part_on("BIGDL")) return 0;
    uint32_t a = c->r[4], b = c->r[5], buf = 0x81800000u, size = 0x00800000u - STORY_PILOT_ROOM;
    memset(ppc_ram(buf), 0, size);
    c->r[3] = buf;
    c->r[4] = size;
    rt_call(c, 0x801750C4u); /* fn_801750C4(buffer, size): what fn_80174078 does with its allocation */
    c->r[3] = a;
    c->r[4] = b;
    rt_call(c, 0x801766C0u);
    c->r[3] = 1;
    printf("[coop] display-list buffer: %u KB at %08X (two halves, one frame each)\n", size >> 10, buf);
    fflush(stdout);
    return 1;
}


/* Story co-op through the game's own VS "Select Player" screen. The menus (module m2) are one object whose
 * +0x20 is the running menu's update (fn_6_FA40 the story's, fn_6_6918 VS mode's), +0x50 the screen and
 * +0x1D4 the page (fn_6_D4AC(obj, page)); fn_6_D510(obj, n) starts the page's animation n, and +0x88 = 1
 * once it has played.
 * - The story launches a mission at screen 0x57 (a fade; 0x58 then sets up the stage with fn_6_11184 and
 *   ends the menus). When the draw (fn_6_3D84, after the update) sees screen 0x57 it hands the menus to VS
 *   mode's update at its screen 0x2B (leaving stage select), which sets up Select Player itself on the next
 *   update (the slots, screen 6, page 3): with 0x802995E0+0x1A (players) = 2 and +0x10 (the game mode) = 2,
 *   VS, which the pilots' models need (set up by hand instead, the page's model crashed).
 * - VS screen 8 (everyone ready: it would start a match) is taken back to the story's screen 0x57 with
 *   page 7, so the mission starts. Player 1 ready with nobody on player 2 (VS mode waits for two): START
 *   starts it for one player, as a hint over the picture says. VS screen 0xA (B on an empty slot: back to
 *   stage select) goes back to the story's screen 0x4E (the mission's A/B prompt), its page as it was.
 * - The keyboard and one controller (no second one): the first to press A or START is player 1, the other
 *   player 2 (video.c's keyboard split), kept into the mission when both play.
 * - The story keeps its own fields in the slots' bytes (+0x2FD the profile, +0x303 the level), so they are
 *   saved first and put back, with the player count and game mode.
 * - bots.c stays out of it (no bots on this screen).
 * Slot word 0 is the step (1 empty, 3 choosing, 8 handicap, 11 ready), +0x11 the character.
 * SFA_STORY_SELECT=0 turns it off; netplay never uses it. */
#if RT_GAME_PAL /* the functions' offsets in module m2 (the European disc's differ) */
#define M2_STORY 0xFE18u
#define M2_VS 0x6B28u
#define M2_PAGE 0xD89Cu
#else
#define M2_STORY 0xFA40u /* fn_6_FA40, the story menus' update */
#define M2_VS 0x6918u    /* fn_6_6918, VS mode's */
#define M2_PAGE 0xD4ACu  /* fn_6_D4AC(obj, page) */
#endif
int g_menu_pick_valid, g_menu_pick_two, g_menu_pick_ch[2], g_menu_pick_split;
int g_story_select_open; /* Select Player is open for a story mission (bots.c leaves it alone) */
static int g_ss_active, g_ss_done; /* g_ss_done: back on the story's screen 0x57, don't open Select Player again */
static uint8_t g_ss_save[0x3C * 4];
static uint32_t g_ss_np, g_ss_mode, g_ss_base;
/* Select Player skips Peppy and Wolf until VS mode has unlocked them (the save's bytes for each); a story pilot
 * needs no unlocking, so they're set while it's open for a mission and put back when it closes */
#define SS_PEPPY 0x8029E522u
#define SS_WOLF 0x8029E523u
static uint8_t g_ss_unlock[2];
static void ss_relock(void) {
    wr8(SS_PEPPY, g_ss_unlock[0]);
    wr8(SS_WOLF, g_ss_unlock[1]);
}
static uint32_t g_ss_anim[3]; /* the story page's animation (+0x88 done, +0x90 frame, +0x98 number), for backing out */
static int g_ss_split; /* keyboard + one controller: 1 the keyboard is player 1, 2 the controller (video.c) */

static void ss_call(Ctx *c, uint32_t addr, uint32_t r3, uint32_t r4) {
    static Ctx saved;
    memcpy(&saved, c, offsetof(Ctx, spr));
    c->r[3] = r3;
    c->r[4] = r4;
    rt_call(c, addr);
    memcpy(c, &saved, offsetof(Ctx, spr));
}

static void ss_back_to_story(Ctx *c, uint32_t o, int screen) {
    ss_relock();
    wr8(0x802995E0u + 0x1A, g_ss_np);
    wr8(0x802995E0u + 0x10, g_ss_mode);
    for (uint32_t k = 0; k < sizeof g_ss_save; k++) wr8(o + 0x2DC + k, g_ss_save[k]);
    wr32(o + 0x20, g_ss_base + M2_STORY);
    wr8(o + 0x50, (uint8_t)screen);
    ss_call(c, g_ss_base + M2_PAGE, o, 7);
    if (screen != 0x57) { /* back on the mission prompt: the page as it was, still shown */
        wr32(o + 0x88, g_ss_anim[0]);
        wr32(o + 0x90, g_ss_anim[1]);
        wr32(o + 0x98, g_ss_anim[2]);
    }
    g_ss_active = g_story_select_open = 0;
    g_ss_done = screen == 0x57;
    video_menu_hint("");
    if (!(screen == 0x57 && g_menu_pick_two)) video_set_keyboard_split(0);
}

static void story_select(Ctx *c, uint32_t o) {
    static int on = -1;
    if (on < 0) on = !(getenv("SFA_STORY_SELECT") && atoi(getenv("SFA_STORY_SELECT")) == 0);
    extern int g_netplay;
    if (!on || g_netplay) return;
    extern int g_coop_mode;
    uint32_t upd = rd32(o + 0x20), scr = rd8(o + 0x50);
    if (!g_ss_active && !g_coop_mode && !coop_forced()) return; /* Single Mode: no Select Player */
    if (!g_ss_active) {
        if (g_ss_done && scr != 0x57) g_ss_done = 0;
        if (g_ss_done || scr != 0x57 || strcmp(rt_func_containing(upd), "m2:fn_6_FA40") != 0) return;
        g_ss_base = upd - M2_STORY;
        for (uint32_t k = 0; k < sizeof g_ss_save; k++) g_ss_save[k] = (uint8_t)rd8(o + 0x2DC + k);
        g_ss_np = rd8(0x802995E0u + 0x1A);
        g_ss_anim[0] = rd32(o + 0x88);
        g_ss_anim[1] = rd32(o + 0x90);
        g_ss_anim[2] = rd32(o + 0x98);
        wr8(0x802995E0u + 0x1A, 2);
        g_ss_mode = rd8(0x802995E0u + 0x10); /* the game mode: 2 = VS, which Select Player's pilot models need */
        wr8(0x802995E0u + 0x10, 2);
        g_ss_unlock[0] = (uint8_t)rd8(SS_PEPPY);
        g_ss_unlock[1] = (uint8_t)rd8(SS_WOLF);
        wr8(SS_PEPPY, 1);
        wr8(SS_WOLF, 1);
        /* VS mode's screen 0x2B (leaving stage select) sets up Select Player on the next update: the slots,
         * screen 6, page 3 and its animation, once +0x88 says the page's animation has played */
        wr32(o + 0x20, g_ss_base + M2_VS);
        wr8(o + 0x50, 0x2B);
        wr32(o + 0x88, 1);
        g_ss_active = g_story_select_open = 1;
        g_ss_split = 0;
        g_menu_pick_valid = g_menu_pick_two = 0;
        printf("[story-select] mission picked: Select Player opens (VS mode has Peppy %s, Wolf %s)\n",
               g_ss_unlock[0] ? "unlocked" : "locked", g_ss_unlock[1] ? "unlocked" : "locked");
        fflush(stdout);
        return;
    }
    if (strcmp(rt_func_containing(upd), "m2:fn_6_6918") != 0) { /* the menus moved on */
        ss_relock();
        g_ss_active = g_story_select_open = 0;
        video_menu_hint("");
        video_set_keyboard_split(0);
        return;
    }
    if (!g_ss_split) { /* keyboard + one controller: the first one to press A or START is player 1 */
        int d = video_kbd_or_ctl_press();
        if (d > 0) {
            g_ss_split = d;
            video_set_keyboard_split(d);
        }
    }
    static int was_start;
    int start = (video_port_buttons(0) & 0x1000) != 0, start_pressed = start && !was_start;
    was_start = start;
    if (scr == 7) {
        int st0 = (int)rd32(o + 0x2DC), st1 = (int)rd32(o + 0x2DC + 0x3C);
        int alone = st0 == 11 && st1 <= 1; /* player 1 ready, nobody on player 2 */
        video_menu_hint(alone ? "START: play alone   -   Player 2: press A to join" : "");
        if (alone && start_pressed) {
            g_menu_pick_valid = 1;
            g_menu_pick_two = 0;
            g_menu_pick_split = 0;
            g_menu_pick_ch[0] = (int)(int8_t)rd8(o + 0x2DC + 0x11);
            g_menu_pick_ch[1] = 0;
            printf("[story-select] START with player 1 alone: character %d -> one player\n", g_menu_pick_ch[0]);
            fflush(stdout);
            ss_back_to_story(c, o, 0x57);
            return;
        }
    }
    if (scr == 8) {
        int st[2], ch[2];
        for (uint32_t i = 0; i < 2; i++) {
            st[i] = (int)rd32(o + 0x2DC + 0x3C * i);
            ch[i] = (int)(int8_t)rd8(o + 0x2DC + 0x3C * i + 0x11);
        }
        g_menu_pick_valid = 1;
        g_menu_pick_two = st[1] >= 8;
        g_menu_pick_ch[0] = ch[0];
        g_menu_pick_ch[1] = ch[1];
        g_menu_pick_split = g_menu_pick_two ? g_ss_split : 0;
        printf("[story-select] ready: player 1 step %d character %d, player 2 step %d character %d -> %s\n", st[0], ch[0],
               st[1], ch[1], g_menu_pick_two ? "two players" : "one player");
        fflush(stdout);
        ss_back_to_story(c, o, 0x57);
    } else if (scr == 0xA) {
        printf("[story-select] backed out: to the mission prompt\n");
        fflush(stdout);
        ss_back_to_story(c, o, 0x4E);
    }
}

/* ---- the title menu's CO-OP MODE row ----------------------------------------------------------------------
 * The title menu (SINGLE MODE, VS. MODE, OPTIONS, BONUS GAME) is the game's: its cursor row is the menu object's
 * byte +0x52 (0-3), and m2:fn_6_113E0 draws the row's highlight every frame with fn_800A1160: the green dot
 * (0x10020088 at x 228, y 284 + 32 * row) and its bar (0x10020089/8A, 15 lower). A fifth row, CO-OP MODE, is
 * drawn over the picture (video_frame_overlay2) under BONUS GAME. Down from BONUS GAME (or up from SINGLE MODE)
 * chooses it: the game's cursor stays on BONUS GAME while the highlight is drawn 32 * (4 - row) lower, on our
 * row. A on it starts Single Mode with g_coop_mode set (SINGLE MODE itself clears it): its story and mission
 * games then open Select Player before each mission (story_select). PADRead calls coop_title_pads first. */
int g_coop_mode;
extern int g_netplay;
static uint32_t g_menu_o;        /* the menu object (rt_hook_90C03D84) */
uint32_t coop_menu_object(void) { return g_menu_o; } /* (netplay.c: the seamless start) */
static uint32_t g_menu_draws; /* menu frames drawn (netplay.c: are the menus up?) */
uint32_t coop_menu_draws(void) { return g_menu_draws; }
static volatile uint64_t g_tm_seen; /* timebase when the title highlight was last drawn */
static volatile int g_tm_sel;    /* CO-OP MODE is chosen */
#define TM_SEEN_RECENTLY (g_tm_seen && rt_timebase() - g_tm_seen < 40500000ull / 8)

void coop_title_pic(Ctx *c) {
    uint32_t id = c->r[3];
    if (id < 0x10020088u || id > 0x1002008Au || !g_menu_o || g_netplay) return;
    uint32_t row = rd8(g_menu_o + 0x52), y = c->r[5], y0 = 284 + 32 * row;
    if (row > 3 || y < y0 || y > y0 + 20) return;
    if (id == 0x10020088u && c->r[4] != 228) return;
    if (strcmp(rt_func_containing(c->lr), "m2:fn_6_113E0") != 0) return;
    if (id == 0x10020088u) g_tm_seen = rt_timebase();
    if (g_tm_sel) c->r[5] = y + 32 * (4 - row);
}

void vui_text_centered(const char *t, float cx, float y, float size, const float c[4], int bold);
int vui_begin(void);
void vui_end(int ww, int wh);
void vui_rect(float x, float y, float w, float h, const float c[4]);
void video_frame_overlay2(void (*fn)(int ww, int wh, float x, float y, float w, float h));

static void title_row_draw(int ww, int wh, float x, float y, float w, float h) {
    if (!TM_SEEN_RECENTLY) return;
    if (!vui_begin()) return;
    float sy = h / 448.0f;
    static const float white[4] = {1, 1, 1, 1}, line[4] = {0.16f, 0.36f, 0.62f, 0.9f};
    float ry = y + 424 * sy; /* the row's middle: 32 below BONUS GAME's */
    vui_rect(x + 196 * w / 640, ry + 14 * sy, 248 * w / 640, 1.5f * sy, line);
    float sz = 15.5f * sy;
    vui_text_centered("CO-OP MODE", x + 320 * w / 640, ry - sz * 0.62f, sz, white, 0);
    vui_end(ww, wh);
}

void coop_title_pads(uint32_t status) {
    static int set_up;
    if (!set_up) { set_up = 1; video_frame_overlay2(title_row_draw); }
    if (g_netplay || !g_menu_o) return;
    static uint32_t prev, hold;
    { /* SFA_TITLE_KEYS=d,d,u,a (testing): pressed on the title menu, one per 0.6 s from 1 s after it shows */
        static const char *tk = (const char *)-1;
        static uint64_t since;
        static int done_n;
        if (tk == (const char *)-1) tk = getenv("SFA_TITLE_KEYS");
        if (tk && TM_SEEN_RECENTLY) {
            uint64_t now = rt_timebase();
            if (!since) since = now;
            int step = (int)((now - since) / 24300000ull) - 1, hold_frame = (int)((now - since) % 24300000ull) < 6000000;
            if (step >= 0 && hold_frame && step < (int)strlen(tk) / 2 + 1) {
                char k = tk[step * 2];
                uint16_t add = k == 'd' ? 0x4 : k == 'u' ? 0x8 : k == 'a' ? 0x100 : 0;
                wr16(status, (uint16_t)(rd16(status) | add));
                if (add && step + 1 > done_n) { done_n = step + 1; printf("[coop] (test) title key %c\n", k); fflush(stdout); }
            }
        } else if (tk && !TM_SEEN_RECENTLY) since = 0;
    }
    uint32_t b = rd16(status), raw = b & 0x110Cu;
    int8_t sy = (int8_t)rd8(status + 3);
    if (sy < -60) raw |= 0x4;
    if (sy > 60) raw |= 0x8;
    uint32_t edge = raw & ~prev, strip = 0;
    if (!TM_SEEN_RECENTLY) {
        g_tm_sel = 0;
    } else {
        uint32_t row = rd8(g_menu_o + 0x52);
        if (!g_tm_sel) {
            if ((row == 3 && (edge & 0x4)) || (row == 0 && (edge & 0x8))) {
                g_tm_sel = 1;
                wr8(g_menu_o + 0x52, 3);
                hold |= edge & 0xC;
            } else if (edge & (0x100 | 0x1000)) {
                g_coop_mode = 0; /* SINGLE MODE (or another row): one player, as before */
            }
        } else if (edge & 0x8) { /* up: back to BONUS GAME */
            g_tm_sel = 0;
            hold |= 0x8;
        } else if (edge & 0x4) { /* down: round to SINGLE MODE */
            g_tm_sel = 0;
            wr8(g_menu_o + 0x52, 0);
            hold |= 0x4;
        } else if (edge & (0x100 | 0x1000)) { /* CO-OP MODE: Single Mode, with co-op on */
            g_coop_mode = 1;
            g_tm_sel = 0;
            wr8(g_menu_o + 0x52, 0);
            printf("[coop] CO-OP MODE chosen on the title menu\n");
            fflush(stdout);
        }
    }
    prev = raw;
    hold &= raw;
    strip = hold;
    if (strip) {
        wr16(status, (uint16_t)(rd16(status) & ~strip));
        if (strip & 0xC) wr8(status + 3, 0);
    }
}

/* m2:fn_6_3D84(menu object): the menus' draw, once a frame: story_select above. With SFA_MENU_TRACE=1 (testing) it logs the
 * object's fields when they change: +0x20 the screen's update function, +0x50 the screen, +0x143 the page. */
void rt_hook_90C03D84(Ctx *c) {
    uint32_t o = c->r[3];
    g_menu_o = o;
    g_menu_draws++;
    story_select(c, o);
    static int on = -1;
    if (on < 0) on = getenv("SFA_MENU_TRACE") != NULL;
    if (!on) return;
    static uint32_t lo, l20, l50, l143, l24;
    uint32_t a = rd32(o + 0x20), b = rd8(o + 0x50), d = rd8(o + 0x143), e = rd32(o + 0x24);
    if (o != lo || a != l20 || b != l50 || d != l143 || e != l24) {
        printf("[menu] %.1f s: obj %08X update %08X (%s) screen %02X page %02X +24 %08X\n", rt_timebase() / 40500000.0, o, a, rt_func_containing(a), b, d, e);
        fflush(stdout);
        lo = o; l20 = a; l50 = b; l143 = d; l24 = e;
    }
}
