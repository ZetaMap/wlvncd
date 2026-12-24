/** The part that talks to the network, without privileges. */

#pragma once
#include <stdint.h>

#include <pango/pangocairo.h>
#include <rfb/rfb.h>

#include "common.h"


// region frontend.c

/** What the client sees: the login screen, or the session. */
extern rfbScreenInfoPtr screen;

/** Must be done before dropping the privileges. */
void initServer(void);
void setSize(int width, int height);
/** Runs the frontend until the client leaves. The client is the standard input. */
_Noreturn void serve(int manager, bool isLocal);

// end region
// region greeter.c

void initGreeter(int channel);
/** Shows the login screen, from the beginning. `isIdle` to explain why. */
void startGreeter(bool isIdle);
void greeterMessage(const struct message *message);
void greeterKey(uint32_t key);
void greeterPointer(int x, int y, int buttons);

// end region
// region drawing.c

/** Size of the login screen. */
enum { PANEL_W = 480, PANEL_H = 336 };
/** Order matters, custom themes are defined like this. */
enum { BACKGROUND, PANEL, FIELD, TEXT, DIM, ACCENT, WARN, SELECTED, TRACK, COLORS };
/** How to handle a text larger than its area. `TYPED` keeps the end visible, for what is being typed. */
enum { WRAP, LINE, CENTERED, TYPED };

extern uint32_t colors[COLORS];

/** `dark` if `NULL`. */
void setTheme(const char *value);
/** Must be done again after another theme or screen size. Cairo draws directly in the image that LibVNCServer sends. */
void initPanel(void);
/** Sends what was drawn. */
void showPanel(void);

void fillRect(double x, double y, double w, double h, uint32_t color);
void fillCircle(double x, double y, double radius, uint32_t color);
/** @return the size of the text. */
PangoRectangle drawText(int x, int y, int width, int mode, int size, uint32_t color, const char *text);

// end region
