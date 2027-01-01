/*
 * xbased — the touch screen's controller (Android): the Xbox controller's
 * sticks, d-pad, buttons and triggers over the game, played with the
 * fingers, and its editor (each control moved and sized, all of them
 * seen through as much as set).
 *
 * It plays a player: one set to it (pad.p1=touch), or player 1 on auto
 * while no controller is connected. Its buttons work the menus too.
 *
 * Settings (xbased.ini): touch=auto (in the games and the menus), game (the
 * games only), menus (the menus only), off; touch.opacity=10..100 (60);
 * touch.vibrate=1 (the device's vibrator while it plays), always (with any
 * controller too), 0 (the device still);
 * touch.sticks=buttons (L3 and R3 on the screen, moved and sized as the
 * rest; the sticks steer only: their clicks came by accident in a game
 * played on both, #854) or tap (a stick tapped twice and held is its click);
 * touch.layout=<name>:<x>,<y>,<size>;...
 * as the editor left it (each control's offset from its place, in 720ths
 * of the screen's height, and its size in percent).
 */
#ifndef NC_TOUCH_H
#define NC_TOUCH_H

#ifdef __ANDROID__
#include "native/app/ui/config.h"
#include "native/app/ui/input_map.h"
#include "native/dev/usb.h"
#include <SDL3/SDL.h>
#include <stdbool.h>

/* the settings above, read again (the game's start, the in-game menu's close);
 * vibrate: touch.vibrate's value (NULL: 1); sticks: touch.sticks's (NULL: buttons) */
void touch_config(const char *mode, int opacity, const char *layout, const char *vibrate, const char *sticks);
/* touch.vibrate=always: the device's vibrator takes player 1's rumble
 * whatever controller plays (#836) */
bool touch_vibrate_always(void);
/* the player it plays now (im_touch_player), -1 none */
void touch_set_player(int p);
/* the menus' screens (true) or the game (false): where touch= has it shown;
 * menu_button: its menu button there (a game's menu, which it closes) */
void touch_in_menus(bool menus, bool menu_button);
/* drawn now (the setting, the player it plays, the editor) */
bool touch_shown(void);
/* a point of the window (pixels) on one of its controls, or a finger on one
 * now: the fingers' own mouse there isn't the menus' pointer */
bool touch_at(float px, float py);
/* a finger's event: true if the controller took it */
bool touch_event(const SDL_Event *e);
/* its buttons and sticks into its player's state, over what the rest gave
 * (the menus: into an empty one, read as a controller's) */
void touch_pad(NcPadState *s);
/* ... into a light gun's inputs (IG_*) instead, over what the rest gave, as
 * a gamepad's are by default: RT the trigger (and A: a gun's trigger is its
 * A), LT the reload, the right stick the sight, the left one the gun's */
void touch_gun(float v[IG_INPUTS]);
/* the overlay's frame (ui_begin done): the controls, or the editor */
void touch_draw(void);
/* a player's rumble (the strengths sent to a controller): the device's
 * vibrator, the touch controller's player's while it shows, player 1's on
 * touch.vibrate=always (one player's a frame) */
void touch_rumble(uint16_t l, uint16_t r);
/* every finger let go, as if lifted: a menu that takes the screen (its
 * fingers' lifts go to it) */
void touch_release_all(void);
/* a stick tapped in the menus since the last ask: a tap for what's under it,
 * where the pointer is (a list's row: a stick left them out of reach, #851) */
bool touch_take_tap(void);
/* the controller's menu button pressed since the last ask */
bool touch_take_menu(void);
/* the editor on (from the in-game menu, or the settings), until its Done */
void touch_edit(bool on);
/* what the editor sets, into a settings file's lines: the layout, the
 * opacity and the sticks' clicks */
void touch_store(Config *c);
bool touch_editing(void);
/* The settings' own way to what the editor sets for all the controls at
 * once: their size in percent (the one most of them have), d steps of 10
 * bigger or smaller, each control from its own; everything as it came */
int touch_size(void);
void touch_size_step(Config *c, int d);
void touch_reset(Config *c);
/* this phone in a box, with the controls on its screen to scale, as set */
void touch_preview(float x, float y, float w, float h);
#endif
#endif
