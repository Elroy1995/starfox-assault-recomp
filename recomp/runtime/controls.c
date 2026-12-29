/* controls.c - which keys and controller buttons work the GameCube's controls.
 *
 * Every GameCube control (the buttons, the D-pad, L and R, the stick's and the C-stick's four directions) has two
 * keys and one controller input: a button, or one direction of a stick or trigger. They're chosen on the start
 * screen's Controls page (launcher.c) and kept in user/controls.cfg; every controller uses the same choice, and the
 * keyboard is player 1's. L and R have a light press too (the GameCube's triggers are analog, with a click at the
 * end: an Arwing banks on a light press and rolls on the click), for controllers whose triggers are plain buttons,
 * as the Switch Pro Controller's; nothing is on those two until it's chosen. Without the file they are what they always were. Giving a control an input that another
 * one has swaps the two, so none is lost. Escape and F11 can't be chosen (leaving a match, full screen). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL.h>
#include "runtime.h"
#include "gx.h"
#include "controls.h"

typedef struct { const char *id, *label; uint16_t bit; int key[2]; int pad; } Control;
#define AXP(a) (CTL_AXIS | (a) * 2)     /* an axis' positive half: right, down, a trigger */
#define AXN(a) (CTL_AXIS | (a) * 2 | 1) /* the negative half: left, up */
#define PAD_NONE (-1) /* no controller input */
#define LIGHT 200    /* how far a light press goes: just short of the click (see controls_pad_read) */
enum { I_L = 5, I_R = 6, I_L_LIGHT = 7, I_R_LIGHT = 8, I_STICK = 14, I_CSTICK = 18 };
static const Control k_controls[CTL_COUNT] = {
    {"a", "A", 0x100, {SDL_SCANCODE_SPACE, SDL_SCANCODE_J}, SDL_CONTROLLER_BUTTON_A},
    {"b", "B", 0x200, {SDL_SCANCODE_K, SDL_SCANCODE_BACKSPACE}, SDL_CONTROLLER_BUTTON_B},
    {"x", "X", 0x400, {SDL_SCANCODE_L, 0}, SDL_CONTROLLER_BUTTON_X},
    {"y", "Y", 0x800, {SDL_SCANCODE_I, 0}, SDL_CONTROLLER_BUTTON_Y},
    {"z", "Z", 0x10, {SDL_SCANCODE_Z, 0}, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER},
    {"l", "L", 0x40, {SDL_SCANCODE_Q, 0}, AXP(SDL_CONTROLLER_AXIS_TRIGGERLEFT)},
    {"r", "R", 0x20, {SDL_SCANCODE_E, 0}, AXP(SDL_CONTROLLER_AXIS_TRIGGERRIGHT)},
    {"l_light", "L (light)", 0, {0, 0}, PAD_NONE},
    {"r_light", "R (light)", 0, {0, 0}, PAD_NONE},
    {"start", "START", 0x1000, {SDL_SCANCODE_RETURN, 0}, SDL_CONTROLLER_BUTTON_START},
    {"dpad_up", "D-pad up", 0x8, {0, 0}, SDL_CONTROLLER_BUTTON_DPAD_UP},
    {"dpad_down", "D-pad down", 0x4, {0, 0}, SDL_CONTROLLER_BUTTON_DPAD_DOWN},
    {"dpad_left", "D-pad left", 0x1, {0, 0}, SDL_CONTROLLER_BUTTON_DPAD_LEFT},
    {"dpad_right", "D-pad right", 0x2, {0, 0}, SDL_CONTROLLER_BUTTON_DPAD_RIGHT},
    {"stick_up", "Stick up", 0, {SDL_SCANCODE_W, SDL_SCANCODE_UP}, AXN(SDL_CONTROLLER_AXIS_LEFTY)},
    {"stick_down", "Stick down", 0, {SDL_SCANCODE_S, SDL_SCANCODE_DOWN}, AXP(SDL_CONTROLLER_AXIS_LEFTY)},
    {"stick_left", "Stick left", 0, {SDL_SCANCODE_A, SDL_SCANCODE_LEFT}, AXN(SDL_CONTROLLER_AXIS_LEFTX)},
    {"stick_right", "Stick right", 0, {SDL_SCANCODE_D, SDL_SCANCODE_RIGHT}, AXP(SDL_CONTROLLER_AXIS_LEFTX)},
    {"c_up", "C-stick up", 0, {SDL_SCANCODE_KP_8, 0}, AXN(SDL_CONTROLLER_AXIS_RIGHTY)},
    {"c_down", "C-stick down", 0, {SDL_SCANCODE_KP_2, 0}, AXP(SDL_CONTROLLER_AXIS_RIGHTY)},
    {"c_left", "C-stick left", 0, {SDL_SCANCODE_KP_4, 0}, AXN(SDL_CONTROLLER_AXIS_RIGHTX)},
    {"c_right", "C-stick right", 0, {SDL_SCANCODE_KP_6, 0}, AXP(SDL_CONTROLLER_AXIS_RIGHTX)},
};
static int g_key[CTL_COUNT][2], g_pad[CTL_COUNT], g_loaded;
#define CONTROLS_CFG "user/controls.cfg"

static int key_ok(int sc) {
    return sc > 0 && sc < SDL_NUM_SCANCODES && sc != SDL_SCANCODE_ESCAPE && sc != SDL_SCANCODE_F11;
}

void controls_reset(void) {
    for (int i = 0; i < CTL_COUNT; i++) {
        g_key[i][0] = k_controls[i].key[0];
        g_key[i][1] = k_controls[i].key[1];
        g_pad[i] = k_controls[i].pad;
    }
    g_loaded = 1;
}

/* an input as SDL calls it: "a", "leftshoulder", "+lefttrigger", "-leftx" */
static void pad_id(int code, char *out, size_t n) {
    if (code < 0) { snprintf(out, n, "none"); return; }
    const char *s = code & CTL_AXIS ? SDL_GameControllerGetStringForAxis((SDL_GameControllerAxis)((code & 0xFF) >> 1))
                                    : SDL_GameControllerGetStringForButton((SDL_GameControllerButton)code);
    snprintf(out, n, "%s%s", code & CTL_AXIS ? (code & 1 ? "-" : "+") : "", s ? s : "");
}
static int pad_from_id(const char *s) {
    if (*s == '+' || *s == '-') {
        SDL_GameControllerAxis a = SDL_GameControllerGetAxisFromString(s + 1);
        return a == SDL_CONTROLLER_AXIS_INVALID ? -1 : *s == '-' ? AXN(a) : AXP(a);
    }
    SDL_GameControllerButton b = SDL_GameControllerGetButtonFromString(s);
    return b == SDL_CONTROLLER_BUTTON_INVALID ? -1 : (int)b;
}

void controls_load(void) {
    if (g_loaded) return;
    controls_reset();
    FILE *f = fopen(CONTROLS_CFG, "r");
    if (!f) return;
    char line[200];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq++ = 0;
        for (int i = 0; i < CTL_COUNT; i++) {
            if (!strncmp(line, "key.", 4) && !strcmp(line + 4, k_controls[i].id)) {
                int a = 0, b = 0;
                if (sscanf(eq, "%d,%d", &a, &b) < 1) continue;
                g_key[i][0] = key_ok(a) ? a : 0;
                g_key[i][1] = key_ok(b) ? b : 0;
            } else if (!strncmp(line, "pad.", 4) && !strcmp(line + 4, k_controls[i].id)) {
                int c = pad_from_id(eq);
                if (c >= 0 || !strcmp(eq, "none")) g_pad[i] = c;
            }
        }
    }
    fclose(f);
}

int controls_save(void) {
    FILE *f = fopen(CONTROLS_CFG, "w");
    if (!f) return -1;
    fprintf(f, "# The start screen's Controls page writes this. key: two SDL scancodes (0: none); pad: SDL's names, or none.\n");
    for (int i = 0; i < CTL_COUNT; i++) {
        char id[40];
        pad_id(g_pad[i], id, sizeof id);
        fprintf(f, "key.%s=%d,%d\npad.%s=%s\n", k_controls[i].id, g_key[i][0], g_key[i][1], k_controls[i].id, id);
    }
    return fclose(f) ? -1 : 0;
}

/* ---- choosing ---- */
const char *controls_label(int i) { return k_controls[i].label; }

int controls_set_key(int i, int slot, int sc) {
    controls_load();
    if (!key_ok(sc)) return -1;
    int old = g_key[i][slot], from = -1;
    for (int k = 0; k < CTL_COUNT; k++)
        for (int s = 0; s < 2; s++)
            if (g_key[k][s] == sc) { g_key[k][s] = old; if (k != i) from = k; }
    g_key[i][slot] = sc;
    /* it gave its only key for an empty place: it takes one this control can spare */
    if (from >= 0 && !g_key[from][0] && !g_key[from][1] && g_key[i][!slot]) {
        g_key[from][0] = g_key[i][!slot];
        g_key[i][!slot] = 0;
    }
    return from;
}
void controls_clear_key(int i, int slot) { controls_load(); g_key[i][slot] = 0; }
int controls_set_pad(int i, int code) {
    controls_load();
    int old = g_pad[i], from = -1;
    for (int k = 0; k < CTL_COUNT; k++)
        if (g_pad[k] == code) { g_pad[k] = old; if (k != i) from = k; }
    g_pad[i] = code;
    return from;
}

void controls_clear_pad(int i) { controls_load(); g_pad[i] = PAD_NONE; }

/* the controller input an event is, or -1 (an axis: past halfway) */
int controls_pad_event(const SDL_Event *e) {
    if (e->type == SDL_CONTROLLERBUTTONDOWN)
        return e->cbutton.button == SDL_CONTROLLER_BUTTON_GUIDE ? -1 : e->cbutton.button; /* (the system's) */
    if (e->type == SDL_CONTROLLERAXISMOTION && (e->caxis.value > 16000 || e->caxis.value < -16000))
        return e->caxis.value > 0 ? AXP(e->caxis.axis) : e->caxis.axis < SDL_CONTROLLER_AXIS_TRIGGERLEFT ? AXN(e->caxis.axis) : -1;
    return -1;
}

void controls_key_name(int i, int slot, char *out, size_t n) {
    controls_load();
    int sc = g_key[i][slot];
    const char *s = sc ? SDL_GetKeyName(SDL_GetKeyFromScancode((SDL_Scancode)sc)) : ""; /* as this keyboard has it */
    if (sc && !*s) s = SDL_GetScancodeName((SDL_Scancode)sc);
    if (sc && !*s) snprintf(out, n, "Key %d", sc);
    else snprintf(out, n, "%s", !strcmp(s, "Return") ? "Enter" : s);
}

/* the names printed on that kind of controller */
void controls_pad_name(int i, SDL_GameController *gc, char *out, size_t n) {
    controls_load();
    static const char *const xbox[] = {"A", "B", "X", "Y", "Back / View", "Guide", "Start / Menu", "Left stick press", "Right stick press",
                                       "LB", "RB", "D-pad up", "D-pad down", "D-pad left", "D-pad right", "Share",
                                       "Paddle 1", "Paddle 2", "Paddle 3", "Paddle 4", "Touchpad"};
    static const char *const axes[][2] = {{"Left stick right", "Left stick left"}, {"Left stick down", "Left stick up"},
                                          {"Right stick right", "Right stick left"}, {"Right stick down", "Right stick up"}};
    SDL_GameControllerType t = gc ? SDL_GameControllerGetType(gc) : SDL_CONTROLLER_TYPE_UNKNOWN;
    int ps = t == SDL_CONTROLLER_TYPE_PS3 || t == SDL_CONTROLLER_TYPE_PS4 || t == SDL_CONTROLLER_TYPE_PS5;
    int nin = t == SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO || t == SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_PAIR;
    int c = g_pad[i];
    const char *s = NULL;
    if (c < 0) { snprintf(out, n, "%s", ""); return; }
    if (c & CTL_AXIS) {
        int a = (c & 0xFF) >> 1;
        if (a == SDL_CONTROLLER_AXIS_TRIGGERLEFT) s = ps ? "L2" : nin ? "ZL" : "LT";
        else if (a == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) s = ps ? "R2" : nin ? "ZR" : "RT";
        else if (a < 4) s = axes[a][c & 1];
    } else if (ps) {
        switch (c) {
        case SDL_CONTROLLER_BUTTON_A: s = "Cross"; break;
        case SDL_CONTROLLER_BUTTON_B: s = "Circle"; break;
        case SDL_CONTROLLER_BUTTON_X: s = "Square"; break;
        case SDL_CONTROLLER_BUTTON_Y: s = "Triangle"; break;
        case SDL_CONTROLLER_BUTTON_BACK: s = "Share / Create"; break;
        case SDL_CONTROLLER_BUTTON_START: s = "Options"; break;
        case SDL_CONTROLLER_BUTTON_LEFTSTICK: s = "L3"; break;
        case SDL_CONTROLLER_BUTTON_RIGHTSTICK: s = "R3"; break;
        case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: s = "L1"; break;
        case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: s = "R1"; break;
        case SDL_CONTROLLER_BUTTON_MISC1: s = "Mute"; break;
        }
    } else if (nin) {
        switch (c) {
        case SDL_CONTROLLER_BUTTON_BACK: s = "Minus"; break;
        case SDL_CONTROLLER_BUTTON_START: s = "Plus"; break;
        case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: s = "L"; break;
        case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: s = "R"; break;
        case SDL_CONTROLLER_BUTTON_MISC1: s = "Capture"; break;
        }
    }
    if (!s && !(c & CTL_AXIS) && c < (int)(sizeof xbox / sizeof xbox[0])) s = xbox[c];
    snprintf(out, n, "%s", s ? s : "?");
}

/* ---- in the game (video.c) ---- */
static int8_t axis8(int v) {
    int x = v / 256;
    if (x > -20 && x < 20) x = 0; /* dead zone */
    return (int8_t)(x > 127 ? 127 : x < -127 ? -127 : x);
}
static int half(SDL_GameController *gc, int c) { /* how far an axis is in that direction (raw), or below 0 */
    int v = SDL_GameControllerGetAxis(gc, (SDL_GameControllerAxis)((c & 0xFF) >> 1));
    return c & 1 ? -v : v;
}
static int is_trigger(int c) { return ((c & 0xFF) >> 1) >= SDL_CONTROLLER_AXIS_TRIGGERLEFT; }
static int pressed(SDL_GameController *gc, int c) {
    if (c < 0) return 0;
    return c & CTL_AXIS ? half(gc, c) > 16000 : SDL_GameControllerGetButton(gc, (SDL_GameControllerButton)c);
}
static int stick_part(SDL_GameController *gc, int c) { /* 0-127 */
    if (c < 0) return 0;
    if (!(c & CTL_AXIS)) return pressed(gc, c) ? 100 : 0; /* (as the keyboard) */
    int v = axis8(half(gc, c));
    return v > 0 ? v : 0;
}
static uint8_t trigger(SDL_GameController *gc, int c) {
    if (c < 0) return 0;
    if (!(c & CTL_AXIS)) return pressed(gc, c) ? 255 : 0;
    int v = half(gc, c);
    if (v <= 0 || (!is_trigger(c) && !axis8(v))) return 0;
    return (uint8_t)(v / 128 > 255 ? 255 : v / 128);
}

/* A trigger that's a plain button (a key, a Switch Pro Controller's ZR) goes from nothing to the click at once, which a
 * GameCube trigger can't: the game sees it half pressed first. Some controls need that: with the control types that
 * shoot with R the blaster fires on the half press, and the click only charges it. So the click waits a moment, long
 * enough for the game to see the half press at 30 fps; a press let go of sooner still gets its click after that. */
#define TRAVEL_MS 40
typedef struct { const void *of; struct { uint8_t was, clicked; Uint32 from; } t[2]; } Travel;
static void travel(const void *of, PadState *p) {
    static Travel all[9];
    Travel *w = NULL;
    for (int i = 0; i < 9 && !w; i++) if (all[i].of == of) w = &all[i];
    for (int i = 0; i < 9 && !w; i++) if (!all[i].of) w = &all[i];
    if (!w) { w = &all[0]; memset(w, 0, sizeof *w); }
    w->of = of;
    Uint32 now = SDL_GetTicks();
    for (int i = 0; i < 2; i++) {
        uint8_t *v = i ? &p->trigger_r : &p->trigger_l, is = *v;
        int down = is > LIGHT;
        if (down && w->t[i].was < 60) { w->t[i].from = now | 1; w->t[i].clicked = 0; }
        w->t[i].was = is;
        if (w->t[i].from) {
            Uint32 past = now - w->t[i].from;
            if ((int32_t)past < TRAVEL_MS) { *v = LIGHT; continue; }
            if (!down && !w->t[i].clicked) { *v = 255; down = 1; w->t[i].clicked = 1; w->t[i].from = now | 1; w->t[i].from -= TRAVEL_MS; }
            else if (!down && w->t[i].clicked && past < 2 * TRAVEL_MS) { *v = 255; down = 1; }
            else w->t[i].from = 0;
        }
        if (down) p->buttons |= i ? 0x20 : 0x40; /* digital L/R click at the end of the travel */
    }
}

void controls_pad_read(SDL_GameController *gc, PadState *p) {
    controls_load();
    for (int i = 0; i < CTL_COUNT; i++)
        if (k_controls[i].bit && i != I_L && i != I_R && pressed(gc, g_pad[i])) p->buttons |= k_controls[i].bit;
    p->trigger_l = trigger(gc, g_pad[I_L]);
    p->trigger_r = trigger(gc, g_pad[I_R]);
    if (p->trigger_l < LIGHT && pressed(gc, g_pad[I_L_LIGHT])) p->trigger_l = LIGHT;
    if (p->trigger_r < LIGHT && pressed(gc, g_pad[I_R_LIGHT])) p->trigger_r = LIGHT;
    travel(gc, p);
    const int *s = &g_pad[I_STICK], *c = &g_pad[I_CSTICK]; /* up, down, left, right */
    p->stick_x = (int8_t)(stick_part(gc, s[3]) - stick_part(gc, s[2]));
    p->stick_y = (int8_t)(stick_part(gc, s[0]) - stick_part(gc, s[1]));
    p->substick_x = (int8_t)(stick_part(gc, c[3]) - stick_part(gc, c[2]));
    p->substick_y = (int8_t)(stick_part(gc, c[0]) - stick_part(gc, c[1]));
}
/* Back / View leaves an online match, unless it's one of the game's controls now (holding START leaves too) */
int controls_back_free(void) {
    controls_load();
    for (int i = 0; i < CTL_COUNT; i++) if (g_pad[i] == SDL_CONTROLLER_BUTTON_BACK) return 0;
    return 1;
}

void controls_keys_read(const Uint8 *k, PadState *p) {
    controls_load();
    int d[CTL_COUNT];
    for (int i = 0; i < CTL_COUNT; i++) {
        d[i] = (g_key[i][0] && k[g_key[i][0]]) || (g_key[i][1] && k[g_key[i][1]]);
        if (d[i] && i != I_L && i != I_R) p->buttons |= k_controls[i].bit;
    }
    if (d[I_L] || d[I_L_LIGHT]) p->trigger_l = d[I_L] ? 255 : LIGHT;
    if (d[I_R] || d[I_R_LIGHT]) p->trigger_r = d[I_R] ? 255 : LIGHT;
    travel(k, p);
    const int *s = &d[I_STICK], *c = &d[I_CSTICK];
    if (s[2]) p->stick_x = -100;
    if (s[3]) p->stick_x = 100;
    if (s[0]) p->stick_y = 100;
    if (s[1]) p->stick_y = -100;
    if (c[2]) p->substick_x = -100;
    if (c[3]) p->substick_x = 100;
    if (c[0]) p->substick_y = 100;
    if (c[1]) p->substick_y = -100;
}
