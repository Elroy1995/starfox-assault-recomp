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
#include "runtime.h"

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

int g_coop_setting; /* the start screen's "Story co-op" (runtime.c); SFA_COOP=0/1 wins */

static int coop_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("SFA_COOP") ? atoi(getenv("SFA_COOP")) != 0 : g_coop_setting;
    return on;
}
int coop_enabled(void) { return coop_on(); }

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
    c->r[5] = g_story_char2 >= 1 && g_story_char2 <= 3 ? (uint32_t)g_story_char2 : 0;
    (void)ch;
    c->r[6] = pos2;
    c->r[7] = rot2;
    c->r[8] = 0;
    g_coop_wing2 = 0;
    if (veh1 && part_on("FLIGHT")) {
        /* a flight part: m9 built player 1's Arwing with fn_80050F24(game info +0x188) and set port 0's +0x15 just
         * before; player 2 gets one of its own the same way */
        uint32_t r4 = c->r[4], r5 = c->r[5], r6 = c->r[6], r7 = c->r[7];
        c->r[3] = rd32(gi + 0x188);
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
    if (g_coop_p2 && g_coop_wing2 && rd32(0x802B2B04u) && part_on("CAM")) { /* camera 2 follows its Arwing */
        c->r[3] = 1;
        c->r[4] = g_coop_wing2;
        rt_call(c, 0x800433ECu); /* fn_800433EC(port, vehicle), as m9 does for port 0 */
        printf("[coop] camera 2 follows player 2's Arwing\n");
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
    int mission3 = stage < 64 && rd8(0x80223560u + stage * 0x14u) == 2 && part_on("M3SOLO");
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
void rt_hook_801751BC(Ctx *c) {
    static int on = -1;
    static uint32_t most;
    (void)c;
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
 * of display lists runs into garbage. With co-op on, the buffer is 8 MB in the top of the 32 MB the runtime maps,
 * which the game (told it has 24 MB) never uses: 4 MB a frame. */
int rt_skip_80174078(Ctx *c) {
    if (!coop_on() || !part_on("BIGDL")) return 0;
    uint32_t a = c->r[4], b = c->r[5], buf = 0x81800000u, size = 0x00800000u;
    memset(ppc_ram(buf), 0, size);
    c->r[3] = buf;
    c->r[4] = size;
    rt_call(c, 0x801750C4u); /* fn_801750C4(buffer, size): what fn_80174078 does with its allocation */
    c->r[3] = a;
    c->r[4] = b;
    rt_call(c, 0x801766C0u);
    c->r[3] = 1;
    printf("[coop] display-list buffer: %u MB at %08X (two halves, one frame each)\n", size >> 20, buf);
    fflush(stdout);
    return 1;
}
