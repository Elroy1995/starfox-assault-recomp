/* runtime.h - services shared by the host runtime's source files. */
#ifndef RUNTIME_H
#define RUNTIME_H

#include "ppc.h"

/* Define a host implementation of a guest function listed in hle_overrides.txt. */
#define HLE(name) void F_##name(Ctx *c)

void rt_fatal(const char *fmt, ...);
void rt_console_putc(char ch);
const char *rt_func_name(uint32_t addr);
const char *rt_func_containing(uint32_t addr); /* name of the function holding a code address */
void rt_count_report(void); /* SFA_COUNT_CALLS: print and reset the call counts */
void rt_fp_apply_mode(void); /* the guest's FPU mode on this host thread (see hle.c) */
void rt_prof_stall(uint32_t gap_ms); /* SFA_PROFILE: report what the guest ran during a frame hitch */
void rt_dump_trace(void);
void rt_sleep_us(unsigned us);

/* Boot */
void rt_boot_setup(const char *root);

/* Threads and interrupts (threads.c) */
void rt_threads_init(Ctx *main_ctx);
Ctx *rt_current_ctx(void);
void rt_raise_interrupt(int n);

/* Devices (runtime.c) */
void rt_vi_retrace(void);
uint32_t rt_mmio_get(uint32_t off, int size);
void rt_mmio_set(uint32_t off, uint32_t v, int size);

/* ARAM, audio interface and AX (runtime.c, ax.c) */
#define RT_ARAM_SIZE 0x01000000u
const uint8_t *rt_aram(void);
void rt_ai_tick(void);
uint64_t rt_ai_next_deadline(void);  /* timebase tick when the current AI buffer ends, 0 if idle */
void rt_ax_command_list(uint32_t cl);
void video_audio_push(const int16_t *interleaved_be_ok, int frames);

/* Disc drive (dvd.c) */
void rt_dvd_init(const char *root);        /* root: an extracted disc folder or a disc image */
uint8_t *rt_disc_alloc(uint32_t offset, uint32_t len); /* disc bytes into a new host buffer */
int rt_dvd_write(uint32_t off, uint32_t v, int size);
void rt_dvd_stats(unsigned long *reads, unsigned long *bytes);

/* hle.c: --stage=N starts stage N of the game's stage table in place of Mission 1's first stage */
extern int g_start_stage;
/* launcher.c: the start screen. found: a disc already found, or NULL. Returns 1 to play (with
 * disc_out and *fullscreen set), 0 to quit, -1 if it couldn't open a window. */
int launcher_run(const char *found, int *fullscreen, char *disc_out, size_t disc_n);
int launcher_fps60(void); /* the start screen's saved frame-rate choice */
int launcher_tex_upscale(void); /* the saved texture upscaling: 0 off, 2 or 4 */
/* Controller layouts (video.c): user/gamecontrollerdb.txt, if there, after the game controller subsystem
 * starts; a joystick SDL has no layout for gets a common one when it's connected (SDL_JOYDEVICEADDED). */
void input_load_mappings(void);
void input_generic_mapping(int device_index);
int launcher_msaa(void); /* the saved anti-aliasing: MSAA samples, 0 off */
int launcher_widescreen(void); /* the saved aspect: 0 4:3, 1 16:9, 2 21:9 */
int launcher_coop(void); /* the saved story co-op choice: 1 two players */
int launcher_draw_far(void); /* the saved draw distance: 1 far (3 times the game's) */
int launcher_language(void); /* the saved language for the European disc (0 English, 1 German, ...) */
int rt_disc_id(const char *path, char *id); /* a disc image's or folder's ID (7 bytes), or 0 */
const char *rt_version_region(const char *id); /* USA, Europe, or NULL for another disc */
const char *rt_version_exe(const char *id); /* "" this program, the other version's program, or NULL */
int launcher_res_scale(void); /* the saved internal resolution: 1-4 times, 0 Auto */
extern int g_force_60fps; /* hle.c: 60 fps option from the launcher (SFA_60FPS overrides) */

/* netplay.c: online rooms through the room server */
#define NET_MAX_ROOMS 50
typedef struct { char code[8], host[20]; int players, max, ping; } NetRoomInfo;
typedef struct {
    int state;               /* 0 off, 1 connecting, 2 connected (no room), 3 in a room, 4 match starting,
                              * 5 the game must restart with `ticket` to start the match, -1 failed */
    char ticket[96];
    char code[8];            /* in a room: its code, the others below */
    int pub, max, slot, n;   /* slot: this player's (0 = the room's host) */
    char names[4][20];
    int pings[4];
    NetRoomInfo rooms[NET_MAX_ROOMS]; /* the last room list, lowest ping first */
    int nrooms, my_ping;
    unsigned list_serial;    /* bumped by each room list */
    char error[120];         /* the last thing the server turned down */
    unsigned error_serial;
} NetRooms;
int netplay_room_connect(const char *name);
void netplay_room_get(NetRooms *out);
int netplay_room_list(void);
int netplay_room_create(int public_room, int max_players);
int netplay_room_join(const char *code);
int netplay_room_quick(void);
int netplay_room_kick(int slot);
int netplay_room_start(int restart); /* restart: from the game's menu (every game restarts into the match) */
void netplay_room_disconnect(void);
void netplay_room_set_server(const char *addr); /* "host[:port]" */
const char *netplay_room_name(void);
int netplay_room_leave(void);

#endif
