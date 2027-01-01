/*
 * xbased — the console's keyboard on the touch screen (Android): the one
 * plugged into player 1's controller (slots=keyboard, native/dev/usbkbd.c),
 * for the games one writes in with it, such as Phantasy Star Online. Three
 * fingers tapped on the screen show it over the game, and tapped again put
 * it away. Without it in a slot there is none.
 */
#ifndef NC_TOUCH_KBD_H
#define NC_TOUCH_KBD_H

#ifdef __ANDROID__
#include <SDL3/SDL.h>
#include <stdbool.h>

/* a finger's event in a game: the keyboard's keys, what the controller
 * takes (touch_event), and the tap of three over both. True if it was one of
 * these' */
bool touch_kbd_event(const SDL_Event *e);
/* on the screen, or not: every key let go (a run's start, a menu, Android's
 * back) */
void touch_kbd_show(bool on);
bool touch_kbd_shown(void);
/* a height of the screen under it (720ths): no control of touch.c's there */
bool touch_kbd_over(float y0, float y1);
/* The keys held for the title: a real keyboard's and this one's, by their
 * HID usages (nc_kbd_set), into down */
void touch_kbd_keys(const bool *real, bool down[SDL_SCANCODE_COUNT]);
/* over the game, in the overlay's frame (touch_draw) */
void touch_kbd_draw(void);
#endif
#endif
