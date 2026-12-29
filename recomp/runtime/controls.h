/* controls.c - which keys and controller buttons work the GameCube's controls */
#ifndef CONTROLS_H
#define CONTROLS_H
#include <SDL.h>
#include "gx.h"
#define CTL_COUNT 22
#define CTL_AXIS 0x100 /* a controller input: a button's number, or this | axis * 2 (| 1: its negative half) */
void controls_load(void); /* user/controls.cfg, once */
int controls_save(void);
void controls_reset(void); /* the usual ones */
const char *controls_label(int i);
/* give control i an input; returns the control that had it (they swap), or -1 */
int controls_set_key(int i, int slot, int scancode);
void controls_clear_key(int i, int slot);
int controls_set_pad(int i, int code);
void controls_clear_pad(int i);
int controls_pad_event(const SDL_Event *e); /* the controller input an event is, or -1 */
void controls_key_name(int i, int slot, char *out, size_t n); /* "" when there's none */
void controls_pad_name(int i, SDL_GameController *gc, char *out, size_t n); /* "" when there's none */
/* video.c: add what's pressed to p */
void controls_pad_read(SDL_GameController *gc, PadState *p);
void controls_keys_read(const Uint8 *k, PadState *p);
int controls_back_free(void);
#endif
