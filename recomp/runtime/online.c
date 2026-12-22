/* online.c - Online in the game's own VS menu: an "Online" row under "4 Players" on the Number of Players screen,
 * and the room screens it opens (quick match, the public room list, making a room, joining by code, the room
 * itself), which talk to the room server through netplay.c.
 *
 * The row. The screen is the game's (module m2): three row pictures, a highlight drawn by fn_800A1160(0x1002002B,
 * 88, 96 + 57 * row) every frame, the cursor row in the byte at 0x802995F0 (0-2), and the row's description drawn
 * right after by fn_800A8774 (called 0x94 bytes after the highlight call). The game knows nothing of a fourth row:
 * the Online row is drawn over the picture (video_frame_overlay), and which row is chosen is ours. Moving down from
 * "4 Players" (or up from "2 Players", which the game turns into "4 Players") selects Online: the game's cursor
 * stays on row 2 while its highlight and description aren't drawn (skip hooks) and ours are. Up, down and A are
 * taken out of the game's input while they act on the Online row (PADRead calls online_pads first).
 *
 * The room screens. A on the Online row shows them over the paused game (video_overlay_show), like the story pilot
 * picker: the game thread waits in PADRead while online_run reads the controller and keyboard. Backing out returns
 * to the menu. When the room's host starts the match, every player's game restarts (updater_relaunch) with the
 * ticket the server gave it (SFA_ROOM=ticket, SFA_ROOM_TICKET): netplay needs every copy to start from the same
 * state, so each one boots afresh into the match, from the room's host's settings and memory card saves.
 *
 * The game connects to the project's room server (netplay.c ROOM_SERVER), whose address isn't shown; room_server= in
 * user/online.cfg (or SFA_ROOM_SERVER) can point it at
 * another one (room_server.py on a PC of your own). SFA_ONLINE=0 hides the row.
 *
 * Testing: SFA_MENU_DEBUG=1 logs the screen's draws and presses; SFA_ONLINE_KEYS=<keys> gives the restarted game
 * --auto-keys (video.c) (and SFA_ONLINE_DUMP=1 --dump-frames), SFA_ONLINE_ENV=K=V|K=V sets more for it,
 * SFA_ONLINE_NAME=<name> sets the player name. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL.h>
#include "funcs.h"
#include "runtime.h"
#include "gx.h"

void video_overlay_show(void (*fn)(int ww, int wh));
void video_frame_overlay(void (*fn)(int ww, int wh, float x, float y, float w, float h));
int vui_begin(void);
void vui_end(int ww, int wh);
void vui_rect(float x, float y, float w, float h, const float c[4]);
void vui_text(const char *t, float x, float y, float size, const float c[4], int bold);
float vui_text_w(const char *t, float size);
void vui_text_centered(const char *t, float cx, float y, float size, const float c[4], int bold);
void video_text_mode(int on);
int video_take_typed(char *out, int n);
void video_get_pad(int port, PadState *out);
void updater_relaunch(const char *const *args);
extern const char *g_boot_root;
extern int g_netplay;
int video_quitting(void);
int video_fullscreen(void);
void video_window_size(int *w, int *h);

static int menu_debug(void) {
    static int d = -1;
    if (d < 0) d = getenv("SFA_MENU_DEBUG") != NULL;
    return d;
}

/* ---- the Online row ------------------------------------------------------------------------------------- */
#define CURSOR_ROW 0x802995F0u
#define HILITE_ID 0x1002002Bu
static volatile Uint32 g_row_seen_ms; /* when the screen's highlight was last drawn */
static uint32_t g_row_seen_call;       /* PADRead call it was drawn after */
static uint32_t g_pad_calls;
static volatile int g_sel;             /* the Online row is chosen */
static uint32_t g_hilite_lr;           /* return address of the highlight call (the description's is +0x94) */

static int is_row_highlight(Ctx *c) {
    uint32_t row = rd8(CURSOR_ROW);
    return c->r[3] == HILITE_ID && c->r[4] == 88 && row < 3 && c->r[5] == 96 + 57 * row;
}

/* fn_800A1160(id, x, y): a menu picture. Skipped: the highlight while Online is chosen. */
int rt_skip_800A1160(Ctx *c) {
    { extern void coop_title_pic(Ctx *c); coop_title_pic(c); } /* coop.c: the title menu's CO-OP MODE row */
    if (!is_row_highlight(c)) return 0;
    g_row_seen_ms = SDL_GetTicks();
    g_row_seen_call = g_pad_calls;
    g_hilite_lr = c->lr;
    if (menu_debug()) printf("[menu] row highlight, row %u%s\n", rd8(CURSOR_ROW), g_sel ? " (Online chosen)" : "");
    return g_sel && !g_netplay;
}
/* fn_800A8774(text, ...): draws a menu text. Skipped: the row's description while Online is chosen. */
int rt_skip_800A8774(Ctx *c) {
    return g_sel && g_hilite_lr && c->lr == g_hilite_lr + 0x94 && g_pad_calls - g_row_seen_call <= 1;
}

static int screen_shown(void) { return !g_netplay && g_pad_calls - g_row_seen_call <= 3 && g_row_seen_call; }

/* game coordinates (640 x 448) to the window */
static float g_fx, g_fy, g_fw, g_fh;
#define GX(v) (g_fx + (v) * g_fw / 640.0f)
#define GY(v) (g_fy + (v) * g_fh / 448.0f)
static void rgb(float c[4], int r, int g, int b, float a) { c[0] = r / 255.0f; c[1] = g / 255.0f; c[2] = b / 255.0f; c[3] = a; }
static void frame_box(float x, float y, float w, float h, float t, const float c[4]) {
    vui_rect(x, y, w, t, c);
    vui_rect(x, y + h - t, w, t, c);
    vui_rect(x, y, t, h, c);
    vui_rect(x + w - t, y, t, h, c);
}

/* drawn over every presented game frame (render thread): the row while the screen is up */
/* the seamless start (netplay.c): the game runs to Select Stage behind this, as fast as it can */
int netplay_starting(void);
int netplay_local_port(void);
static void draw_starting(int ww, int wh, int st) {
    float bg[4], white[4], muted[4], line[4];
    rgb(bg, 6, 12, 22, 1);
    rgb(white, 255, 255, 255, 1);
    rgb(muted, 150, 170, 190, 1);
    rgb(line, 52, 88, 134, 1);
    vui_rect(0, 0, (float)ww, (float)wh, bg);
    float s = wh / 720.0f, cx = ww / 2.0f, cy = wh * 0.40f;
    vui_text_centered(st == 3 ? "LEAVING THE MATCH" : "STARTING THE MATCH", cx, cy, 46 * s, white, 1);
    vui_rect(cx - 220 * s, cy + 66 * s, 440 * s, 2 * s, line);
    char sub[96];
    int me = netplay_local_port();
    snprintf(sub, sizeof sub, "%s", st == 3 ? "Back to the Online menu" : st == 2 ? "Waiting for the other players" : "Heading to the stage select");
    int dots = (int)(SDL_GetTicks() / 400 % 4);
    for (int i = 0; i < dots; i++) strcat(sub, ".");
    vui_text_centered(sub, cx, cy + 92 * s, 26 * s, muted, 0);
    if (me >= 0) {
        char who[48];
        snprintf(who, sizeof who, "You're player %d", me + 1);
        vui_text_centered(who, cx, cy + 140 * s, 22 * s, muted, 0);
    }
}
/* the question when leaving a match (netplay.c: Back / Escape) */
int netplay_leaving(void);
int netplay_back_ready(void);
static void draw_leaving(int ww, int wh, int who) {
    float shade[4], box[4], edge[4], white[4], muted[4];
    rgb(shade, 0, 0, 0, 0.55f);
    rgb(box, 10, 20, 36, 0.96f);
    rgb(edge, 52, 88, 134, 1);
    rgb(white, 255, 255, 255, 1);
    rgb(muted, 160, 180, 200, 1);
    vui_rect(0, 0, (float)ww, (float)wh, shade);
    float s = wh / 720.0f, bw = 520 * s, bh = 210 * s, bx = (ww - bw) / 2, by = (wh - bh) / 2;
    vui_rect(bx - 2 * s, by - 2 * s, bw + 4 * s, bh + 4 * s, edge);
    vui_rect(bx, by, bw, bh, box);
    vui_text_centered("LEAVE THE MATCH?", ww / 2.0f, by + 34 * s, 36 * s, white, 1);
    vui_text_centered(who == 2 ? "The match goes on: only the host can pause it." : "The others keep playing without you.",
                      ww / 2.0f, by + 96 * s, 22 * s, muted, 0);
    vui_text_centered("A: Leave        B: Keep playing", ww / 2.0f, by + 146 * s, 26 * s, white, 1);
}
/* (netplay.c) leaving a match: the game starts again as usual, out of the room */
void online_leave_restart(void) {
    SDL_setenv("SFA_ROOM", "", 1);
    SDL_setenv("SFA_ROOM_TICKET", "", 1);
    SDL_setenv("SFA_ROOM_BACK", "1", 1);       /* netplay.c: straight back to the Online menu, */
    SDL_setenv("SFA_DETERMINISTIC", "1", 1);   /* running fast there behind the screen (deterministic time) */
    const char *args[6];
    int n = 0;
    args[n++] = "sfa";
    args[n++] = "--play";
    static char winsize[48];
    if (video_fullscreen()) args[n++] = "--fullscreen";
    else {
        int w, h;
        video_window_size(&w, &h);
        snprintf(winsize, sizeof winsize, "--window=%dx%d", w, h);
        args[n++] = winsize;
    }
    if (g_boot_root) args[n++] = g_boot_root;
    args[n] = NULL;
    updater_relaunch(args);
}

/* (netplay.c, before the game boots) the starting screen from the very first frame */
static void draw_row(int ww, int wh, float x, float y, float w, float h);
void online_starting_screen(void) { video_frame_overlay(draw_row); }

static void draw_row(int ww, int wh, float x, float y, float w, float h) {
    int st = netplay_starting();
    if (st) {
        if (vui_begin()) { draw_starting(ww, wh, st); vui_end(ww, wh); }
        return;
    }
    int lv = g_netplay ? netplay_leaving() : 0;
    if (lv) {
        if (vui_begin()) { draw_leaving(ww, wh, lv); vui_end(ww, wh); }
        return;
    }
    if (g_netplay || SDL_GetTicks() - g_row_seen_ms > 120) return;
    if (!vui_begin()) return;
    g_fx = x; g_fy = y; g_fw = w; g_fh = h;
    float outer[4], inner[4], black[4], white[4], grey[4];
    if (g_sel) rgb(outer, 52, 88, 134, 1); else rgb(outer, 24, 45, 54, 1);
    rgb(inner, 98, 98, 98, 1);
    rgb(black, 0, 0, 0, 1);
    rgb(white, 255, 255, 255, 1);
    rgb(grey, 150, 160, 170, 1);
    float y0 = 266, rh = 40;
    float t = (g_sel ? 6.0f : 3.0f) * g_fh / 448.0f;
    vui_rect(GX(89), GY(y0), GX(551) - GX(89), GY(y0 + rh) - GY(y0), outer);
    vui_rect(GX(89) + t, GY(y0) + t, GX(551) - GX(89) - 2 * t, GY(y0 + rh) - GY(y0) - 2 * t, inner);
    vui_rect(GX(101), GY(y0 + 5), GX(539) - GX(101), GY(y0 + rh - 5) - GY(y0 + 5), black);
    float sz = 23 * g_fh / 448.0f;
    vui_text("Online", GX(112), GY(y0 + rh / 2) - sz * 0.62f, sz, white, 1);
    float ssz = 14 * g_fh / 448.0f;
    const char *hint = "Rooms  -  Quick Match  -  Codes";
    vui_text(hint, GX(526) - vui_text_w(hint, ssz), GY(y0 + rh / 2) - ssz * 0.6f, ssz, grey, 0);
    if (g_sel) {
        float dsz = 17 * g_fh / 448.0f;
        vui_text("Play over the internet: Quick Match, the room list,", GX(22), GY(352), dsz, white, 0);
        vui_text("or a private room with a code for friends.", GX(22), GY(374), dsz, white, 0);
    }
    vui_end(ww, wh);
}

/* ---- the room screens ----------------------------------------------------------------------------------- */
enum { S_CONNECT, S_HOME, S_BROWSE, S_CREATE, S_CODE, S_NAME, S_WAIT, S_LOBBY, S_STARTING, S_FAIL, S_SERVER };
#define NHOME 5 /* (the server's address isn't shown or asked: user/online.cfg room_server= for one of your own) */
static const char *const k_home[NHOME] = {"Quick Match", "Browse Rooms", "Create Room", "Join with Code", "Name"};
static const char k_server_chars[] = "0123456789.:abcdefghijklmnopqrstuvwxyz-";
#define SERVER_LEN 60
static const char k_code_chars[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
static const char k_name_chars[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.";
#define NAME_LEN 12

typedef struct {
    int screen, sel, back_to;
    int pub, maxp;
    char code[6];
    int pos;
    char name[NAME_LEN + 1], edit[NAME_LEN + 1];
    char server[SERVER_LEN + 1], sedit[SERVER_LEN + 1]; /* the room server's address, and while it's edited */
    char msg[160];
    Uint32 msg_until;
    NetRooms nr;
} OnlineUi;
static OnlineUi g_ui;
static SDL_mutex *g_ui_lock;

static void ui_msg(OnlineUi *u, const char *m) {
    snprintf(u->msg, sizeof u->msg, "%s", m);
    u->msg_until = SDL_GetTicks() + 4500;
}

/* the player name and the room server's address, kept in user/online.cfg (SFA_ONLINE_NAME and SFA_ROOM_SERVER win).
 * The address is kept only when it isn't the project's own server, as room_server= (test builds before the server
 * was online kept a home-network address as server=, which is no longer read). */
const char *netplay_room_default_server(void);
static void load_cfg(char *name, char *server) {
    name[0] = server[0] = 0;
    FILE *f = fopen("user/online.cfg", "r");
    char line[160];
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "name=", 5)) snprintf(name, NAME_LEN + 1, "%s", line + 5);
        if (!strncmp(line, "room_server=", 12)) snprintf(server, SERVER_LEN + 1, "%s", line + 12);
    }
    if (f) fclose(f);
    const char *e = getenv("SFA_ONLINE_NAME");
    if (e && *e) snprintf(name, NAME_LEN + 1, "%s", e);
    e = getenv("SFA_ROOM_SERVER");
    if (e && *e) snprintf(server, SERVER_LEN + 1, "%s", e);
    if (!server[0]) snprintf(server, SERVER_LEN + 1, "%s", netplay_room_default_server());
    if (!name[0]) snprintf(name, NAME_LEN + 1, "Pilot%04u", (unsigned)(SDL_GetPerformanceCounter() % 10000));
}
static void save_cfg(const char *name, const char *server) {
    FILE *f = fopen("user/online.cfg", "w");
    if (!f) return;
    fprintf(f, "name=%s\n", name);
    if (strcmp(server, netplay_room_default_server())) fprintf(f, "room_server=%s\n", server);
    fclose(f);
}

static void trim_name(char *s) {
    size_t n = strlen(s);
    while (n && s[n - 1] == ' ') s[--n] = 0;
    size_t i = 0;
    while (s[i] == ' ') i++;
    memmove(s, s + i, strlen(s + i) + 1);
}

/* the controller (and keyboard) as presses: buttons as edges, directions repeating while held */
#define B_LEFT 0x1
#define B_RIGHT 0x2
#define B_DOWN 0x4
#define B_UP 0x8
#define B_A 0x100
#define B_B 0x200
#define B_X 0x400
#define B_Y 0x800
#define B_START 0x1000
static uint32_t g_in_prev;
static Uint32 g_in_since[4], g_in_next[4];
static uint32_t read_presses(void) {
    PadState p;
    video_get_pad(0, &p);
    uint32_t cur = p.buttons;
    if (p.stick_x < -60) cur |= B_LEFT;
    if (p.stick_x > 60) cur |= B_RIGHT;
    if (p.stick_y < -60) cur |= B_DOWN;
    if (p.stick_y > 60) cur |= B_UP;
    uint32_t pressed = cur & ~g_in_prev;
    Uint32 now = SDL_GetTicks();
    for (int d = 0; d < 4; d++) {
        uint32_t bit = 1u << d;
        if (pressed & bit) { g_in_since[d] = now; g_in_next[d] = now + 500; }
        else if ((cur & bit) && now >= g_in_next[d]) { pressed |= bit; g_in_next[d] = now + 110; }
    }
    g_in_prev = cur;
    return pressed;
}

static void spin(char *s, int pos, int len, const char *chars, int dir) {
    int n = (int)strlen(chars);
    while ((int)strlen(s) < len) strcat(s, " ");
    const char *at = strchr(chars, s[pos]);
    int i = at ? (int)(at - chars) : 0;
    s[pos] = chars[((i + dir) % n + n) % n];
}

static void relaunch(const char *ticket) {
    static char env_ticket[160];
    const char *server = g_ui.server[0] ? g_ui.server : NULL;
    printf("[online] the match is starting: restarting the game with ticket %s\n", ticket);
    SDL_setenv("SFA_ROOM", "ticket", 1);
    SDL_setenv("SFA_ROOM_TICKET", ticket, 1);
    SDL_setenv("SFA_ROOM_NAME", g_ui.name, 1);
    if (server) SDL_setenv("SFA_ROOM_SERVER", server, 1);
    snprintf(env_ticket, sizeof env_ticket, "%s", ticket);
    static char keys[4200];
    const char *args[10];
    int n = 0;
    args[n++] = "sfa";
    args[n++] = "--play";
    static char winsize[48];
    if (video_fullscreen()) args[n++] = "--fullscreen"; /* the window as it is */
    else {
        int w, h;
        video_window_size(&w, &h);
        snprintf(winsize, sizeof winsize, "--window=%dx%d", w, h);
        args[n++] = winsize;
    }
    const char *k = getenv("SFA_ONLINE_KEYS");
    if (k) {
        snprintf(keys, sizeof keys, "--auto-keys=%s", k);
        args[n++] = keys;
        if (getenv("SFA_ONLINE_DUMP")) args[n++] = "--dump-frames";
    }
    const char *extra = getenv("SFA_ONLINE_ENV"); /* (testing) more settings for the restarted game: K=V|K=V */
    if (extra) {
        static char buf[1024];
        snprintf(buf, sizeof buf, "%s", extra);
        for (char *kv = strtok(buf, ";|"); kv; kv = strtok(NULL, ";|")) {
            char *eq = strchr(kv, '=');
            if (eq) { *eq = 0; SDL_setenv(kv, eq + 1, 1); }
        }
    }
    if (g_boot_root) args[n++] = g_boot_root;
    args[n] = NULL;
    updater_relaunch(args);
}

/* the screens, drawn over the paused game (render thread) */
static void draw_online(int ww, int wh) {
    if (!vui_begin()) return;
    OnlineUi u;
    SDL_LockMutex(g_ui_lock);
    u = g_ui;
    SDL_UnlockMutex(g_ui_lock);
    float s = wh / 720.0f, cx = ww / 2.0f;
    if (ww / 1280.0f < s) s = ww / 1280.0f;
    float dim[4], panel[4], card[4], accent[4], edge[4], white[4], muted[4], faint[4], warn[4], good[4];
    rgb(dim, 0, 0, 0, 0.62f);
    rgb(panel, 14, 20, 38, 0.95f);
    rgb(card, 28, 38, 66, 1);
    rgb(accent, 64, 120, 255, 1);
    rgb(edge, 115, 166, 255, 1);
    rgb(white, 240, 245, 255, 1);
    rgb(muted, 158, 173, 209, 1);
    rgb(faint, 115, 128, 158, 1);
    rgb(warn, 255, 150, 90, 1);
    rgb(good, 120, 220, 150, 1);
    float okay[4], bad[4]; /* a ping's color: good under 100 ms, okay under 250, bad above (it slows a match down) */
    rgb(okay, 240, 210, 100, 1);
    rgb(bad, 255, 95, 95, 1);
#define PING_COLOR(ms) ((ms) <= 0 ? muted : (ms) < 100 ? good : (ms) < 250 ? okay : bad)
    vui_rect(0, 0, (float)ww, (float)wh, dim);
    float pw = 900 * s, ph = 540 * s, px = cx - pw / 2, py = wh / 2.0f - ph / 2;
    vui_rect(px, py, pw, ph, panel);
    vui_rect(px, py, pw, 4 * s, accent);
    vui_text("ONLINE", px + 36 * s, py + 26 * s, 17 * s, muted, 0);
    char top[96];
    if (u.nr.state >= 2) snprintf(top, sizeof top, "%s   -   %d ms", u.name, u.nr.my_ping);
    else snprintf(top, sizeof top, "%s", u.name);
    vui_text(top, px + pw - 36 * s - vui_text_w(top, 17 * s), py + 26 * s, 17 * s, muted, 0);
    const char *title = "";
    switch (u.screen) {
    case S_CONNECT: title = "Connecting"; break;
    case S_HOME: title = "Play online"; break;
    case S_BROWSE: title = "Open rooms"; break;
    case S_CREATE: title = "Create a room"; break;
    case S_CODE: title = "Join with a code"; break;
    case S_NAME: title = "Your name"; break;
    case S_WAIT: title = "Finding a room"; break;
    case S_LOBBY: title = u.nr.slot == 0 ? "Your room" : "Room"; break;
    case S_STARTING: title = "Starting the match"; break;
    case S_FAIL: title = "Can't connect"; break;
    case S_SERVER: title = "Room server"; break;
    }
    vui_text(title, px + 36 * s, py + 52 * s, 38 * s, white, 1);
    float lx = px + 36 * s, lw = pw - 72 * s, ly = py + 120 * s, rh = 52 * s, gap = 10 * s;
    const char *help = "";
    char line[200];
    switch (u.screen) {
    case S_CONNECT:
        vui_text("Reaching the room server...", lx, ly + 10 * s, 24 * s, muted, 0);
        help = "B  back";
        break;
    case S_FAIL: {
        (void)line;
        vui_text("Couldn't reach the online service.", lx, ly - 6 * s, 24 * s, warn, 0);
        vui_text("Check this device's internet connection, then try again.", lx, ly + 30 * s, 19 * s, muted, 0);
        const char *items[2] = {"Try again", "Back to the menu"};
        for (int i = 0; i < 2; i++) {
            float y = ly + 104 * s + i * (rh + gap);
            int on = i == u.sel;
            if (on) vui_rect(lx - 3 * s, y - 3 * s, lw + 6 * s, rh + 6 * s, edge);
            vui_rect(lx, y, lw, rh, on ? accent : card);
            vui_text(items[i], lx + 22 * s, y + rh / 2 - 14 * s, 26 * s, white, on);
        }
        help = "A  choose        B  back to the menu";
        u.msg_until = 0;
        break;
    }
    case S_HOME:
        rh = 46 * s;
        gap = 8 * s;
        for (int i = 0; i < NHOME; i++) {
            float y = ly + i * (rh + gap);
            int on = i == u.sel;
            if (on) vui_rect(lx - 3 * s, y - 3 * s, lw + 6 * s, rh + 6 * s, edge);
            vui_rect(lx, y, lw, rh, on ? accent : card);
            vui_text(k_home[i], lx + 22 * s, y + rh / 2 - 14 * s, 26 * s, on || i < 4 ? white : muted, on);
            const char *side = i == 0 ? "Join an open room, or open one" : i == 1 ? "Public rooms, lowest ping first"
                             : i == 2 ? "Public or private, 2-4 players" : i == 3 ? "A friend's private room" : u.name;
            vui_text(side, lx + lw - 22 * s - vui_text_w(side, 19 * s), y + rh / 2 - 10 * s, 19 * s, on ? white : muted, 0);
        }
        help = "A  choose        B  back to the menu";
        break;
    case S_BROWSE:
        if (!u.nr.nrooms) {
            vui_text("No open rooms right now.", lx, ly + 10 * s, 24 * s, muted, 0);
            vui_text("Create one, or use Quick Match to open one others can join.", lx, ly + 48 * s, 20 * s, faint, 0);
        }
        for (int i = 0, first = u.sel > 5 ? u.sel - 5 : 0; i < 6 && first + i < u.nr.nrooms; i++) {
            const NetRoomInfo *r = &u.nr.rooms[first + i];
            float y = ly + i * (rh + gap);
            int on = first + i == u.sel;
            if (on) vui_rect(lx - 3 * s, y - 3 * s, lw + 6 * s, rh + 6 * s, edge);
            vui_rect(lx, y, lw, rh, on ? accent : card);
            snprintf(line, sizeof line, "%s's room", r->host);
            vui_text(line, lx + 22 * s, y + rh / 2 - 14 * s, 26 * s, white, on);
            snprintf(line, sizeof line, "%d / %d players     ", r->players, r->max);
            char pms[32];
            snprintf(pms, sizeof pms, "~%d ms", r->ping + u.nr.my_ping);
            float pw2 = vui_text_w(pms, 19 * s), x2 = lx + lw - 22 * s - pw2;
            vui_text(pms, x2, y + rh / 2 - 10 * s, 19 * s, PING_COLOR(r->ping + u.nr.my_ping), 0);
            vui_text(line, x2 - vui_text_w(line, 19 * s), y + rh / 2 - 10 * s, 19 * s, on ? white : muted, 0);
        }
        help = "A  join        B  back";
        break;
    case S_CREATE: {
        const char *labels[3] = {"Who can join", "Players", "Create"};
        for (int i = 0; i < 3; i++) {
            float y = ly + i * (rh + gap);
            int on = i == u.sel;
            if (on) vui_rect(lx - 3 * s, y - 3 * s, lw + 6 * s, rh + 6 * s, edge);
            vui_rect(lx, y, lw, rh, on ? accent : card);
            vui_text(labels[i], lx + 22 * s, y + rh / 2 - 14 * s, 26 * s, white, on);
            if (i == 0) snprintf(line, sizeof line, "<  %s  >", u.pub ? "Anyone (public)" : "Friends with the code");
            else if (i == 1) snprintf(line, sizeof line, "<  %d  >", u.maxp);
            else line[0] = 0;
            vui_text(line, lx + lw - 22 * s - vui_text_w(line, 22 * s), y + rh / 2 - 12 * s, 22 * s, white, 0);
        }
        help = "Left / Right  change        A  create        B  back";
        break;
    }
    case S_CODE:
    case S_NAME: {
        int len = u.screen == S_CODE ? 5 : NAME_LEN;
        const char *txt = u.screen == S_CODE ? u.code : u.edit;
        float bw = (u.screen == S_CODE ? 70 : 46) * s, bh = 76 * s, g2 = 8 * s;
        float bx = cx - (len * bw + (len - 1) * g2) / 2, by = ly + 20 * s;
        for (int i = 0; i < len; i++) {
            float x = bx + i * (bw + g2);
            int on = i == u.pos;
            if (on) vui_rect(x - 3 * s, by - 3 * s, bw + 6 * s, bh + 6 * s, edge);
            vui_rect(x, by, bw, bh, on ? accent : card);
            char ch[2] = {i < (int)strlen(txt) ? txt[i] : ' ', 0};
            if (ch[0] != ' ') vui_text_centered(ch, x + bw / 2, by + bh / 2 - 20 * s, 40 * s, white, 1);
            else if (!on) vui_text_centered("_", x + bw / 2, by + bh / 2 - 20 * s, 40 * s, faint, 0);
        }
        vui_text_centered(u.screen == S_CODE ? "Type the code, or Up / Down to pick each letter" :
                          "Type a name, or Up / Down to pick each letter", cx, by + bh + 30 * s, 20 * s, muted, 0);
        help = u.screen == S_CODE ? "A  join        B  back" : "A  save        B  back";
        break;
    }
    case S_SERVER: {
        vui_text("Only to play on a room server of your own (room_server.py): its address, as it shows when it starts.",
                 lx, ly, 20 * s, muted, 0);
        vui_text("Leave it empty for the game's own server.", lx, ly + 30 * s, 20 * s, faint, 0);
        float fy = ly + 80 * s, fh = 70 * s;
        vui_rect(lx - 3 * s, fy - 3 * s, lw + 6 * s, fh + 6 * s, edge);
        vui_rect(lx, fy, lw, fh, card);
        float tsz = 34 * s, tx = lx + 22 * s, ty = fy + fh / 2 - 18 * s;
        char before[SERVER_LEN + 1];
        snprintf(before, sizeof before, "%.*s", u.pos, u.sedit);
        vui_text(u.sedit, tx, ty, tsz, white, 1);
        float cx2 = tx + vui_text_w(before, tsz);
        if ((SDL_GetTicks() / 450) % 2) vui_rect(cx2, ty - 2 * s, 3 * s, tsz + 6 * s, edge);
        vui_text("Type it (Steam Deck: STEAM + X shows the keyboard), or Up / Down to pick each character", lx,
                 fy + fh + 26 * s, 19 * s, muted, 0);
        help = "A  save and connect        B  back";
        break;
    }
    case S_WAIT:
        vui_text("Looking...", lx, ly + 10 * s, 24 * s, muted, 0);
        help = "B  cancel";
        break;
    case S_STARTING:
        vui_text("Everyone's in. The game restarts into the match:", lx, ly + 10 * s, 24 * s, white, 0);
        vui_text("this takes a few seconds.", lx, ly + 44 * s, 24 * s, white, 0);
        help = "";
        break;
    case S_LOBBY: {
        if (u.nr.pub) snprintf(line, sizeof line, "Public room  -  code %s  -  %d of %d players", u.nr.code, u.nr.n, u.nr.max);
        else snprintf(line, sizeof line, "Private room  -  %d of %d players  -  share the code:", u.nr.n, u.nr.max);
        vui_text(line, lx, ly - 4 * s, 20 * s, muted, 0);
        if (!u.nr.pub) vui_text(u.nr.code, lx + vui_text_w(line, 20 * s) + 14 * s, ly - 14 * s, 34 * s, good, 1);
        int host = u.nr.slot == 0;
        float y0 = ly + 40 * s;
        for (int i = 0; i < u.nr.max && i < 4; i++) {
            float y = y0 + i * (rh + gap);
            int on = host && i > 0 && i < u.nr.n && u.sel == i;
            if (on) vui_rect(lx - 3 * s, y - 3 * s, lw + 6 * s, rh + 6 * s, edge);
            vui_rect(lx, y, lw, rh, on ? accent : card);
            if (i < u.nr.n) {
                snprintf(line, sizeof line, "%d.  %s%s", i + 1, u.nr.names[i], i == u.nr.slot ? "  (you)" : "");
                vui_text(line, lx + 22 * s, y + rh / 2 - 14 * s, 26 * s, white, i == u.nr.slot);
                int pm = u.nr.pings[i];
                if (on) snprintf(line, sizeof line, "A  remove from the room");
                else if (pm >= 250) snprintf(line, sizeof line, "%sslow connection   %d ms", i == 0 ? "host   " : "", pm);
                else if (pm > 0) snprintf(line, sizeof line, "%s%d ms", i == 0 ? "host   " : "", pm);
                else snprintf(line, sizeof line, "%s...", i == 0 ? "host   " : "");
                vui_text(line, lx + lw - 22 * s - vui_text_w(line, 19 * s), y + rh / 2 - 10 * s, 19 * s,
                         on ? white : PING_COLOR(pm), 0);
            } else {
                vui_text("Waiting for a player...", lx + 22 * s, y + rh / 2 - 12 * s, 22 * s, faint, 0);
            }
        }
        if (host) {
            float y = y0 + 4 * (rh + gap) + 8 * s;
            int on = u.sel == 0, ready = u.nr.n >= 2;
            float bw = 300 * s;
            if (on) vui_rect(lx - 3 * s, y - 3 * s, bw + 6 * s, rh + 6 * s, edge);
            vui_rect(lx, y, bw, rh, on && ready ? accent : card);
            vui_text_centered(ready ? "Start the match" : "Start (needs 2 players)", lx + bw / 2, y + rh / 2 - 13 * s, 24 * s,
                              ready ? white : faint, on && ready);
            help = "A  choose        B  leave the room";
        } else {
            vui_text("Waiting for the host to start the match.", lx, y0 + 4 * (rh + gap) + 18 * s, 22 * s, muted, 0);
            help = "B  leave the room";
        }
        break;
    }
    }
    if (u.msg_until && SDL_GetTicks() < u.msg_until) vui_text_centered(u.msg, cx, py + ph - 78 * s, 21 * s, warn, 0);
    vui_text_centered(help, cx, py + ph - 40 * s, 18 * s, faint, 0);
    vui_end(ww, wh);
}

/* runs the screens until the player backs out (or the game restarts into a match) */
static void online_run(void) {
    if (!g_ui_lock) g_ui_lock = SDL_CreateMutex();
    OnlineUi u;
    memset(&u, 0, sizeof u);
    load_cfg(u.name, u.server);
    u.pub = 1;
    u.maxp = 4;
    u.screen = S_CONNECT;
    const char *note = getenv("SFA_ROOM_NOTE"); /* netplay.c: why the last match ended for this game */
    if (note && *note) {
        ui_msg(&u, note);
        u.msg_until = SDL_GetTicks() + 9000;
        SDL_setenv("SFA_ROOM_NOTE", "", 1);
    }
    unsigned seen_err = 0;
    Uint32 listed_at = 0, started_at = 0;
    if (u.server[0]) {
        netplay_room_set_server(u.server);
        netplay_room_connect(u.name);
    } else { /* no server yet: ask for it first */
        snprintf(u.sedit, sizeof u.sedit, "%s", "");
        u.pos = 0;
        u.screen = S_SERVER;
        u.back_to = -1;
        video_text_mode(1);
    }
    SDL_LockMutex(g_ui_lock);
    g_ui = u;
    SDL_UnlockMutex(g_ui_lock);
    video_overlay_show(draw_online);
    g_in_prev = 0xFFFFFFFFu; /* what's held now (A) doesn't count */
    printf("[online] room screens open\n");
    fflush(stdout);
    for (int done = 0; !done && !video_quitting();) {
        netplay_room_get(&u.nr);
        uint32_t in = read_presses();
        char typed[64];
        video_take_typed(typed, sizeof typed);
        if (u.nr.error_serial != seen_err) {
            seen_err = u.nr.error_serial;
            ui_msg(&u, u.nr.error);
            if (u.screen == S_WAIT) u.screen = u.back_to;
            if (u.screen == S_LOBBY && u.nr.state == 2) { u.screen = S_HOME; u.sel = 0; }
        }
        if (u.nr.state == -1 && u.screen != S_FAIL && u.screen != S_SERVER) { /* (the address can be changed meanwhile) */
            u.screen = S_FAIL;
            u.sel = 0;
            video_text_mode(0);
        }
        if (u.nr.state == 5 && u.screen != S_STARTING) {
            u.screen = S_STARTING;
            started_at = SDL_GetTicks();
        }
        int prev_screen = u.screen;
        switch (u.screen) {
        case S_CONNECT:
            if (u.nr.state >= 2) { u.screen = S_HOME; u.sel = 0; }
            if (in & B_B) done = 1;
            break;
        case S_FAIL:
            if (in & (B_UP | B_DOWN)) u.sel = !u.sel;
            if ((in & B_A) && u.sel == 0) { netplay_room_connect(u.name); u.screen = S_CONNECT; }
            if ((in & B_A) && u.sel == 1) done = 1;
            if (in & B_B) done = 1;
            break;
        case S_SERVER: {
            int L = (int)strlen(u.sedit);
            for (char *t = typed; *t; t++) {
                L = (int)strlen(u.sedit);
                if (*t == '\b') {
                    if (u.pos > 0) { memmove(u.sedit + u.pos - 1, u.sedit + u.pos, (size_t)(L - u.pos + 1)); u.pos--; }
                    continue;
                }
                char ch = *t;
                if (ch >= 'A' && ch <= 'Z') ch = (char)(ch + 32);
                if (!strchr(k_server_chars, ch) || !ch || L >= SERVER_LEN) continue;
                memmove(u.sedit + u.pos + 1, u.sedit + u.pos, (size_t)(L - u.pos + 1));
                u.sedit[u.pos++] = ch;
            }
            L = (int)strlen(u.sedit);
            if ((in & B_LEFT) && u.pos > 0) u.pos--;
            if ((in & B_RIGHT) && u.pos < L) u.pos++;
            if (in & (B_UP | B_DOWN)) { /* pick the character at the caret (a new one at the end) */
                if (u.pos == L && L < SERVER_LEN) { u.sedit[L] = '0'; u.sedit[L + 1] = 0; if (in & B_DOWN) u.sedit[L] = '-'; }
                else {
                    const char *at = strchr(k_server_chars, u.sedit[u.pos]);
                    int n = (int)strlen(k_server_chars), i = at ? (int)(at - k_server_chars) : 0;
                    u.sedit[u.pos] = k_server_chars[((i + ((in & B_UP) ? 1 : -1)) % n + n) % n];
                }
            }
            if (in & B_B) {
                video_text_mode(0);
                if (u.back_to < 0) done = 1;
                else { u.screen = u.back_to; u.sel = u.back_to == S_FAIL ? 1 : 5; }
            }
            if (in & B_A) {
                if (!u.sedit[0]) snprintf(u.sedit, sizeof u.sedit, "%s", netplay_room_default_server()); /* empty: the game's own */
                video_text_mode(0);
                snprintf(u.server, sizeof u.server, "%s", u.sedit);
                save_cfg(u.name, u.server);
                netplay_room_disconnect();
                netplay_room_set_server(u.server);
                netplay_room_connect(u.name);
                u.screen = S_CONNECT;
            }
            break;
        }
        case S_HOME:
            if (in & B_UP) u.sel = (u.sel + NHOME - 1) % NHOME;
            if (in & B_DOWN) u.sel = (u.sel + 1) % NHOME;
            if (in & B_B) done = 1;
            if (in & B_A) {
                if (u.sel == 0) { netplay_room_quick(); u.back_to = S_HOME; u.screen = S_WAIT; }
                else if (u.sel == 1) { netplay_room_list(); listed_at = SDL_GetTicks(); u.screen = S_BROWSE; u.sel = 0; }
                else if (u.sel == 2) { u.screen = S_CREATE; u.sel = 0; }
                else if (u.sel == 3) { memset(u.code, 0, sizeof u.code); u.pos = 0; u.screen = S_CODE; video_text_mode(1); }
                else { snprintf(u.edit, sizeof u.edit, "%s", u.name); u.pos = 0; u.screen = S_NAME; video_text_mode(1); }
            }
            break;
        case S_BROWSE:
            if (SDL_GetTicks() - listed_at > 3000) { netplay_room_list(); listed_at = SDL_GetTicks(); }
            if (u.nr.nrooms && (in & B_UP)) u.sel = (u.sel + u.nr.nrooms - 1) % u.nr.nrooms;
            if (u.nr.nrooms && (in & B_DOWN)) u.sel = (u.sel + 1) % u.nr.nrooms;
            if (u.sel >= u.nr.nrooms) u.sel = u.nr.nrooms ? u.nr.nrooms - 1 : 0;
            if ((in & B_A) && u.nr.nrooms) { netplay_room_join(u.nr.rooms[u.sel].code); u.back_to = S_BROWSE; u.screen = S_WAIT; }
            if (in & B_B) { u.screen = S_HOME; u.sel = 1; }
            break;
        case S_CREATE:
            if (in & B_UP) u.sel = (u.sel + 2) % 3;
            if (in & B_DOWN) u.sel = (u.sel + 1) % 3;
            if (in & (B_LEFT | B_RIGHT)) {
                int d = (in & B_RIGHT) ? 1 : -1;
                if (u.sel == 0) u.pub = !u.pub;
                if (u.sel == 1) u.maxp = 2 + ((u.maxp - 2 + d + 3) % 3);
            }
            if (in & B_A) {
                if (u.sel < 2) u.sel = 2;
                else { netplay_room_create(u.pub, u.maxp); u.back_to = S_CREATE; u.screen = S_WAIT; }
            }
            if (in & B_B) { u.screen = S_HOME; u.sel = 2; }
            break;
        case S_CODE:
        case S_NAME: {
            int code = u.screen == S_CODE, len = code ? 5 : NAME_LEN;
            char *txt = code ? u.code : u.edit;
            const char *chars = code ? k_code_chars : k_name_chars;
            for (char *t = typed; *t; t++) {
                if (*t == '\b') {
                    if (u.pos > 0 && (u.pos >= (int)strlen(txt) || txt[u.pos] == ' ')) u.pos--;
                    if (u.pos < (int)strlen(txt)) { txt[u.pos] = ' '; }
                    continue;
                }
                char ch = *t;
                if (code) {
                    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
                    if (ch == 'O') ch = '0';
                    if (ch == '0') continue; /* codes have no 0/O or 1/I */
                }
                if (!strchr(chars, ch) || ch == 0) continue;
                while ((int)strlen(txt) < len) strcat(txt, " ");
                txt[u.pos] = ch;
                if (u.pos < len - 1) u.pos++;
            }
            if (in & B_LEFT) u.pos = (u.pos + len - 1) % len;
            if (in & B_RIGHT) u.pos = (u.pos + 1) % len;
            if (in & B_UP) spin(txt, u.pos, len, chars, 1);
            if (in & B_DOWN) spin(txt, u.pos, len, chars, -1);
            if (in & B_B) { video_text_mode(0); u.screen = S_HOME; u.sel = code ? 3 : 4; }
            if (in & B_A) {
                if (code) {
                    char c5[6];
                    snprintf(c5, sizeof c5, "%s", u.code);
                    if (strlen(c5) == 5 && !strchr(c5, ' ')) {
                        video_text_mode(0);
                        netplay_room_join(c5);
                        u.back_to = S_CODE;
                        u.screen = S_WAIT;
                    } else {
                        ui_msg(&u, "A room code has 5 letters and numbers");
                    }
                } else {
                    char nm[NAME_LEN + 1];
                    snprintf(nm, sizeof nm, "%s", u.edit);
                    trim_name(nm);
                    if (nm[0]) {
                        snprintf(u.name, sizeof u.name, "%s", nm);
                        save_cfg(u.name, u.server);
                        ui_msg(&u, "Your name is saved: it shows from the next room on");
                    }
                    video_text_mode(0);
                    u.screen = S_HOME;
                    u.sel = 4;
                }
            }
            break;
        }
        case S_WAIT:
            if (u.nr.state == 3) { u.screen = S_LOBBY; u.sel = 0; }
            if (in & B_B) { netplay_room_leave(); u.screen = u.back_to == S_CODE ? S_HOME : u.back_to; }
            break;
        case S_LOBBY: {
            if (u.nr.state == 2) { u.screen = S_HOME; u.sel = 0; break; } /* removed, or the room closed */
            int host = u.nr.slot == 0;
            if (host) {
                int nsel = u.nr.n; /* 0 = Start, 1..n-1 = players */
                if (u.sel >= nsel) u.sel = 0;
                if (in & B_UP) u.sel = (u.sel + nsel - 1) % nsel;
                if (in & B_DOWN) u.sel = (u.sel + 1) % nsel;
                if (in & B_A) {
                    if (u.sel == 0) {
                        if (u.nr.n >= 2) netplay_room_start(1);
                        else ui_msg(&u, "Wait for at least one more player");
                    } else {
                        netplay_room_kick(u.sel);
                        u.sel = 0;
                    }
                }
            }
            if (in & B_B) { netplay_room_leave(); u.screen = S_HOME; u.sel = 0; }
            break;
        }
        case S_STARTING:
            if (SDL_GetTicks() - started_at > 900) {
                SDL_LockMutex(g_ui_lock);
                g_ui = u;
                SDL_UnlockMutex(g_ui_lock);
                relaunch(u.nr.ticket); /* doesn't return */
            }
            break;
        }
        if (u.screen != prev_screen && menu_debug()) {
            printf("[online] screen %d -> %d\n", prev_screen, u.screen);
            fflush(stdout);
        }
        SDL_LockMutex(g_ui_lock);
        g_ui = u;
        SDL_UnlockMutex(g_ui_lock);
        SDL_Delay(16);
    }
    video_text_mode(0);
    netplay_room_disconnect();
    video_overlay_show(NULL);
    printf("[online] room screens closed\n");
    fflush(stdout);
}

/* ---- PADRead (hle.c): the row's input ------------------------------------------------------------------- */
static uint32_t g_raw_prev, g_hold; /* buttons kept from the game until they're let go */

static uint32_t pad_bits(const PadState *p) {
    uint32_t b = p->buttons;
    if (p->stick_x < -60) b |= B_LEFT;
    if (p->stick_x > 60) b |= B_RIGHT;
    if (p->stick_y < -60) b |= B_DOWN;
    if (p->stick_y > 60) b |= B_UP;
    return b;
}

/* port 1 of PADRead's status (before netplay): the Online row's moves and A taken out of the game's input */
void online_pads(uint32_t status) {
    static int enabled = -1; /* SFA_ONLINE=0 hides the row */
    if (enabled < 0) enabled = !(getenv("SFA_ONLINE") && atoi(getenv("SFA_ONLINE")) == 0);
    if (!enabled) return;
    g_pad_calls++;
    static int set_up;
    if (!set_up) { set_up = 1; video_frame_overlay(draw_row); }
    if (g_netplay) return;
    if (netplay_back_ready()) { /* back from a match (netplay.c): the Online menu again */
        online_run();
        PadState now;
        video_get_pad(0, &now);
        g_hold |= pad_bits(&now) & (B_A | B_B | B_START);
    }
    PadState p = {0};
    p.buttons = rd16(status);
    p.stick_x = (int8_t)rd8(status + 2);
    p.stick_y = (int8_t)rd8(status + 3);
    uint32_t raw = pad_bits(&p), edge = raw & ~g_raw_prev, strip = 0;
    if (edge && menu_debug()) printf("[menu] press %04X (shown %d, sel %d)\n", edge, screen_shown(), g_sel);
    if (!screen_shown()) {
        g_sel = 0;
    } else {
        uint32_t row = rd8(CURSOR_ROW);
        if (!g_sel) {
            if (row == 2 && (edge & B_DOWN)) { g_sel = 1; g_hold |= B_DOWN; }
            else if (row == 0 && (edge & B_UP)) g_sel = 1; /* the game moves to "4 Players" itself */
            if (g_sel && menu_debug()) printf("[menu] Online chosen\n");
        } else if (edge & B_UP) {
            g_sel = 0;
            g_hold |= B_UP; /* back to "4 Players": the game's cursor is already there */
        } else if (edge & B_DOWN) {
            g_sel = 0; /* the game moves from "4 Players" to "2 Players" itself */
        } else if (edge & (B_A | B_START)) {
            strip = B_A | B_START; /* this frame's press isn't the game's */
            online_run();
            PadState now;
            video_get_pad(0, &now);
            raw = pad_bits(&now);
            g_hold |= raw & (B_A | B_B | B_START); /* what closed the screens, until let go */
        }
    }
    g_raw_prev = raw;
    g_hold &= raw;
    strip |= g_hold;
    if (strip) {
        wr16(status, (uint16_t)(rd16(status) & ~(strip & 0xFFFF)));
        if (strip & (B_UP | B_DOWN)) wr8(status + 3, 0);
    }
}

