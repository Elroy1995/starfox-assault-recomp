/* netplay.c - play over the network in lockstep, the way Dolphin's netplay does.
 *
 * Every player runs the whole game from their own disc image; the players only exchange controller
 * input. That works because with deterministic time (threads.c: g_det) the same input on the same
 * frame gives exactly the same game, so all copies stay in step. Each PADRead is a frame: a player's
 * own controller (port 1 on their machine) is read, sent to the others and used DELAY frames later,
 * and PADRead waits until it has every player's input for the current frame. Players get ports in
 * the order they joined: the host port 1, the first to join port 2, and so on.
 *
 * Star layout over TCP: the host listens, players join it, and the host relays each player's input to
 * the others. Before the game starts the host sends its settings (60 fps, input delay, player count)
 * and its memory card saves; a joining player plays on a copy of those (user/netplay/card_a), so menus
 * and unlocks match and their own saves aren't touched. About once a second every copy reports a
 * hash of the game's state for the same frame; a mismatch means the games drifted apart (logged).
 *
 * Started from the start screen's Online page (launcher.c: netplay_host_start / netplay_join_start run
 * the connecting on a thread, netplay_status reports it), or for testing with
 * SFA_NETPLAY_HOST=<players>[:<port>] / SFA_NETPLAY_JOIN=<address>[:<port>] (default port 47820).
 * SFA_NETPLAY_DELAY=<frames> (default 3) on the host.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <math.h>
#include <SDL.h>
#include "ppc.h"
#include "runtime.h"
#include "gx.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#define closesock closesocket
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
typedef int sock_t;
#define BAD_SOCK (-1)
#define closesock close
#endif

#define NET_PORT 47820
#define MAGIC "SFANET01"
#define RING 4096 /* (a game far behind in a timed match has them waiting) */ /* frames of input kept */

enum { MSG_INPUT = 1, MSG_HASH = 2, MSG_SETTINGS = 3, MSG_FILE = 4, MSG_START = 5,
       MSG_GONE = 6 /* (from a room server) player [0] left the match */,
       MSG_STATS = 7 /* (to a room server, for its log) how this game is running: a line of text */,
       MSG_LAG = 8 /* (to a room server) who this game waited on; (from it) this game is taken out: too slow */,
       MSG_FRAME = 9 /* (from a room server, timed matches) a frame's inputs, everyone's */,
       MSG_TPING = 10 /* (timed matches) sent straight back */ };

int g_netplay;           /* 1 while a netplay session runs */
/* The seamless start (a game restarted from a room): every copy boots and presses its own way through the
 * title and VS menus to Select Stage, with the same presses on the same frames (auto_press), so they stay
 * identical without sending anything; meanwhile the "Starting the match" screen shows (online.c) and the game
 * runs as fast as it can, silent. At Select Stage the lockstep starts at its frame 0, as a match always did:
 * the faster machine waits there for the others. SFA_ROOM_AUTO=0 turns it off (the game boots as usual). */
static int g_auto;               /* pressing through the menus */
static int g_back;               /* the same after leaving a match, to the Online menu (online_leave_restart) */
static int g_back_ready;         /* there: online.c opens the Online menu */
static int g_auto_show;          /* the starting screen: 1 while pressing, 2 waiting for the others */
static uint64_t g_auto_tb0;      /* the game's clock when it began */
static uint64_t g_auto_t0;       /* (log) when it began */
int g_det_fast;                  /* threads.c: no pacing to the real clock */
void video_audio_mute(int on);
static int g_host, g_me, g_players, g_delay = 3;
static int g_relay; /* 1: playing through the room server (g_peer[0] is it, for the room's host too) */
/* 1: a timed match (room_server.py: Timed). The server decides each frame's inputs and sends them to every game
 * (MSG_FRAME); it never waits for a late player. A game plays only the frames it was sent, its own controller's
 * input included, says with each input which frame it is at, and when it's behind the others runs faster. */
static int g_timed;
static sock_t g_peer[4] = {BAD_SOCK, BAD_SOCK, BAD_SOCK, BAD_SOCK}; /* host: by port; joiner: [0] = host */
static uint8_t g_in[RING][4][12];
static uint32_t g_have[RING][4]; /* frame number + 1 when g_in holds that frame's input */
static uint32_t g_frame;          /* PADRead calls so far */
#define HSLOTS 64
static uint64_t g_hash_mine[HSLOTS], g_hash_theirs[HSLOTS][4];
static uint32_t g_hash_frame[HSLOTS], g_theirs_frame[HSLOTS][4]; /* frame + 1 */
static unsigned g_desyncs;
static int g_net_fps60 = -1; /* a joining player: the host's 60 fps setting */
static int g_net_wide = -1;  /* and its 16:9 setting (widescreen widens the game's own camera, so all must match) */
extern int g_widescreen;

/* connecting, for the start screen: 0 idle, 1 under way, 2 connected (start the game), -1 failed */
static SDL_mutex *g_ns_lock;
static char g_ns_msg[200];
static volatile int g_ns_state, g_cancel;
static void ns_set(int state, const char *fmt, ...) {
    if (!g_ns_lock) g_ns_lock = SDL_CreateMutex();
    char buf[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    SDL_LockMutex(g_ns_lock);
    snprintf(g_ns_msg, sizeof g_ns_msg, "%s", buf);
    SDL_UnlockMutex(g_ns_lock);
    g_ns_state = state;
    printf("[netplay] %s\n", buf);
    fflush(stdout);
}
int netplay_status(char *msg, size_t n) {
    if (!g_ns_lock) g_ns_lock = SDL_CreateMutex();
    SDL_LockMutex(g_ns_lock);
    snprintf(msg, n, "%s", g_ns_msg);
    SDL_UnlockMutex(g_ns_lock);
    return g_ns_state;
}

/* ---- sockets ----------------------------------------------------------------------------------------- */
static void net_fail(const char *what) {
#ifdef _WIN32
    fprintf(stderr, "[netplay] %s failed (error %d)\n", what, WSAGetLastError());
#else
    fprintf(stderr, "[netplay] %s failed: %s\n", what, strerror(errno));
#endif
}

static int send_all(sock_t s, const void *buf, int len) {
    const char *p = buf;
    while (len > 0) {
        int n = send(s, p, len, 0);
        if (n <= 0) return -1;
        p += n;
        len -= n;
    }
    return 0;
}

static int recv_all(sock_t s, void *buf, int len) {
    char *p = buf;
    while (len > 0) {
        int n = recv(s, p, len, 0);
        if (n <= 0) return -1;
        p += n;
        len -= n;
    }
    return 0;
}

static void tune(sock_t s) {
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
}

static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = (uint8_t)v; }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

/* messages: type (1), length of the rest (4), the rest */
static int send_msg(sock_t s, int type, const void *body, uint32_t len) {
    uint8_t h[5];
    h[0] = (uint8_t)type;
    put32(h + 1, len);
    if (send_all(s, h, 5) < 0) return -1;
    return len ? send_all(s, body, (int)len) : 0;
}

static uint8_t *recv_msg(sock_t s, int *type, uint32_t *len) {
    uint8_t h[5];
    if (recv_all(s, h, 5) < 0) return NULL;
    *type = h[0];
    *len = get32(h + 1);
    if (*len > 64u << 20) return NULL;
    uint8_t *b = malloc(*len ? *len : 1);
    if (!b) return NULL;
    if (*len && recv_all(s, b, (int)*len) < 0) { free(b); return NULL; }
    return b;
}

/* ---- handshake ------------------------------------------------------------------------------------------ */
extern int g_force_60fps;
int video_res_scale(void); /* video.c */
/* for a computer too slow for the match: what would help it (the frame rate is the host's setting) */
static const char *slow_pc_advice(void) {
    if (video_res_scale() > 1) return "A lower resolution may help.";
    return g_force_60fps > 0 ? "The host can choose 30 fps, which is easier to run." : "Closing other programs may help.";
}
extern int g_det;
extern const char *g_card_dir_override;

static int list_card_files(char names[][260], int max) {
    int n = 0;
#ifdef _WIN32
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA("user\\" RT_GAME_ID "\\card_a\\*.gci", &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do { if (n < max) snprintf(names[n++], 260, "%s", fd.cFileName); } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
    FILE *p = popen("ls user/" RT_GAME_ID "/card_a 2>/dev/null", "r");
    char line[300];
    while (p && fgets(line, sizeof line, p) && n < max) {
        line[strcspn(line, "\r\n")] = 0;
        size_t L = strlen(line);
        if (L > 4 && !strcmp(line + L - 4, ".gci")) snprintf(names[n++], 260, "%s", line);
    }
    if (p) pclose(p);
#endif
    return n;
}

static void mkdir_one(const char *d) {
#ifdef _WIN32
    CreateDirectoryA(d, NULL);
#else
    char cmd[300];
    snprintf(cmd, sizeof cmd, "mkdir -p '%s'", d);
    if (system(cmd)) {}
#endif
}

static void clear_dir_gci(const char *d) {
#ifdef _WIN32
    char pat[300];
    snprintf(pat, sizeof pat, "%s\\*.gci", d);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do { char p[600]; snprintf(p, sizeof p, "%s\\%s", d, fd.cFileName); DeleteFileA(p); } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
    char cmd[300];
    snprintf(cmd, sizeof cmd, "rm -f '%s'/*.gci", d);
    if (system(cmd)) {}
#endif
}

static sock_t g_listen = BAD_SOCK;
static int g_net_ready_init; /* sockets set up (WSAStartup) */

static int net_startup(void) {
    if (g_net_ready_init) return 0;
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) { net_fail("WSAStartup"); return -1; }
#endif
    g_net_ready_init = 1;
    return 0;
}

/* This machine's IPv4 addresses on the network (not loopback), comma-separated, for the host to tell the
 * others. Returns how many. */
int netplay_local_addresses(char *out, size_t n) {
    out[0] = 0;
    if (net_startup() < 0) return 0;
    char name[256];
    if (gethostname(name, sizeof name)) return 0;
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    if (getaddrinfo(name, NULL, &hints, &res) || !res) return 0;
    int count = 0;
    for (struct addrinfo *a = res; a; a = a->ai_next) {
        char ip[64];
        inet_ntop(AF_INET, &((struct sockaddr_in *)a->ai_addr)->sin_addr, ip, sizeof ip);
        if (!strncmp(ip, "127.", 4) || !strncmp(ip, "169.254.", 8) || strstr(out, ip)) continue; /* loopback, self-assigned */
        size_t used = strlen(out);
        snprintf(out + used, n - used, "%s%s", count ? ", " : "", ip);
        count++;
    }
    freeaddrinfo(res);
    return count;
}

extern int launcher_fps60(void);

/* the host's settings, memory card saves and the start, to one joiner (slot: the port it plays) */
static int send_setup(sock_t s, int fps60, int players, int slot) {
    char names[16][260];
    int nf = list_card_files(names, 16);
    extern double g_draw_distance; /* hle.c: it changes the game's own memory, so everyone takes the host's (+1: 0 = not sent) */
    uint8_t set[8] = {(uint8_t)(fps60 > 0), (uint8_t)g_delay, (uint8_t)players, (uint8_t)slot, (uint8_t)(g_widescreen != 0),
                      (uint8_t)((getenv("SFA_DRAW_DISTANCE") ? atof(getenv("SFA_DRAW_DISTANCE")) : g_draw_distance) > 1.0 ? 2 : 1)};
    if (send_msg(s, MSG_SETTINGS, set, sizeof set) < 0) return -1;
    for (int i = 0; i < nf; i++) {
        char path[600];
        snprintf(path, sizeof path, "user/" RT_GAME_ID "/card_a/%s", names[i]);
        FILE *f = fopen(path, "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint32_t nl = (uint32_t)strlen(names[i]);
        uint8_t *body = malloc(4 + nl + (size_t)(sz > 0 ? sz : 0));
        put32(body, nl);
        memcpy(body + 4, names[i], nl);
        size_t got = sz > 0 ? fread(body + 4 + nl, 1, (size_t)sz, f) : 0;
        fclose(f);
        int bad = send_msg(s, MSG_FILE, body, 4 + nl + (uint32_t)got) < 0;
        free(body);
        if (bad) return -1;
    }
    return send_msg(s, MSG_START, NULL, 0);
}

static int host_session(int players, int port) {
    sock_t ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls == BAD_SOCK) { net_fail("socket"); ns_set(-1, "Couldn't open a network connection"); return -1; }
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(ls, (struct sockaddr *)&a, sizeof a) < 0 || listen(ls, 4) < 0) {
        net_fail("bind/listen");
        closesock(ls);
        ns_set(-1, "Port %d is in use (is another copy hosting?)", port);
        return -1;
    }
    g_listen = ls;
    int fps60 = launcher_fps60(); /* the host's own setting goes to everyone */
    for (int p = 1; p < players; p++) {
        ns_set(1, "Waiting for players: %d of %d joined", p - 1, players - 1);
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        sock_t s = BAD_SOCK;
        while (s == BAD_SOCK) { /* wait, checking now and then whether hosting was cancelled */
            if (g_cancel) { closesock(ls); g_listen = BAD_SOCK; ns_set(0, "Cancelled"); return -1; }
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(ls, &fds);
            struct timeval tv = {0, 250000};
            if (select((int)ls + 1, &fds, NULL, NULL, &tv) > 0) s = accept(ls, (struct sockaddr *)&from, &fl);
        }
        tune(s);
        char hello[64] = {0};
        if (recv_all(s, hello, sizeof hello) < 0 || memcmp(hello, MAGIC, 8) || strcmp(hello + 8, SFA_VERSION)) {
            printf("[netplay] a player with another version (%.40s) tried to join; turned away\n", hello + 8);
            closesock(s);
            p--;
            continue;
        }
        g_peer[p] = s;
        char ip[64];
        inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
        printf("[netplay] player %d joined from %s\n", p + 1, ip);
    }
    closesock(ls);
    g_listen = BAD_SOCK;
    for (int p = 1; p < players; p++)
        if (send_setup(g_peer[p], fps60, players, p) < 0) { ns_set(-1, "Player %d left", p + 1); return -1; }
    g_host = 1;
    g_me = 0;
    g_players = players;
    ns_set(2, "Everyone's here: starting (%d players, input delay %d frames)", players, g_delay);
    return 0;
}

static int recv_setup(sock_t s);
static int join_session(const char *where) {
    char hostname[256];
    int port = NET_PORT;
    snprintf(hostname, sizeof hostname, "%s", where);
    char *colon = strrchr(hostname, ':');
    if (colon) { port = atoi(colon + 1); *colon = 0; }
    ns_set(1, "Looking for %s", hostname);
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char ps[16];
    snprintf(ps, sizeof ps, "%d", port);
    if (getaddrinfo(hostname, ps, &hints, &res) || !res) { ns_set(-1, "Couldn't find %s", hostname); return -1; }
    sock_t s = BAD_SOCK;
    for (int tries = 0; tries < 60 && s == BAD_SOCK; tries++) { /* the host may still be setting up: a minute */
        if (g_cancel) { freeaddrinfo(res); ns_set(0, "Cancelled"); return -1; }
        ns_set(1, "Connecting to %s%s", hostname, tries ? " (is it hosting?)" : "");
        s = socket(AF_INET, SOCK_STREAM, 0);
        if (connect(s, res->ai_addr, (int)res->ai_addrlen) < 0) {
            closesock(s);
            s = BAD_SOCK;
            for (int k = 0; k < 10 && !g_cancel; k++) rt_sleep_us(100000);
        }
    }
    freeaddrinfo(res);
    if (s == BAD_SOCK) { if (!g_cancel) ns_set(-1, "Couldn't reach %s: is it hosting, on the same network?", hostname); return -1; }
    tune(s);
    char hello[64] = {0};
    memcpy(hello, MAGIC, 8);
    snprintf(hello + 8, sizeof hello - 8, "%s", SFA_VERSION);
    if (send_all(s, hello, sizeof hello) < 0) { closesock(s); ns_set(-1, "The host closed the connection"); return -1; }
    g_peer[0] = s;
    ns_set(1, "Connected: waiting for the host to start");
    if (recv_setup(s) < 0) return -1;
    g_host = 0;
    ns_set(2, "Joined as player %d of %d: starting", g_me + 1, g_players);
    return 0;
}

/* a joiner: the host's settings and memory card saves, until the start */
static int recv_setup(sock_t s) {
    const char *dir = "user/netplay/card_a";
    mkdir_one("user");
    mkdir_one("user/netplay");
    mkdir_one(dir);
    clear_dir_gci(dir);
    int files = 0;
    for (;;) {
        int type;
        uint32_t len;
        uint8_t *b = recv_msg(s, &type, &len); /* netplay_cancel closes the socket to stop this */
        if (!b) {
            closesock(s);
            g_peer[0] = BAD_SOCK;
            if (g_cancel) ns_set(0, "Cancelled");
            else ns_set(-1, g_relay ? "The room closed before the match started" : "The host closed the connection (another version, or it stopped hosting)");
            return -1;
        }
        if (type == MSG_SETTINGS && len >= 4) {
            g_net_fps60 = b[0];
            g_delay = b[1];
            g_players = b[2];
            if (!g_relay) g_me = b[3]; /* through a room server: the slot it gave */
            if (len >= 5) g_net_wide = b[4];
            if (len >= 6 && b[5]) { /* the host's draw distance (hle.c), or the games drift apart */
                extern double g_draw_distance;
                g_draw_distance = b[5] == 2 ? 3.0 : 1.0;
                printf("[netplay] draw distance: the host's (%s)\n", b[5] == 2 ? "far" : "the game's own");
            }
        } else if (type == MSG_FILE && len >= 4) {
            uint32_t nl = get32(b);
            if (nl < 200 && 4 + nl <= len) {
                char name[256], path[400];
                memcpy(name, b + 4, nl);
                name[nl] = 0;
                if (!strchr(name, '/') && !strchr(name, '\\') && !strstr(name, "..")) {
                    snprintf(path, sizeof path, "%s/%s", dir, name);
                    FILE *f = fopen(path, "wb");
                    if (f) { fwrite(b + 4 + nl, 1, len - 4 - nl, f); fclose(f); files++; }
                }
            }
        } else if (type == MSG_START) {
            free(b);
            break;
        }
        free(b);
    }
    g_card_dir_override = dir;
    (void)files;
    return 0;
}

/* connecting runs on a thread so the start screen keeps drawing */
static int g_start_players;
static char g_start_addr[256];
static int SDLCALL session_thread(void *arg) {
    (void)arg;
    if (g_start_players) host_session(g_start_players, NET_PORT);
    else join_session(g_start_addr);
    return 0;
}
static void start_thread(void) {
    g_cancel = 0;
    if (getenv("SFA_NETPLAY_DELAY")) g_delay = atoi(getenv("SFA_NETPLAY_DELAY"));
    if (g_delay < 1) g_delay = 1;
    if (g_delay > 30) g_delay = 30;
    SDL_Thread *t = SDL_CreateThread(session_thread, "netplay-connect", NULL);
    if (t) SDL_DetachThread(t);
    else ns_set(-1, "Couldn't start connecting");
}
int netplay_host_start(int players) {
    if (net_startup() < 0) { ns_set(-1, "Networking isn't available"); return -1; }
    g_start_players = players < 2 ? 2 : players > 4 ? 4 : players;
    ns_set(1, "Starting to host");
    start_thread();
    return 0;
}
int netplay_join_start(const char *addr) {
    if (net_startup() < 0) { ns_set(-1, "Networking isn't available"); return -1; }
    g_start_players = 0;
    snprintf(g_start_addr, sizeof g_start_addr, "%s", addr);
    ns_set(1, "Looking for %s", addr);
    start_thread();
    return 0;
}
/* stop hosting or joining (the thread notices and ends) */
static void room_disconnect(void);
void netplay_cancel(void) {
    g_cancel = 1;
    room_disconnect();
    if (!g_host && g_peer[0] != BAD_SOCK) { closesock(g_peer[0]); g_peer[0] = BAD_SOCK; }
}

/* ---- online rooms ------------------------------------------------------------------------------------------
 * Through the room server (recomp/server/room_server.py): players list public rooms, create one (public, or
 * private with a code), join by code or Quick Match. When the room's host starts, the server gives each player
 * its slot (port) and the input delay (from everyone's ping to it) and from then on passes the game's netplay
 * messages between the room's players: every player, the room's host too, has one connection, to the server
 * (g_relay), and the room's host sends its settings and memory card saves through it.
 *
 * The UI starts it with netplay_room_connect, sends requests with netplay_room_list / _create / _join / _quick /
 * _kick / _start / _leave and reads netplay_room_get; netplay_status reports 2 when the match is set up, as for
 * LAN netplay. Testing: SFA_ROOM=create[:<max>] | private[:<max>] | quick | join:<code> | list connects without
 * any UI, SFA_ROOM_START=<players> makes a room's host start once that many are in, SFA_ROOM_NAME=<name>,
 * SFA_ROOM_SERVER=<address>[:<port>] (default ROOM_SERVER, port 47821). */
#ifndef ROOM_SERVER
#define ROOM_SERVER "64.177.8.15" /* the project's room server */
#endif
#define ROOM_PORT 47821
enum {
    L_HELLO = 16, L_LIST, L_ROOMS, L_CREATE, L_JOIN, L_QUICK, L_STATE, L_START, L_KICK, L_LEAVE, L_ERROR, L_KICKED,
    L_STARTED, L_PING, L_PONG, L_WELCOME, L_LAUNCH
};
static char g_room_ticket[96]; /* a restarted game: CODE:slot:token, from SFA_ROOM_TICKET */

static SDL_mutex *g_room_lock;
static sock_t g_room_sock = BAD_SOCK;
static NetRooms g_rooms; /* what the UI reads */
static char g_room_name[20] = "Pilot";
static char g_room_server[128]; /* the menu's address (online.c); else SFA_ROOM_SERVER, else ROOM_SERVER */

static void room_lock(void) {
    if (!g_room_lock) g_room_lock = SDL_CreateMutex();
    SDL_LockMutex(g_room_lock);
}
static void room_unlock(void) { SDL_UnlockMutex(g_room_lock); }

void netplay_room_get(NetRooms *out) {
    room_lock();
    *out = g_rooms;
    room_unlock();
}

/* a request to the server; the lock keeps it from mixing with the thread's replies */
static int room_send(int type, const char *text) {
    room_lock();
    int r = g_room_sock == BAD_SOCK ? -1 : send_msg(g_room_sock, type, text, (uint32_t)strlen(text));
    room_unlock();
    return r;
}

/* value of key in "key=value" lines (or space-separated pairs) */
static int kv_get(const char *text, const char *key, char *out, size_t n) {
    size_t kl = strlen(key);
    for (const char *p = text; *p; p++) {
        if ((p == text || p[-1] == '\n' || p[-1] == ' ') && !strncmp(p, key, kl) && p[kl] == '=') {
            p += kl + 1;
            size_t i = 0;
            while (p[i] && p[i] != '\n' && p[i] != ' ' && i + 1 < n) { out[i] = p[i]; i++; }
            out[i] = 0;
            return 1;
        }
    }
    out[0] = 0;
    return 0;
}
static int kv_int(const char *text, const char *key, int def) {
    char v[32];
    return kv_get(text, key, v, sizeof v) ? atoi(v) : def;
}

static void room_got(int type, const char *t) {
    room_lock();
    char v[200];
    if (type == L_WELCOME) {
        g_rooms.state = 2;
        if (kv_get(t, "name", v, sizeof v)) snprintf(g_room_name, sizeof g_room_name, "%s", v);
    } else if (type == L_ROOMS) {
        g_rooms.nrooms = 0;
        const char *line = t;
        while (*line) {
            const char *end = strchr(line, '\n');
            size_t L = end ? (size_t)(end - line) : strlen(line);
            char ln[200];
            snprintf(ln, sizeof ln, "%.*s", (int)(L < 199 ? L : 199), line);
            if (!strncmp(ln, "room ", 5) && g_rooms.nrooms < NET_MAX_ROOMS) {
                NetRoomInfo *ri = &g_rooms.rooms[g_rooms.nrooms++];
                kv_get(ln, "code", ri->code, sizeof ri->code);
                kv_get(ln, "host", ri->host, sizeof ri->host);
                for (char *q = ri->host; *q; q++) if (*q == '_') *q = ' ';
                ri->players = kv_int(ln, "players", 1);
                ri->max = kv_int(ln, "max", 4);
                ri->ping = kv_int(ln, "ping", 0);
            } else if (!strncmp(ln, "me ", 3)) {
                g_rooms.my_ping = kv_int(ln, "ping", 0);
            }
            line += L + (end ? 1 : 0);
        }
        g_rooms.list_serial++;
    } else if (type == L_STATE) {
        g_rooms.state = 3;
        kv_get(t, "code", g_rooms.code, sizeof g_rooms.code);
        g_rooms.pub = kv_int(t, "public", 1);
        g_rooms.max = kv_int(t, "max", 4);
        g_rooms.slot = kv_int(t, "slot", 0);
        kv_get(t, "names", v, sizeof v);
        g_rooms.n = 0;
        for (char *tok = strtok(v, ","); tok && g_rooms.n < 4; tok = strtok(NULL, ","))
            snprintf(g_rooms.names[g_rooms.n++], sizeof g_rooms.names[0], "%s", tok);
        kv_get(t, "pings", v, sizeof v);
        int i = 0;
        for (char *tok = strtok(v, ","); tok && i < 4; tok = strtok(NULL, ",")) g_rooms.pings[i++] = atoi(tok);
        printf("[rooms] room %s (%s): %d of %d, you're player %d\n", g_rooms.code, g_rooms.pub ? "public" : "private",
               g_rooms.n, g_rooms.max, g_rooms.slot + 1);
    } else if (type == L_ERROR || type == L_KICKED) {
        if (type == L_KICKED) {
            snprintf(g_rooms.error, sizeof g_rooms.error, "The host removed you from the room");
            g_rooms.state = 2;
        } else {
            v[0] = 0;
            const char *p = strstr(t, "text="); /* the whole line: it has spaces */
            if (p) { p += 5; size_t L = strcspn(p, "\n"); snprintf(v, sizeof v, "%.*s", (int)(L < 199 ? L : 199), p); }
            snprintf(g_rooms.error, sizeof g_rooms.error, "%s", v);
        }
        g_rooms.error_serial++;
        printf("[rooms] %s\n", g_rooms.error);
    }
    room_unlock();
    fflush(stdout);
}

/* connect, giving up after `seconds` (a wrong address on the network otherwise takes ~20 s to fail) */
static int connect_timeout(sock_t s, const struct sockaddr *a, int alen, int seconds) {
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
#else
    int fl = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, fl | O_NONBLOCK);
#endif
    int r = connect(s, a, alen);
    if (r < 0) {
#ifdef _WIN32
        int pending = WSAGetLastError() == WSAEWOULDBLOCK;
#else
        int pending = errno == EINPROGRESS;
#endif
        if (!pending) return -1;
        fd_set w, e;
        FD_ZERO(&w);
        FD_SET(s, &w);
        FD_ZERO(&e);
        FD_SET(s, &e);
        struct timeval tv = {seconds, 0};
        if (select((int)s + 1, NULL, &w, &e, &tv) <= 0 || FD_ISSET(s, &e)) return -1;
        int err = 0;
        socklen_t el = sizeof err;
        getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &el);
        if (err) return -1;
    }
#ifdef _WIN32
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
#else
    fcntl(s, F_SETFL, fl);
#endif
    return 0;
}

static volatile int g_room_gen; /* bumped by each connect: an older connection's thread leaves the state alone */
static int SDLCALL room_thread(void *arg) {
    int gen = (int)(intptr_t)arg;
    char addr[256];
    const char *e = getenv("SFA_ROOM_SERVER");
    room_lock();
    snprintf(addr, sizeof addr, "%s", g_room_server[0] ? g_room_server : e && *e ? e : ROOM_SERVER);
    room_unlock();
    if (!addr[0]) { ns_set(-1, "No room server is set up yet"); room_lock(); g_rooms.state = -1; room_unlock(); return 0; }
    int port = ROOM_PORT;
    char *colon = strrchr(addr, ':');
    if (colon) { port = atoi(colon + 1); *colon = 0; }
    ns_set(1, "Connecting to the room server");
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char ps[16];
    snprintf(ps, sizeof ps, "%d", port);
    sock_t s = BAD_SOCK;
    if (!getaddrinfo(addr, ps, &hints, &res) && res) {
        s = socket(AF_INET, SOCK_STREAM, 0);
        if (s != BAD_SOCK && connect_timeout(s, res->ai_addr, (int)res->ai_addrlen, 5) < 0) { closesock(s); s = BAD_SOCK; }
        freeaddrinfo(res);
    }
    if (s == BAD_SOCK) {
        if (gen != g_room_gen) return 0;
        room_lock();
        g_rooms.state = -1;
        room_unlock();
        if (!g_cancel) ns_set(-1, "Couldn't reach the online service: check your internet connection");
        return 0;
    }
    tune(s);
    room_lock();
    int mine = gen == g_room_gen;
    if (mine) g_room_sock = s;
    room_unlock();
    if (!mine) { closesock(s); return 0; }
    char hello[320];
    snprintf(hello, sizeof hello, "version=%s\nname=%s\ntimed=1\n%s%s%s", SFA_VERSION, g_room_name,
             g_room_ticket[0] ? "ticket=" : "", g_room_ticket, g_room_ticket[0] ? "\n" : "");
    room_send(L_HELLO, hello);
    for (;;) {
        int type;
        uint32_t len;
        uint8_t *b = recv_msg(s, &type, &len);
        if (!b) {
            room_lock();
            if (gen != g_room_gen) { room_unlock(); closesock(s); return 0; } /* replaced by a newer connection */
            if (g_room_sock != BAD_SOCK) closesock(g_room_sock);
            g_room_sock = BAD_SOCK;
            g_rooms.state = -1;
            room_unlock();
            if (g_cancel) ns_set(0, "Cancelled");
            else ns_set(-1, "Lost the connection to the room server");
            return 0;
        }
        char *t = malloc(len + 1);
        memcpy(t, b, len);
        t[len] = 0;
        free(b);
        if (type == L_PING) {
            room_send(L_PONG, "");
        } else if (type == L_LAUNCH) {
            /* started from the game's menu: the game restarts with this ticket (online.c) */
            room_lock();
            kv_get(t, "ticket", g_rooms.ticket, sizeof g_rooms.ticket);
            g_rooms.state = 5;
            room_unlock();
            free(t);
            ns_set(1, "Starting the match");
            return 0; /* the connection stays open until the game restarts */
        } else if (type == L_STARTED) {
            int slot = kv_int(t, "slot", 0), players = kv_int(t, "players", 2), delay = kv_int(t, "delay", 4), timed = kv_int(t, "timed", 0);
            free(t);
            room_lock();
            g_room_sock = BAD_SOCK; /* the match's connection from here on */
            g_rooms.state = 4;
            room_unlock();
            g_relay = 1;
            g_timed = timed;
            g_peer[0] = s;
            g_me = slot;
            g_players = players;
            if (getenv("SFA_NETPLAY_DELAY")) delay = atoi(getenv("SFA_NETPLAY_DELAY")); /* (testing; every player sets it) */
            g_delay = delay < 1 ? 1 : delay > 30 ? 30 : delay;
            if (slot == 0) {
                ns_set(1, "Starting: sending the match settings");
                if (send_setup(s, launcher_fps60(), players, 0) < 0) { ns_set(-1, "Lost the connection to the room server"); return 0; }
                g_host = 1;
            } else {
                ns_set(1, "Starting: getting the host's settings");
                if (recv_setup(s) < 0) return 0;
                g_host = 0;
            }
            ns_set(2, "Starting: you're player %d of %d (input delay %d frames)", g_me + 1, g_players, g_delay);
            return 0;
        } else {
            room_got(type, t);
            if (type == L_ERROR && g_room_ticket[0]) {
                free(t);
                room_disconnect();
                ns_set(-1, "%s", g_rooms.error);
                return 0;
            }
            if (type == L_STATE || type == L_WELCOME) ns_set(1, "%s", g_rooms.state == 3 ? "In a room" : "Connected");
        }
        free(t);
    }
}

int netplay_room_connect(const char *name) {
    if (net_startup() < 0) { ns_set(-1, "Networking isn't available"); return -1; }
    g_cancel = 0;
    room_lock();
    memset(&g_rooms, 0, sizeof g_rooms);
    g_rooms.state = 1;
    if (name && *name) snprintf(g_room_name, sizeof g_room_name, "%s", name);
    int gen = ++g_room_gen;
    room_unlock();
    ns_set(1, "Connecting to the room server");
    SDL_Thread *t = SDL_CreateThread(room_thread, "rooms", (void *)(intptr_t)gen);
    if (!t) { ns_set(-1, "Couldn't start connecting"); return -1; }
    SDL_DetachThread(t);
    return 0;
}
static void room_clear_error(void) { room_lock(); g_rooms.error[0] = 0; room_unlock(); }
int netplay_room_list(void) { return room_send(L_LIST, ""); }
int netplay_room_create(int public_room, int max_players) {
    char t[64];
    snprintf(t, sizeof t, "public=%d\nmax=%d\n", public_room ? 1 : 0, max_players);
    room_clear_error();
    return room_send(L_CREATE, t);
}
int netplay_room_join(const char *code) {
    char t[64];
    snprintf(t, sizeof t, "code=%.16s\n", code);
    room_clear_error();
    return room_send(L_JOIN, t);
}
int netplay_room_quick(void) { room_clear_error(); return room_send(L_QUICK, ""); }
int netplay_room_kick(int slot) {
    char t[32];
    snprintf(t, sizeof t, "slot=%d\n", slot);
    return room_send(L_KICK, t);
}
int netplay_room_start(int restart) {
    char t[48];
    snprintf(t, sizeof t, "fps60=%d\nlaunch=%d\n", launcher_fps60() > 0, restart ? 1 : 0);
    room_clear_error();
    return room_send(L_START, t);
}
int netplay_room_leave(void) {
    room_lock();
    if (g_rooms.state == 3) g_rooms.state = 2;
    g_rooms.code[0] = 0;
    room_unlock();
    return room_send(L_LEAVE, "");
}
static void room_disconnect(void) {
    room_lock();
    if (g_room_sock != BAD_SOCK) closesock(g_room_sock); /* the thread notices and ends */
    g_room_sock = BAD_SOCK;
    room_unlock();
}

/* SFA_ROOM (testing): connect, do the asked thing, and wait for the match to start */
static int room_env_start(const char *r) {
    const char *nm = getenv("SFA_ROOM_NAME");
    if (!strcmp(r, "ticket")) { /* a game restarted to start a match (online.c): just wait for the others */
        g_auto = g_auto_show = !(getenv("SFA_ROOM_AUTO") && atoi(getenv("SFA_ROOM_AUTO")) == 0); /* then the seamless start */
        if (g_auto) { extern void online_starting_screen(void); online_starting_screen(); }
        const char *tk = getenv("SFA_ROOM_TICKET");
        snprintf(g_room_ticket, sizeof g_room_ticket, "%s", tk ? tk : "");
        if (netplay_room_connect(nm) < 0) return -1;
        while (g_ns_state == 1) rt_sleep_us(20000);
        return g_ns_state == 2 ? 0 : -1;
    }
    if (netplay_room_connect(nm) < 0) return -1;
    int want = getenv("SFA_ROOM_START") ? atoi(getenv("SFA_ROOM_START")) : 0;
    int done = 0, started = 0;
    unsigned listed = 0;
    for (;;) {
        NetRooms nr;
        netplay_room_get(&nr);
        if (g_ns_state == 2) return 0;
        if (g_ns_state == -1 || nr.state == -1) return -1;
        if (nr.state >= 2 && !done) {
            done = 1;
            if (!strncmp(r, "create", 6) || !strncmp(r, "private", 7)) {
                const char *c = strchr(r, ':');
                netplay_room_create(r[0] == 'c', c ? atoi(c + 1) : 4);
            } else if (!strncmp(r, "join:", 5)) {
                netplay_room_join(r + 5);
            } else if (!strcmp(r, "quick")) {
                netplay_room_quick();
            } else if (!strcmp(r, "list")) {
                netplay_room_list();
                done = 2;
            }
        }
        if (done == 2 && nr.list_serial != listed) {
            listed = nr.list_serial;
            printf("[rooms] %d open room(s), your ping %d ms\n", nr.nrooms, nr.my_ping);
            for (int i = 0; i < nr.nrooms; i++)
                printf("[rooms]   %s  %s  %d/%d  %d ms\n", nr.rooms[i].code, nr.rooms[i].host, nr.rooms[i].players,
                       nr.rooms[i].max, nr.rooms[i].ping);
            fflush(stdout);
            if (nr.nrooms) { netplay_room_join(nr.rooms[0].code); done = 3; }
            else { rt_sleep_us(1000000); netplay_room_list(); }
        }
        if (want && nr.state == 3 && nr.slot == 0 && nr.n >= want && !started) {
            started = 1;
            netplay_room_start(0);
        }
        rt_sleep_us(20000);
    }
}

/* Before the game boots: finishes a session the start screen connected, or (testing) connects one from
 * SFA_NETPLAY_HOST / SFA_NETPLAY_JOIN, waiting. Returns 0 when there's no netplay or it's set up, -1 when
 * connecting failed. */
int netplay_init(void) {
    if (g_ns_state != 2) {
        const char *h = getenv("SFA_NETPLAY_HOST"), *j = getenv("SFA_NETPLAY_JOIN"), *r = getenv("SFA_ROOM");
        if (r && !*r) r = NULL; /* (emptied by online_leave_restart) */
        const char *bk = getenv("SFA_ROOM_BACK"); /* online_leave_restart: back to the Online menu */
        if (bk && *bk == '1' && !h && !j && !r) {
            extern void online_starting_screen(void);
            g_back = 1;
            g_auto_show = 3;
            online_starting_screen();
        }
        SDL_setenv("SFA_ROOM_BACK", "", 1); /* (not for a restart after this one) */
        if (!h && !j && !r) return 0;
        if (r) {
            if (room_env_start(r) < 0) {
                if (strcmp(r, "ticket")) return -1;
                char msg[200];
                netplay_status(msg, sizeof msg);
                char t[260];
                snprintf(t, sizeof t, "Online match: %s", msg);
                video_toast(t);
                printf("[rooms] couldn't start the online match (%s): playing offline\n", msg);
                g_relay = 0;
                g_peer[0] = BAD_SOCK;
                return 0;
            }
        } else if (h) {
            const char *c = strchr(h, ':');
            netplay_host_start(atoi(h));
            (void)c; /* (the port is always NET_PORT from here) */
        } else {
            netplay_join_start(j);
        }
        while (g_ns_state == 1) rt_sleep_us(20000);
        if (g_ns_state != 2) return -1;
    }
    if (!g_host && g_net_fps60 >= 0) g_force_60fps = g_net_fps60; /* the host's setting */
    if (!g_host && g_net_wide >= 0) g_widescreen = g_net_wide;       /* and its aspect */
    g_netplay = 1;
    g_det = 1;
    printf("[netplay] playing as player %d of %d, input delay %d frames\n", g_me + 1, g_players, g_delay);
    fflush(stdout);
    char t[120];
    snprintf(t, sizeof t, "Network game: you're player %d of %d", g_me + 1, g_players);
    video_toast(t);
    return 0;
}

/* ---- the frame loop ---------------------------------------------------------------------------------- */
/* Players who left the match (a room server's MSG_GONE): the server sends it to everyone after the last input it
 * passed on from them, so every game has the same inputs from them, up to g_gone_from, and idle ones after. */
static int g_gone[4];
static uint32_t g_last_in[4];   /* the frame after the latest input from each port */
static uint32_t g_gone_from[4]; /* their controller is idle from this frame on */
static void store(uint32_t frame, int port, const uint8_t *pad) {
    memcpy(g_in[frame % RING][port], pad, 12);
    g_have[frame % RING][port] = frame + 1;
    if (frame + 1 > g_last_in[port]) g_last_in[port] = frame + 1;
}

static void broadcast_input(uint32_t frame, int port, const uint8_t *pad, int except, int delay) {
    uint8_t m[18];
    put32(m, frame);
    m[4] = (uint8_t)port;
    memcpy(m + 5, pad, 12);
    m[17] = (uint8_t)delay; /* how far ahead its sender sends: the margins are measured without it */
    if (g_host && !g_relay) {
        for (int p = 1; p < g_players; p++)
            if (p != except && g_peer[p] != BAD_SOCK) send_msg(g_peer[p], MSG_INPUT, m, sizeof m);
    } else {
        send_msg(g_peer[0], MSG_INPUT, m, sizeof m);
    }
}

/* hashes are kept by slot (a second of frames each) until both sides of a comparison are here */
static void compare(unsigned slot, int from) {
    if (g_hash_frame[slot] && g_hash_frame[slot] == g_theirs_frame[slot][from] && g_hash_mine[slot] != g_hash_theirs[slot][from]) {
        if (!g_desyncs) video_toast("Network game: the games drifted apart. Restart the session to play in step again.");
        if (g_desyncs++ < 20)
            printf("[netplay] out of step with player %d at frame %u (hash %016llx here, %016llx there)\n", from + 1,
                   g_hash_frame[slot] - 1, (unsigned long long)g_hash_mine[slot], (unsigned long long)g_hash_theirs[slot][from]);
        fflush(stdout);
    }
}
static void check_hash(uint32_t frame, uint64_t theirs, int from) {
    unsigned slot = (frame / 60) % HSLOTS;
    g_hash_theirs[slot][from] = theirs;
    g_theirs_frame[slot][from] = frame + 1;
    compare(slot, from);
}

static int g_lost;
static void lost(const char *why) {
    if (g_lost) return;
    g_lost = 1;
    printf("[netplay] %s: playing on alone (the other players' controllers stay idle)\n", why);
    char t[160];
    snprintf(t, sizeof t, "Network game: %s. You're playing on alone.", why);
    video_toast(t);
    fflush(stdout);
}

/* ---- time sync ------------------------------------------------------------------------------------------
 * Lockstep keeps the games on the same frame, but not at the same moment: one can run a little ahead of the
 * other, and then the other's inputs reach it just in time (or late: it waits, a stutter) while its own reach the
 * other early. Each game measures its margin: how many frames before it needs them the others' inputs arrive.
 * They're sent along with the RAM hashes; with the same delay both ways, the difference between the two margins is
 * twice how far apart the games are, and the one ahead slows down a little (a millisecond or so a frame) until the
 * margins match, so the network's ups and downs fall on the slack both have. */
static uint32_t g_need;           /* the frame being waited for */
static double g_margin_sum;       /* margins of the inputs since the last hash, */
static uint32_t g_margin_n;
static double g_my_margin = -99;  /* the average sent with the last hash */
static double g_their_margin[4] = {-99, -99, -99, -99};
static double g_slow;             /* seconds still to lose (spread over the next frames) */
static double g_slowed;           /* (log) seconds lost since the last report */
/* ---- the input delay, each game its own ---------------------------------------------------------------------
 * A game sends its controller for frame f + delay, so it reaches the others before they need it. The room server
 * picks the first delay from the pings (at most DELAY_MAX); then each game tunes its own from the margins it
 * measures, the time an input takes between two games being about the same both ways: up at once when inputs run
 * late, down a frame at a time when there's room. Each frame's input is still sent exactly once (a frame skipped
 * on the way up gets the same buttons again, one on the way down is dropped), so every game uses the same. */
#define DELAY_MAX 8
#define DELAY_MIN 2
static uint32_t g_sent_to;            /* the next frame this game hasn't sent its input for */
static double g_pm[4][64];            /* margins of each port's inputs this second */
static int g_pm_n[4];
static int g_delay_down;              /* seconds in a row there was room for a lower delay */
static uint32_t g_delay_changes;      /* (log) */
static void margin_sample(int port, double m) {
    if (g_pm_n[port] < 64) g_pm[port][g_pm_n[port]++] = m;
}
static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}
static void tune_delay(void) { /* once a second */
    double worst = 99;
    int any = 0;
    for (int p = 0; p < g_players; p++) {
        if (p == g_me || g_gone[p] || g_pm_n[p] < 8) { g_pm_n[p] = 0; continue; }
        qsort(g_pm[p], (size_t)g_pm_n[p], sizeof(double), cmp_double);
        double m = g_pm[p][g_pm_n[p] / 20]; /* about the slowest 5% (one spike doesn't count) */
        if (m < worst) worst = m;
        any = 1;
        g_pm_n[p] = 0;
    }
    if (!any || getenv("SFA_DELAY_FIXED")) return;
    int want = (int)ceil(1.5 - worst); /* a frame and a half of slack once it's here */
    if (want < DELAY_MIN) want = DELAY_MIN;
    if (want > DELAY_MAX) want = DELAY_MAX;
    if (want > g_delay) { g_delay = want; g_delay_down = 0; g_delay_changes++; }
    else if (want < g_delay) { if (++g_delay_down >= 3) { g_delay--; g_delay_down = 0; g_delay_changes++; } }
    else g_delay_down = 0;
}

static void sync_check(int from) {
    if (g_my_margin < -90 || g_their_margin[from] < -90) return;
    double ahead = (g_their_margin[from] - g_my_margin) / 2; /* frames this game is ahead of theirs */
    if (ahead > 0.5) {
        double frame_s = 1.0 / ((g_net_fps60 >= 0 ? g_net_fps60 : launcher_fps60()) > 0 ? 60 : 30);
        double s = (ahead > 4 ? 4 : ahead) * frame_s * 0.5; /* half of it per second: no overshoot */
        if (s > g_slow) g_slow = s;
    }
}

/* ---- timed matches ------------------------------------------------------------------------------------------ */
#define T_DELAY_MAX 90
static uint32_t g_t_next;       /* the frames before this one are here */
static int g_t_lead = 4;        /* how far ahead of the leading game the server closes frames */
static int g_t_behind;          /* frames this game is behind the leading one, as the server sees it */
static int g_t_off = 0x7FFF;    /* how early this game's frame f reaches the server (about its worst): f - the first open frame */
static int g_t_minbuf = 999;    /* the fewest frames waiting here this second (-1: one came too late) */
static int g_t_spare = 255;     /* and in the last whole second, plus 1 (255: not known): the server fits its lead to it */
static int g_t_creep;           /* 1: lose the spare frames, a little each frame */
static int g_t_fast;            /* 1: catching up at full speed */
static uint32_t g_t_fasts;      /* (log) */
static void timed_frame(const uint8_t *b, uint32_t len) {
    uint32_t f = get32(b);
    if (len < 6 + 16 * (uint32_t)g_players || f != g_t_next) return;
    g_t_lead = b[4];
    for (int p = 0; p < g_players; p++) {
        const uint8_t *q = b + 6 + 16 * p;
        store(f, p, q);
        if (p == g_me) {
            g_t_behind = q[12] << 8 | q[13];
            g_t_off = (int16_t)(q[14] << 8 | q[15]);
        }
    }
    g_t_next = f + 1;
}
static void timed_send(uint32_t f, const uint8_t *local, int settled) {
    uint8_t m[24];
    uint32_t to = f + (uint32_t)g_delay, t = g_sent_to <= to ? g_sent_to : to; /* (always one: it also says where this game is) */
    if (to - t > T_DELAY_MAX) t = to - T_DELAY_MAX;
    for (; t <= to; t++) {
        put32(m, t);
        m[4] = (uint8_t)g_me;
        memcpy(m + 5, local, 12);
        m[17] = (uint8_t)g_delay;
        m[18] = (uint8_t)settled;
        put32(m + 19, f);
        m[23] = (uint8_t)g_t_spare;
        send_msg(g_peer[0], MSG_INPUT, m, sizeof m);
    }
    if (to + 1 > g_sent_to) g_sent_to = to + 1;
}
/* once a second: this game's own delay, just enough for its inputs to be at the server in time, and its pace */
static uint32_t in_match_for(void);
static void timed_tune(void) {
    static int fast_for; /* (a short catch-up doesn't count; a machine that never catches up needs its delay too) */
    fast_for = g_t_fast ? fast_for + 1 : 0;
    if (g_t_off != 0x7FFF && (fast_for == 0 || fast_for > 3)) {
        int want = -g_t_off;
        if (want < g_t_lead) want = g_t_lead;
        if (want < DELAY_MIN) want = DELAY_MIN;
        if (want > T_DELAY_MAX) want = T_DELAY_MAX;
        if (want > g_delay) { g_delay = want; g_delay_down = 0; g_delay_changes++; }
        else if (want < g_delay) { if (++g_delay_down >= 2) { g_delay -= (g_delay - want + 3) / 4; g_delay_changes++; } }
        else g_delay_down = 0;
    }
    /* behind the others with frames to spare: get closer (never the leading game: it sets everyone's pace) */
    g_t_creep = g_t_behind >= 2 && g_t_minbuf >= 3 && g_t_minbuf < 900;
    g_t_spare = g_t_fast || g_t_minbuf > 100 || in_match_for() < 180 ? 255 : g_t_minbuf < 0 ? 0 : g_t_minbuf + 1;
    g_t_minbuf = 999;
}
void det_pace_shift(double s);
static void timed_pace(uint32_t f) {
    int buf = (int)(g_t_next - f) - 1; /* frames waiting after this one */
    if (buf < g_t_minbuf) g_t_minbuf = buf;
    if (!g_t_fast && buf > g_t_lead + 15) {
        g_t_fast = 1;
        g_t_fasts++;
        g_det_fast = 1;
        if (buf > 90) video_audio_mute(1);
    } else if (g_t_fast && buf <= g_t_lead) {
        g_t_fast = 0;
        g_det_fast = 0;
        video_audio_mute(0);
    }
    if (g_t_creep && buf >= 2) det_pace_shift(-0.001);
}

static void leave_match(void);
void aim_inputs(const uint8_t *now, const uint8_t (*next)[12], int n); /* aim.c */
/* Read and handle one message from socket s (index i). Returns -1 when the connection is gone. */
static int pump_one(int i) {
    int type;
    uint32_t len;
    uint8_t *b = recv_msg(g_peer[i], &type, &len);
    if (!b) return -1;
    if (type == MSG_FRAME && g_timed && len >= 6) {
        timed_frame(b, len);
    } else if (type == MSG_TPING && g_timed && len == 4) {
        send_msg(g_peer[i], MSG_TPING, b, len);
    } else if (type == MSG_INPUT && (len == 17 || len == 18)) {
        uint32_t frame = get32(b);
        int port = b[4] & 3, d = len == 18 ? b[17] : g_delay;
        store(frame, port, b + 5);
        if (port != g_me) {
            double m = (double)(int32_t)(frame - (uint32_t)d - g_need); /* their frame, less ours, when it got here */
            g_margin_sum += m;
            g_margin_n++;
            margin_sample(port, m);
        }
        if (g_host && !g_relay) broadcast_input(frame, port, b + 5, i, d); /* relay to the other joiners */
    } else if (type == MSG_HASH && (len == 13 || len == 15)) {
        uint32_t frame = get32(b);
        uint64_t h = (uint64_t)get32(b + 4) << 32 | get32(b + 8);
        int from = b[12] & 3;
        check_hash(frame, h, from);
        if (len == 15 && from != g_me) { /* their margin, in 16ths of a frame */
            g_their_margin[from] = (int16_t)(b[13] << 8 | b[14]) / 16.0;
            sync_check(from);
        }
        if (g_host && !g_relay) { /* relay */
            for (int p = 1; p < g_players; p++)
                if (p != i && g_peer[p] != BAD_SOCK) send_msg(g_peer[p], MSG_HASH, b, len);
        }
    } else if (type == MSG_LAG && len >= 3 && b[0] == 2 && g_relay) { /* a private room: who the match is waiting on */
        int port = b[2] & 3, pc = b[1] == 2;
        char who[40], t[160];
        snprintf(who, sizeof who, "%.*s", (int)(len - 3 > 16 ? 16 : len - 3), (const char *)b + 3);
        if (port == g_me)
            snprintf(t, sizeof t, "%s%s", pc ? "Your game can't keep up and slows the match down. " : "Your connection is slowing the match down.",
                     pc ? slow_pc_advice() : "");
        else
            snprintf(t, sizeof t, "Waiting on %s (player %d): %s.", who, port + 1, pc ? "their game can't keep up" : "their connection is slow");
        printf("[netplay] %s\n", t);
        fflush(stdout);
        video_toast(t);
    } else if (type == MSG_LAG && len >= 1 && b[0] == 1 && g_relay) { /* the room server took this game out: too slow */
        printf("[netplay] taken out of the match: the others kept waiting on this game\n");
        fflush(stdout);
        SDL_setenv("SFA_ROOM_NOTE", len >= 2 && b[1] == 2 ? video_res_scale() > 1 ? "Your game ran too slowly for that match, so you were taken out. Try a lower resolution."
                                               : "Your game ran too slowly for that match, so you were taken out. A room at 30 fps is easier to run."
                                                          : "Your connection was too slow for that match, so you were taken out of it.", 1);
        free(b);
        leave_match();
        return -1;
    } else if (type == MSG_GONE && (len == 1 || len == 2 || len == 6) && (b[0] & 3) != g_me && !g_gone[b[0] & 3]) {
        int slow = len >= 2 ? b[1] : 0; /* 1: their connection, 2: their computer */
        const char *why = slow == 2 ? "game couldn't keep up" : "connection was too slow";
        int port = b[0] & 3, left = 0;
        g_gone[port] = 1;
        g_gone_from[port] = len == 6 ? get32(b + 2) : g_last_in[port]; /* (a timed match: the server says) */
        for (int p = 0; p < g_players; p++) if (p != g_me && !g_gone[p]) left++;
        printf("[netplay] player %d %s (idle from frame %u)\n", port + 1, slow ? "was taken out (too slow)" : "left the match",
               g_gone_from[port]);
        fflush(stdout);
        char t[160];
        int owner = 0;
        while (owner < g_players - 1 && g_gone[owner]) owner++;
        if (slow && left)
            snprintf(t, sizeof t, "Player %d's %s: they were taken out so the match runs smoothly.", port + 1, why);
        else if (slow)
            snprintf(t, sizeof t, "Player %d's %s: they were taken out. You're the only one here.", port + 1, why);
        else if (!left)
            snprintf(t, sizeof t, "Player %d left the match: you're the only one here. Back / View (Esc) or holding Start leaves too.", port + 1);
        else if (port < owner && owner == g_me)
            snprintf(t, sizeof t, "Player %d (the host) left the match: you're the host now.", port + 1);
        else
            snprintf(t, sizeof t, "Player %d left the match.", port + 1);
        video_toast(t);
    }
    free(b);
    return 0;
}

/* read whatever has arrived, without waiting (each frame: the margins are measured when inputs arrive) */
static void drain(void) {
    for (int round = 0; round < 64 && !g_lost; round++) {
        fd_set fds;
        FD_ZERO(&fds);
        sock_t maxs = 0;
        int any = 0;
        for (int i = 0; i < 4; i++)
            if (g_peer[i] != BAD_SOCK) { FD_SET(g_peer[i], &fds); if (g_peer[i] > maxs) maxs = g_peer[i]; any = 1; }
        if (!any) return;
        struct timeval tv = {0, 0};
        if (select((int)maxs + 1, &fds, NULL, NULL, &tv) <= 0) return;
        for (int i = 0; i < 4; i++)
            if (g_peer[i] != BAD_SOCK && FD_ISSET(g_peer[i], &fds) && pump_one(i) < 0) {
                closesock(g_peer[i]);
                g_peer[i] = BAD_SOCK;
                lost("a player disconnected");
                return;
            }
    }
}

/* wait until every player's input for `frame` is here (up to `secs` s), reading whatever arrives */
static uint32_t g_waits;      /* (log) frames that had to wait, */
static double g_waited;       /* for this long in all, */
static double g_waited_most;  /* the longest, since the last report */
static double g_waited_on[4]; /* this second's waits, by the player whose input came last (MSG_LAG) */
void det_pace_shift(double s); /* threads.c */
static double now_sec(void) { return (double)SDL_GetPerformanceCounter() / (double)SDL_GetPerformanceFrequency(); }
/* frames the game has been steadily in a match or at the menus (not loading a stage) */
static uint32_t g_match_frames;
static uint32_t in_match_for(void) { return g_match_frames; }
static void wait_for(uint32_t frame, int secs) {
    double t0 = now_sec();
    int last = -1;
    int f_started = frame > 0;
    for (;;) {
        int missing = 0;
        for (int p = 0; p < g_players; p++)
            if (g_have[frame % RING][p] != frame + 1 && !(g_gone[p] && frame >= g_gone_from[p])) { missing = 1; last = p; }
        if (!missing || g_lost) {
            double w = now_sec() - t0;
            if (w > 0.001 && frame > 0) {
                g_waits++;
                g_waited += w;
                if (w > g_waited_most) g_waited_most = w;
                if (g_timed && f_started) det_pace_shift(w); /* the frames come this late: keep to that */
                if (last >= 0 && in_match_for() > 120) g_waited_on[last] += w; /* (not while a stage loads) */
            }
            return;
        }
        fd_set fds;
        FD_ZERO(&fds);
        sock_t maxs = 0;
        for (int i = 0; i < 4; i++)
            if (g_peer[i] != BAD_SOCK) { FD_SET(g_peer[i], &fds); if (g_peer[i] > maxs) maxs = g_peer[i]; }
        struct timeval tv = {secs, 0};
        int n = select((int)maxs + 1, &fds, NULL, NULL, &tv);
        if (n <= 0) { lost(secs > 20 ? "the other players didn't get to the match" : "no input from the other players for 20 s"); return; }
        for (int i = 0; i < 4; i++)
            if (g_peer[i] != BAD_SOCK && FD_ISSET(g_peer[i], &fds) && pump_one(i) < 0) {
                closesock(g_peer[i]);
                g_peer[i] = BAD_SOCK;
                lost("a player disconnected");
                return;
            }
    }
}

/* A hash of the game's state, enough to notice two games drifting apart: the virtual time, the game's random number
 * (0x80385AA0), its settings, scores and clock (0x802A2B60), and in a match the players. Not all of its memory: what
 * drawing leaves there differs, as each machine draws less of the others' views than of its own (bots.c). */
static uint64_t hash_words(uint64_t h, uint32_t a, uint32_t len) {
    for (uint32_t i = 0; i < len; i += 4) h = (h ^ rd32(a + i)) * 1099511628211ull;
    return h;
}
static uint64_t game_hash(void) {
    extern uint64_t rt_vtime_now(void);
    extern uint32_t g_game_state;
    uint32_t bots_player_obj(int port);
    uint64_t part[7] = {rt_vtime_now(), hash_words(1469598103934665603ull, 0x80385AA0u, 4), hash_words(1469598103934665603ull, 0x802A2B60u, 0x200)};
    for (int p = 0; p < 4 && g_game_state == 22; p++) {
        uint32_t o = bots_player_obj(p);
        if (ppc_is_ram(o)) part[3 + p] = hash_words(1469598103934665603ull, o + 0x50u, 0xB0);
    }
    if (getenv("SFA_HASH_LOG")) {
        printf("[hash] %u:", (unsigned)g_frame);
        for (int i = 0; i < 7; i++) printf(" %016llx", (unsigned long long)part[i]);
        printf("\n");
    }
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < 7; i++) h = (h ^ part[i]) * 1099511628211ull;
    return h;
}

/* A computer too slow for the match (an online game waits for its slowest player) keeps the game itself at full speed
 * and leaves out some pictures: bots.c asks as it starts drawing this player's view. Up to two pictures in a row at 60
 * fps (20 a second at worst), one at 30. What counts is the time this machine worked on the last frames, not waiting
 * for others or sleeping, over what a frame may take. SFA_NO_DROP=1 (testing): never; SFA_TEST_DROP=1: whenever it may. */
static double g_debt; /* seconds behind */
static unsigned g_drops, g_drop_run;
static void frame_worked(double t) {
    extern double g_det_slept;
    static double t0, waited0, slept0;
    double w = g_waited - waited0, s = g_det_slept - slept0, budget = rd32(0x80385AF4u) == 60 ? 1 / 59.94 : 2 / 59.94;
    if (w < 0) w = g_waited; /* (both start over every 600 frames) */
    if (s < 0) s = g_det_slept;
    double busy = t0 > 0 ? t - t0 - w - s : 0;
    t0 = t; waited0 = g_waited; slept0 = g_det_slept;
    g_debt += busy - budget;
    if (g_debt < -0.5 * budget) g_debt = -0.5 * budget;
    if (g_debt > 4 * budget) g_debt = 4 * budget;
}
int net_behind(void) {
    static int off = -1, test;
    if (off < 0) { off = getenv("SFA_NO_DROP") != NULL; test = getenv("SFA_TEST_DROP") != NULL; }
    int f60 = rd32(0x80385AF4u) == 60;
    if (off || g_drop_run >= (f60 ? 2u : 1u) || !(test || g_debt > (f60 ? 0.35 : 0.5) / 59.94)) { g_drop_run = 0; return 0; }
    g_drop_run++;
    g_drops++;
    return 1;
}

/* ---- the seamless start --------------------------------------------------------------------------------- */
#define P_DOWN 0x4
#define P_UP 0x8
#define P_A 0x100
#define P_START 0x1000
#define AUTO_LIMIT_MS 90000u /* game time: past this (a screen it doesn't know, say) the players take over */
#if RT_GAME_PAL
#define VS_MENU "m2:fn_6_6B28" /* the VS menus' update (coop.c: M2_VS) */
#else
#define VS_MENU "m2:fn_6_6918"
#endif
uint32_t coop_menu_object(void);
const char *rt_func_containing(uint32_t addr);
/* a press held for a while, as a person would, by the game's clock (the same on every copy; the controller is read
 * many times a frame): buttons 200 ms of every 700, directions 450 of 1000 (with the stick, which menus also read) */
#define PRESS(k) (n % 700 < 200)
#define PRESS_DIR(k) (n % 1000 < 450)
/* this frame's buttons on port 1: a press now and then, by the menu screen showing (the menu
 * object's +0x50; +0x20 its update function). All of it is the game's own state, so every copy presses alike. */
static uint16_t auto_press(uint32_t n /* ms of game time */, int *done) {
    uint32_t o = coop_menu_object();
    if (!o) return PRESS(30) ? P_START : 0; /* the logos and the intro */
    uint32_t scr = rd8(o + 0x50);
    int vs = !strcmp(rt_func_containing(rd32(o + 0x20)), VS_MENU);
    if (scr == 0x5B) return PRESS(20) ? P_START : 0; /* PRESS START */
    if (scr == 0x5D) { /* the title menu, waiting (5E: moving): VS. MODE is its second row (+0x52) */
        uint32_t row = rd8(o + 0x52);
        if (row != 1) return PRESS_DIR(12) ? (row < 1 ? P_DOWN : P_UP) : 0;
        return PRESS(20) ? P_A : 0;
    }
    if (vs && scr == 0x24 && g_back) { *done = 1; return 0; } /* back to the Online menu: it's on this screen */
    if (vs && scr == 0x24) { /* Number of Players: the room's (rows 2, 3, 4) */
        uint32_t row = rd8(0x802995F0u), want = (uint32_t)(g_players - 2);
        if (row != want) return PRESS_DIR(12) ? (row < want ? P_DOWN : P_UP) : 0;
        return PRESS(20) ? P_A : 0;
    }
    if (vs && scr == 0x26) return PRESS(30) ? P_A : 0; /* VS Setup: as it is */
    if (vs && (scr == 0x27 || scr == 0x28)) *done = 1; /* with 3 or 4 players it asks for teams: the host picks */
    if (vs && scr == 0x0C) *done = 1; /* Select Stage */
    return 0;
}
static void auto_pads(uint8_t *st) {
    if (!g_auto_tb0) g_auto_tb0 = rt_timebase();
    uint32_t n = (uint32_t)((rt_timebase() - g_auto_tb0) / 40500u); /* ms */
    int done = n >= AUTO_LIMIT_MS;
    uint16_t b = auto_press(n, &done);
    for (int port = 0; port < 4; port++) {
        uint8_t *dst = st + port * 12;
        memset(dst, 0, 12);
        dst[10] = (uint8_t)(port < g_players || port == 0 ? 0 : 0xFF);
    }
    st[0] = (uint8_t)(b >> 8);
    st[1] = (uint8_t)b;
    if (b & P_DOWN) st[3] = (uint8_t)(int8_t)-100;
    if (b & P_UP) st[3] = 100;
    if (!done) return;
    if (g_back) {
        g_back = 0;
        g_back_ready = 1;
        g_auto_show = 0;
        g_det_fast = 0;
        video_audio_mute(0);
        printf("[netplay] back at the menus after %u ms of game time (%.1f s)\n", n, (SDL_GetTicks64() - g_auto_t0) / 1000.0);
        fflush(stdout);
        return;
    }
    g_auto = 0;
    g_auto_show = 2;
    g_det_fast = 0;
    video_audio_mute(0);
    printf("[netplay] %s after %u ms of game time (%.1f s): the match starts here\n", n >= AUTO_LIMIT_MS ? "menus not finished" : "at Select Stage",
           n, (SDL_GetTicks64() - g_auto_t0) / 1000.0);
    fflush(stdout);
}
int netplay_starting(void) { return g_auto_show; }
int netplay_back_ready(void) { int r = g_back_ready; g_back_ready = 0; return r; } /* (online.c) */

/* ---- leaving a match: the Back / View button (Escape) asks, A leaves, B stays ------------------------------ */
static int g_leaving;            /* the question is up (online.c draws it) */
static uint16_t g_leave_hold;    /* buttons that answered it, kept from the game until let go */
int netplay_leaving(void) { /* 1: the host's question, 2: anyone else's (they can't pause) */
    if (!g_leaving) return 0;
    int owner = 0;
    while (owner < g_players - 1 && g_gone[owner]) owner++;
    return g_me == owner ? 1 : 2;
}
int video_back_pressed(void);
void online_leave_restart(void); /* online.c */
static void leave_match(void) {
    printf("[netplay] leaving the match\n");
    fflush(stdout);
    for (int i = 0; i < 4; i++)
        if (g_peer[i] != BAD_SOCK) { closesock(g_peer[i]); g_peer[i] = BAD_SOCK; }
    online_leave_restart(); /* (doesn't return) */
}
/* this machine's controller, before it's sent: the question takes it while it's up */
static void leave_pads(uint8_t *local) {
    uint16_t b = (uint16_t)(local[0] << 8 | local[1]);
    static uint16_t prev;
    uint16_t edge = b & ~prev;
    prev = b;
    static uint32_t start_held; /* or Start: held for 2 seconds by the host (a press pauses the game for everyone), */
    start_held = (b & P_START) && !g_leaving ? start_held + 1 : 0;
    int ask = video_back_pressed();
    if (start_held == (g_net_fps60 == 0 ? 60u : 120u)) { ask = 1; g_leave_hold = P_START; }
    int owner = 0; /* pressed by anyone else (only the host's Start reaches the game: netplay_pads) */
    while (owner < g_players - 1 && g_gone[owner]) owner++;
    if (g_me != owner && (edge & P_START) && !g_leaving) { ask = 1; g_leave_hold = P_START; }
    if (ask) {
        g_leaving = !g_leaving;
        if (!g_leaving) g_leave_hold = b;
    } else if (g_leaving && (edge & P_A)) {
        leave_match();
    } else if (g_leaving && (edge & 0x200 /* B */)) {
        g_leaving = 0;
        g_leave_hold = b;
    }
    g_leave_hold &= b;
    if (g_leaving) { memset(local, 0, 10); return; }
    if (g_leave_hold) {
        b &= (uint16_t)~g_leave_hold;
        local[0] = (uint8_t)(b >> 8);
        local[1] = (uint8_t)b;
    }
}

/* Between matches the menus are the host's: the other players' controllers only count while choosing their
 * pilots (Select Player, screens 06 and 07). The menus are up when their draw ran since the last read. */
uint32_t coop_menu_draws(void);
/* 2: everything; 1: Start (it starts the match from Select Player too); 0: nothing */
static int g_menus_up; /* the menus are showing (not a match) */
static int others_locked_out(void) {
    static uint32_t seen;
    uint32_t d = coop_menu_draws();
    int menus = d != seen;
    seen = d;
    g_menus_up = menus;
    if (!menus) return 0;
    uint32_t o = coop_menu_object();
    if (!o || strcmp(rt_func_containing(rd32(o + 0x20)), VS_MENU)) return 0;
    uint32_t scr = rd8(o + 0x50);
    return scr != 0x06 && scr != 0x07 ? 2 : 1;
}

/* PADRead (hle.c), after the live input is in status[]: send this machine's controller for a later frame
 * and replace all four ports with the players' inputs for this frame. */
void netplay_pads(uint32_t status) {
    if (!g_netplay && g_back) { /* after leaving a match: on to the Online menu, as fast as it goes */
        if (!g_auto_t0) {
            g_auto_t0 = SDL_GetTicks64();
            g_det_fast = 1;
            video_audio_mute(1);
        }
        auto_pads(ppc_ram(status));
        return;
    }
    if (!g_netplay) return;
    uint8_t *st = ppc_ram(status);
    if (g_auto) {
        if (!g_auto_t0) {
            g_auto_t0 = SDL_GetTicks64();
            g_det_fast = !(getenv("SFA_ROOM_AUTO_SLOW") != NULL);
            video_audio_mute(1);
        }
        auto_pads(st);
        return;
    }
    uint8_t local[12];
    memcpy(local, st, 12); /* this machine's controller is its port 1 */
    static int leave_at = -1; /* SFA_LEAVE_AT=<frame> (testing): leave the match then */
    if (leave_at < 0) leave_at = getenv("SFA_LEAVE_AT") ? atoi(getenv("SFA_LEAVE_AT")) : 0;
    if (leave_at && g_frame == (uint32_t)leave_at) leave_match();
    leave_pads(local);
    uint32_t f = g_frame++;
    static int first_delay = -1;
    if (first_delay < 0) { first_delay = g_delay; g_sent_to = (uint32_t)g_delay; }
    { /* a match running (22) or the menus (6): not a stage loading, where a slower disk makes the others wait */
        extern uint32_t g_game_state;
        static uint32_t last_state;
        g_match_frames = (g_game_state == 22 || g_game_state == 6) && g_game_state == last_state ? g_match_frames + 1 : 0;
        last_state = g_game_state;
    }
    if (g_timed) {
        static int test_slow = -1; /* SFA_TEST_SLOW=<ms>: a machine that needs this much longer for each frame */
        if (test_slow < 0) test_slow = getenv("SFA_TEST_SLOW") ? atoi(getenv("SFA_TEST_SLOW")) : 0;
        if (test_slow) rt_sleep_us((unsigned)test_slow * 1000);
        if (!g_lost) timed_send(f, local, in_match_for() > 120);
    } else if (!g_lost) { /* this frame's controller goes out for f + delay, and for any frames a higher delay skipped */
        for (uint32_t t = g_sent_to; t <= f + (uint32_t)g_delay; t++) {
            store(t, g_me, local);
            broadcast_input(t, g_me, local, -1, g_delay);
        }
        if (f + (uint32_t)g_delay + 1 > g_sent_to) g_sent_to = f + (uint32_t)g_delay + 1;
    }
    if (!g_timed && f < (uint32_t)first_delay) { /* the first frames: nobody has pressed anything yet (the room's first delay) */
        uint8_t idle[12] = {0};
        for (int p = 0; p < g_players; p++) store(f, p, idle);
    }
    g_need = f;
    drain();
    if (g_timed) timed_pace(f);
    if (g_slow > 0) { /* time sync: this game is ahead, lose a little time each frame */
        double s = g_slow < 0.0015 ? g_slow : 0.0015;
        det_pace_shift(s);
        g_slow -= s;
        g_slowed += s;
    }
    wait_for(f, f == 0 && g_auto_show ? 180 : 20); /* the first frame after the seamless start: others may still be on their way */
    if (g_auto_show) {
        g_auto_show = 0;
        printf("[netplay] everyone is at Select Stage\n");
        fflush(stdout);
        video_toast(g_me == 0 ? "You're the host: you pick the stage and start the match. To leave: Back / View (Esc), or hold Start."
                              : "The host picks the stage and starts the match. To leave: Back / View (Esc), or hold Start.");
    }
    frame_worked(now_sec());
    if (f % 600 == 599) { /* (log) how much this machine waited for the others: stutter, if it's a lot */
        static double t_last;
        double t = now_sec(), fps = t_last > 0 ? 600 / (t - t_last) : 0;
        /* this machine's own work per frame: the time not spent waiting on others or for the next frame. Near the
         * frame's length (16.7 ms), it's the machine that can't keep up, not the connection */
        extern double g_det_slept;
        double busy = t_last > 0 ? (t - t_last - g_waited - g_det_slept) / 600 * 1000 : 0;
        g_det_slept = 0;
        t_last = t;
        char line[280];
        if (g_timed)
            snprintf(line, sizeof line, "%.1f fps; waited on %u frames, %.0f ms in all, longest %.0f ms; delay %d (%u changes); "
                     "%d behind, %d waiting, lead %d; caught up %u times; busy %.1f ms/frame", fps, g_waits, g_waited * 1000,
                     g_waited_most * 1000, g_delay, g_delay_changes, g_t_behind, (int)(g_t_next - f) - 1, g_t_lead, g_t_fasts, busy);
        else
        snprintf(line, sizeof line, "%.1f fps; waited on %u frames, %.0f ms in all, longest %.0f ms; margin %.1f frames here, %.1f there; "
                 "slowed %.0f ms; delay %d (%u changes); busy %.1f ms/frame", fps, g_waits, g_waited * 1000, g_waited_most * 1000, g_my_margin,
                 g_their_margin[g_me == 0 ? 1 : 0], g_slowed * 1000, g_delay, g_delay_changes, busy);
        size_t ln = strlen(line);
        snprintf(line + ln, sizeof line - ln, "; %u pictures left out", g_drops);
        g_drops = 0;
        printf("[netplay] last 10 s: %s\n", line);
        if (g_relay && !g_lost) { /* the room server logs it: how a match ran, on every machine */
            char m[320];
            int n = snprintf(m, sizeof m, "player %d, %s: %s", g_me + 1,
#ifdef _WIN32
                             "Windows",
#else
                             "Linux",
#endif
                             line);
            send_msg(g_peer[0], MSG_STATS, m, (uint32_t)(n < (int)sizeof m ? n : (int)sizeof m - 1));
        }
        g_slowed = 0;
        fflush(stdout);
        g_waits = 0;
        g_waited = g_waited_most = 0;
    }
    for (int port = 0; port < 4; port++) {
        uint8_t *dst = st + port * 12;
        if (port < g_players && g_have[f % RING][port] == f + 1) {
            memcpy(dst, g_in[f % RING][port], 12);
            dst[10] = 0; /* connected */
        } else {
            memset(dst, 0, 12);
            dst[10] = (uint8_t)(port < g_players ? 0 : 0xFF); /* players who left read as idle; others unplugged */
        }
    }
    if (!g_lost && g_have[f % RING][g_me] == f + 1) { /* instant aim (aim.c): this player's inputs still on their way */
        static uint8_t mine[RING][12];
        static uint32_t mine_to;
        uint32_t to = f + (uint32_t)g_delay; /* what timed_send sent: always frame `to`, and any skipped before it */
        if (mine_to > to || mine_to + RING <= to) mine_to = to;
        for (; mine_to <= to; mine_to++) memcpy(mine[mine_to % RING], local, 12);
        uint8_t next[24][12];
        int n = 0;
        for (uint32_t t = f + 1; t < g_sent_to && n < 24; t++, n++)
            memcpy(next[n], g_have[t % RING][g_me] == t + 1 ? g_in[t % RING][g_me] : mine[t % RING], 12);
        aim_inputs(g_in[f % RING][g_me], (const uint8_t (*)[12])next, n);
    }
    /* The host runs the match: only their Start reaches the game (it starts matches, and pauses them, and the pause
     * menu's Quit ends the match for everyone). If the host left, the next player in line takes over. The others
     * leave with Back / View or by holding Start (leave_pads, before this). */
    int owner = 0;
    while (owner < g_players - 1 && g_gone[owner] && f >= g_gone_from[owner]) owner++;
    int lock = others_locked_out();
    { /* the last one here, back at the menus (the match quit or over): out of the room, to the Online menu */
        int others = 0;
        for (int p = 0; p < g_players; p++) if (p != g_me && !g_gone[p]) others++;
        static uint32_t menus_for;
        extern uint32_t g_game_state; /* hle.c: 6 at the menus, 12 and up in a match (its pause menu too) */
        menus_for = g_players > 1 && !others && g_menus_up && g_game_state < 12 ? menus_for + 1 : 0;
        if (menus_for == 30) { printf("[netplay] alone at the menus: leaving the room\n"); leave_match(); }
    }
    for (int port = 0; port < 4; port++) {
        if (port == owner) continue;
        uint8_t *dst = st + port * 12;
        if (lock == 2) memset(dst, 0, 10);
        else dst[0] &= (uint8_t)~(P_START >> 8);
    }
    if (f % 60 == 30 && !g_lost) { /* compare hashes about once a second */
        uint64_t h = game_hash();
        unsigned slot = (f / 60) % HSLOTS;
        g_hash_mine[slot] = h;
        g_hash_frame[slot] = f + 1;
        for (int p = 0; p < g_players; p++) if (p != g_me) compare(slot, p);
        uint8_t m[15];
        put32(m, f);
        put32(m + 4, (uint32_t)(h >> 32));
        put32(m + 8, (uint32_t)h);
        m[12] = (uint8_t)g_me;
        if (g_timed) timed_tune();
        else tune_delay();
        if (g_relay && !g_timed) { /* the room server: who this game waited on this second (it takes out a player who stalls all) */
            uint8_t lag[8];
            for (int p = 0; p < 4; p++) {
                double ms = g_waited_on[p] * 1000;
                uint16_t v = (uint16_t)(ms > 65000 ? 65000 : ms);
                lag[p * 2] = (uint8_t)(v >> 8);
                lag[p * 2 + 1] = (uint8_t)v;
                g_waited_on[p] = 0;
            }
            send_msg(g_peer[0], MSG_LAG, lag, sizeof lag);
        }
        if (g_margin_n) { /* time sync: this second's average margin */
            g_my_margin = g_margin_sum / g_margin_n;
            g_margin_sum = 0;
            g_margin_n = 0;
            for (int p = 0; p < g_players; p++) if (p != g_me && !g_gone[p]) sync_check(p);
        }
        int16_t mm = (int16_t)(g_my_margin < -90 ? -32000 : g_my_margin * 16);
        m[13] = (uint8_t)((uint16_t)mm >> 8);
        m[14] = (uint8_t)mm;
        if (g_host && !g_relay) { for (int p = 1; p < g_players; p++) if (g_peer[p] != BAD_SOCK) send_msg(g_peer[p], MSG_HASH, m, sizeof m); }
        else send_msg(g_peer[0], MSG_HASH, m, sizeof m);
    }
}

/* the menu (online.c) closes the room connection when the player backs out of the online screens */
void netplay_room_disconnect(void) {
    g_cancel = 1;
    room_disconnect();
}
const char *netplay_room_name(void) { return g_room_name; }
const char *netplay_room_default_server(void) { return ROOM_SERVER; }
void netplay_room_set_server(const char *addr) {
    room_lock();
    snprintf(g_room_server, sizeof g_room_server, "%s", addr ? addr : "");
    room_unlock();
}

/* this machine's player (0-3) in a network game, -1 when there's none */
int netplay_local_port(void) { return g_netplay ? g_me : -1; }
