#define _GNU_SOURCE
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <pango/pangocairo.h>
#include <xkbcommon/xkbcommon.h>

#include "wlvncd.h"

enum { ROW_TOP = 62, ROW_H = 46, ROWS = 5, BAR_H = 38, BACK_W = 240 };
enum { MAX_USERS = 64, MAX_CHOICES = 16 };
enum { CLICK = 1, WHEEL_UP = 8, WHEEL_DOWN = 16 };
/** Buttons of the bottom bar, bound to F1, F2 and F3. */
enum { LAYOUT, LANGUAGE, THEME, OPTIONS };
/** Order matters, custom themes are defined like this. */
enum { BACKGROUND, PANEL, FIELD, TEXT, DIM, ACCENT, WARN, SELECTED, TRACK, COLORS };


static const uint32_t themes[][COLORS] = {
  {0x10141c, 0x1b212d, 0x10141c, 0xf2f4f8, 0x9aa5b8, 0x5b9dff, 0xffb454, 0x2b3547, 0x4a5568}, // dark
  {0xdfe3ea, 0xffffff, 0xeef1f6, 0x1a2030, 0x5c6678, 0x1f66e0, 0xb3530a, 0xdce7fb, 0xaeb7c6}, // light
};
static uint32_t colors[COLORS];

static cairo_t *cairo;
static PangoLayout *pango;
static PangoFontDescription *font;

/** What is drawn, and what the client currently displays. */
static uint32_t panel[PANEL_H][PANEL_W], displayed[PANEL_H][PANEL_W];
static uint8_t out[sizeof panel + 64];


// region screen

/** `dark` if `NULL`. */
static void setTheme(const char *value) {
  memcpy(colors, themes[value && !strcmp(value, "light")], sizeof colors);
  client.refresh = true;
  if (!value || !strchr(value, ',')) return;

  // Custom theme. The missing colors are those of the dark one.
  for (int i=0; i<COLORS && *value; i++) {
    colors[i] = strtoul(value, (char**)&value, 16) & 0xffffff;
    if (*value == ',') value++;
  }
}

static void initScreen(void) {
  cairo_surface_t *surface = cairo_image_surface_create_for_data((uint8_t*)panel, CAIRO_FORMAT_RGB24, PANEL_W, PANEL_H,
                                                                 sizeof *panel);
  cairo = cairo_create(surface);
  pango = pango_cairo_create_layout(cairo);
  font = pango_font_description_from_string("sans-serif");
  setTheme(NULL);
}

/**
 * Only sends Raw and RRE rectangles because they are stateless. Tight and ZRLE use zlib streams living as long as the
 * connection, that the session must find untouched.
 */
static uint8_t *putBackground(uint8_t *to) {
  if (client.rre) {
    // Without any sub-rectangle, this is just a color: 20 bytes instead of 8MB
    to = putRect(to, 0, 0, client.screenW, client.screenH, ENC_RRE);
    to = mempcpy(to, "\0\0\0", 4);
    return putPixel(to, colors[BACKGROUND]);
  }

  to = putRect(to, 0, 0, client.screenW, client.screenH, ENC_RAW);
  writeClient(out, to - out);
  to = out;
  for (int x=0; x<client.screenW; x++) to = putPixel(to, colors[BACKGROUND]);
  for (int y=0; y<client.screenH; y++) writeClient(out, to - out);
  return out;
}

/** Sends what changed since the last time, but only if the client is waiting for an update. */
static void flushPanel(void) {
  if (!client.waiting) return;

  // Find the smallest area containing all changes. Usually just one character.
  int left = PANEL_W, right = 0, top = PANEL_H, bottom = 0;
  for (int y=0; y<PANEL_H; y++) {
    int start = 0, end = PANEL_W;
    if (!client.refresh) {
      if (!memcmp(panel[y], displayed[y], sizeof *panel)) continue;
      while (panel[y][start] == displayed[y][start]) start++;
      while (panel[y][end - 1] == displayed[y][end - 1]) end--;
    }
    left = MIN(left, start);
    right = MAX(right, end);
    top = MIN(top, y);
    bottom = y + 1;
  }
  if (bottom == 0) return; // The request stays valid for the next change

  int panelX = (client.screenW - PANEL_W) / 2, panelY = (client.screenH - PANEL_H) / 2;
  uint8_t header[] = {0, 0, 0, client.refresh ? 2 : 1};
  uint8_t *to = mempcpy(out, header, sizeof header);
  if (client.refresh) to = putBackground(to);
  to = putRect(to, panelX + left, panelY + top, right - left, bottom - top, ENC_RAW);
  for (int y=top; y<bottom; y++) {
    for (int x=left; x<right; x++) to = putPixel(to, panel[y][x]);
  }
  writeClient(out, to - out);

  memcpy(displayed, panel, sizeof panel);
  client.waiting = client.refresh = false;
}

// end region
// region drawing

static void setColor(uint32_t c) {
  cairo_set_source_rgb(cairo, (c >> 16) / 255.0, (c >> 8 & 0xff) / 255.0, (c & 0xff) / 255.0);
  cairo_new_path(cairo); // Drawing text leaves a current point, that would be linked to the shape
}

static void fillRect(double x, double y, double w, double h, uint32_t color) {
  setColor(color);
  cairo_rectangle(cairo, x, y, w, h);
  cairo_fill(cairo);
}

/** Clockwise from the top. A circle with `2 * G_PI`. */
static void fillArc(double x, double y, double radius, double angle, uint32_t color) {
  setColor(color);
  cairo_arc(cairo, x, y, radius, -G_PI_2, angle - G_PI_2);
  cairo_fill(cairo);
}

static void setText(int size, const char *text) {
  pango_font_description_set_absolute_size(font, size * PANGO_SCALE);
  pango_layout_set_font_description(pango, font);
  pango_layout_set_width(pango, -1);
  pango_layout_set_text(pango, text, -1);
}

static int textWidth(int size, const char *text) {
  int width;
  setText(size, text);
  pango_layout_get_pixel_size(pango, &width, NULL);
  return width;
}

/** @param width where to wrap lines, or `0`. @return the text height. */
static int drawText(int x, int y, int width, int size, uint32_t color, const char *text) {
  int height;
  setText(size, text);
  if (width) pango_layout_set_width(pango, width * PANGO_SCALE);
  pango_layout_get_pixel_size(pango, NULL, &height);
  setColor(color);
  cairo_move_to(cairo, x, y);
  pango_cairo_show_layout(cairo, pango);
  return height;
}

// end region

/** Only our own texts, PAM modules already translate theirs. The first one is the fallback. */
static const struct { const char *code, *name, *other, *back, *failed, *noDesktop, *idle; } languages[] = {
  {"en", "English", "Other user…", "← Switch account (Esc)", "Session failed to start",
   "No usable desktop on this machine", "Disconnected after inactivity"},
  {"fr", "Français", "Autre utilisateur…", "← Changer de compte (Échap)", "Échec du démarrage de la session",
   "Aucun bureau utilisable sur cette machine", "Déconnecté après inactivité"},
  {"de", "Deutsch", "Anderer Benutzer…", "← Konto wechseln (Esc)", "Sitzung konnte nicht gestartet werden",
   "Kein nutzbarer Desktop auf diesem Rechner", "Wegen Inaktivität getrennt"},
  {"es", "Español", "Otro usuario…", "← Cambiar de cuenta (Esc)", "No se pudo iniciar la sesión",
   "No hay ningún escritorio utilizable en este equipo", "Desconectado por inactividad"},
  {"it", "Italiano", "Altro utente…", "← Cambia account (Esc)", "Impossibile avviare la sessione",
   "Nessun desktop utilizzabile su questo computer", "Disconnesso per inattività"},
  {"pt", "Português", "Outro utilizador…", "← Mudar de conta (Esc)", "Falha ao iniciar a sessão",
   "Nenhum ambiente gráfico utilizável neste computador", "Desligado por inatividade"},
}, *language = languages;

static int manager;
static char host[65], locale[40];

/** `WAITING` for the manager, so only the buttons can be used. */
static enum { PICKING, ASKING, WAITING } state;
static struct { char user[128], label[1024], text[256], info[1024]; bool visible; } prompt;
/** The user was selected in the list, so there is no need to ask again its name after a failure. */
static bool isFromList;

static struct { char name[128], fullName[96], layout[32], language[32]; unsigned id; } users[MAX_USERS];
static int userCount, top, selection;
static struct { const char *choices[MAX_CHOICES]; int count, selected, x, width; bool touched; } options[OPTIONS];
/** Text typed before its question. Either while waiting for a slow PAM module, or a name that is not in the list. */
static struct { uint32_t keys[64]; int count; } early;
/** Position is relative to the panel. `pressed` only contains the new ones. */
static struct { int x, y, buttons, pressed; } mouse;


// region options

static const char *selected(int option) {
  return options[option].count ? options[option].choices[options[option].selected] : NULL;
}

static void apply(int option) {
  // The layout only concerns the session. Here, the client already sends characters and not physical keys.
  if (option == THEME) setTheme(selected(option));
  if (option != LANGUAGE) return;

  const char *name = selected(option), *system = getenv("LANG");
  localeName(locale, sizeof locale, name ? name : system ? system : "C");
  language = languages;
  for (size_t i=0; i<G_N_ELEMENTS(languages); i++) {
    if (!strncmp(languages[i].code, locale, 2)) language = &languages[i];
  }
}

static void loadOption(int option, const char *name) {
  char *value = setting(name);
  // Copied because strtok() would break it for others
  for (char *s = value ? strtok(strdup(value), " ") : NULL; s; s = strtok(NULL, " ")) {
    if (options[option].count < MAX_CHOICES) options[option].choices[options[option].count++] = s;
  }
  apply(option);
}

/** Restores what the user selected the last time, except if just changed. */
static void restore(int option, const char *saved) {
  if (options[option].touched) return;
  for (int i=0; i<options[option].count; i++) {
    if (strcmp(options[option].choices[i], saved)) continue;
    options[option].selected = i;
    apply(option);
  }
}

static bool isMouseInBar(void) {
  return mouse.x >= 0 && mouse.x < PANEL_W && mouse.y > PANEL_H - BAR_H && mouse.y < PANEL_H;
}

/** Selects the next choice if the key, or the click, is for a button. @return the changed option or `-1`. */
static int toggleOption(uint32_t key) {
  int option = key >= XKB_KEY_F1 && key < XKB_KEY_F1 + OPTIONS ? (int)(key - XKB_KEY_F1) : -1;
  if (mouse.pressed & CLICK && isMouseInBar()) {
    for (int i=0; i<OPTIONS; i++) {
      if (mouse.x >= options[i].x && mouse.x < options[i].x + options[i].width) option = i;
    }
  }
  if (option < 0 || options[option].count < 2) return -1;

  options[option].selected = (options[option].selected + 1) % options[option].count;
  options[option].touched = true;
  apply(option);
  return option;
}

// end region
// region login screen

/** Buttons are placed from right to left, and only visible when there is something to choose. */
static void drawBar(const char *info, uint32_t color) {
  drawText(32, PANEL_H - 31, 0, 13, color, info);

  int x = PANEL_W - 20;
  for (int i=OPTIONS-1; i>=0; i--) {
    if (options[i].count < 2) continue;
    const char *text = selected(i);
    if (i == LANGUAGE && !strncmp(language->code, locale, 2)) text = language->name;

    int width = i == THEME ? 30 : textWidth(13, text) + 16;
    x -= width;
    options[i].x = x;
    options[i].width = width;
    fillRect(x, PANEL_H - 36, width, 26, colors[FIELD]);

    if (i == THEME) {
      // Half-filled circle, drawn by hand as the character is missing in many fonts
      fillArc(x + 15, PANEL_H - 23, 8, 2 * G_PI, colors[TEXT]);
      fillArc(x + 15, PANEL_H - 23, 6.5, 2 * G_PI, colors[FIELD]);
      fillArc(x + 15, PANEL_H - 23, 7, G_PI, colors[TEXT]);
    } else drawText(x + 8, PANEL_H - 32, 0, 13, colors[TEXT], text);
    x -= 6;
  }
}

/** The entry after the last user is the one to type another name. */
static void drawUsers(void) {
  static const uint32_t avatars[] = {0x3d7eff, 0x2f9e6e, 0xc2571a, 0x8b5cf6, 0xc0396b, 0x0e8a9c};
  drawText(32, 20, 0, 22, colors[TEXT], host);

  for (int i=top; i<=userCount && i<top+ROWS; i++) {
    int y = ROW_TOP + (i - top) * ROW_H;
    bool isUser = i < userCount;
    const char *name = isUser ? users[i].fullName : language->other;
    if (i == selection) fillRect(20, y, PANEL_W - 40, ROW_H - 2, colors[SELECTED]);

    // No pictures: it would mean decoding files chosen by users, before any login
    char initial[8] = "+";
    if (isUser) g_utf8_strncpy(initial, name, 1);
    fillArc(48, y + 22, 16, 2 * G_PI, isUser ? avatars[users[i].id % G_N_ELEMENTS(avatars)] : colors[TRACK]);
    drawText(48 - textWidth(16, initial) / 2, y + 12, 0, 16, 0xffffff, initial);

    bool showLogin = isUser && strcmp(name, users[i].name);
    drawText(78, y + (showLogin ? 4 : 12), 0, 16, colors[TEXT], name);
    if (showLogin) drawText(78, y + 25, 0, 12, colors[DIM], users[i].name);
  }

  if (userCount >= ROWS) {
    double unit = (double)ROWS * ROW_H / (userCount + 1);
    fillRect(PANEL_W - 12, ROW_TOP + top * unit, 4, ROWS * unit, colors[TRACK]);
  }
  drawBar(prompt.info, colors[WARN]);
}

static void drawPrompt(void) {
  static char title[256], masked[3 * sizeof prompt.text];
  const char *text = prompt.text;
  snprintf(title, sizeof title, "%s%s%s", prompt.user, *prompt.user ? "@" : "", host);
  int y = 24;
  y += drawText(32, y, PANEL_W - 64, 22, colors[TEXT], title) + 14;
  y += drawText(32, y, PANEL_W - 64, 14, colors[DIM], prompt.label) + 6;
  fillRect(28, y, PANEL_W - 56, 40, colors[FIELD]);

  if (!prompt.visible) {
    char *to = masked;
    for (const char *c = text; *c; c++) {
      if ((*c & 0xc0) != 0x80) to = mempcpy(to, "•", 3); // One per character, not per byte
    }
    *to = 0;
    text = masked;
  }

  // Scroll to the end when the text is too long, to keep the cursor visible
  int width = textWidth(17, text), x = 38 - MAX(0, width - (PANEL_W - 80));
  cairo_save(cairo);
  cairo_rectangle(cairo, 34, y, PANEL_W - 68, 40);
  cairo_clip(cairo);
  drawText(x, y + 9, 0, 17, colors[TEXT], text);
  fillRect(x + width + 1, y + 9, 2, 22, colors[ACCENT]);
  cairo_restore(cairo);

  drawText(32, y + 52, PANEL_W - 64, 14, colors[WARN], prompt.info);
  drawBar(state == ASKING && (userCount || *prompt.user) ? language->back : "", colors[ACCENT]);
}

static void draw(void) {
  fillRect(0, 0, PANEL_W, PANEL_H, colors[PANEL]);
  if (state == PICKING) drawUsers();
  else drawPrompt();
  flushPanel();
}

// end region
// region manager

static void handleInput(uint32_t key);

static void clearText(void) {
  explicit_bzero(prompt.text, sizeof prompt.text); // Can be a password
}

static void sendToManager(int type, const char *name, const char *text) {
  struct message message = {.type = type};
  const char *layout = selected(LAYOUT), *lang = selected(LANGUAGE);
  snprintf(message.name, sizeof message.name, "%s", name);
  snprintf(message.text, sizeof message.text, "%s", text);
  snprintf(message.layout, sizeof message.layout, "%s", layout ? layout : "");
  snprintf(message.language, sizeof message.language, "%s", lang ? lang : "");
  message.layoutTouched = options[LAYOUT].touched;
  message.languageTouched = options[LANGUAGE].touched;
  sendMessage(manager, &message, -1);
  explicit_bzero(&message, sizeof message);
}

static void waitManager(void) {
  state = WAITING;
  prompt.visible = true;
  strcpy(prompt.label, "…");
  clearText();
  draw();
}

/** @param name can be empty, then PAM will ask it. */
static void requestLogin(const char *name) {
  if (name != prompt.user) snprintf(prompt.user, sizeof prompt.user, "%s", name);
  sendToManager(MSG_LOGIN, prompt.user, "");
  waitManager();
}

static void pickUser(void) {
  *prompt.info = 0;
  *prompt.user = 0;
  isFromList = false;
  explicit_bzero(&early, sizeof early);
  if (userCount) {
    state = PICKING;
    draw();
  } else requestLogin("");
}

/** Adds a message under the field. It will be cleared at the next answer. */
static void say(const char *message) {
  size_t length = strlen(prompt.info);
  snprintf(prompt.info + length, sizeof prompt.info - length, "%s%s", length ? "\n" : "", message);
  draw();
}

void greeterManagerMessage(const struct message *message) {
  switch (message->type) {
    case MSG_ASK: {
      state = ASKING;
      prompt.visible = message->value;
      snprintf(prompt.label, sizeof prompt.label, "%s", message->text);
      snprintf(prompt.user, sizeof prompt.user, "%s", message->name);
      clearText();
      draw();
      // Those after a validation are for the next question, and will be added again
      int count = early.count;
      early.count = 0;
      for (int i=0; i<count; i++) handleInput(early.keys[i]);
      return;
    }

    case MSG_SAY:
      say(message->text);
      return;

    case MSG_FAILED:
      say(*message->text ? message->text : message->value ? language->noDesktop : language->failed);
      early.count = 0; // It was for a question that will not come, and the next one can be visible
      requestLogin(isFromList ? prompt.user : ""); // Maybe a typo in the name, ask it again
      return;
  }
}

// end region
// region input

/** Selects the first user starting with what was typed. @return `false` if there is none. */
static bool findUser(void) {
  char start[4 * G_N_ELEMENTS(early.keys) + 4];
  int length = 0;
  for (int i=0; i<early.count; i++) length += xkb_keysym_to_utf8(early.keys[i], start + length, 8) - 1;

  for (int i=0; i<userCount; i++) {
    int user = (selection + i) % userCount;
    if (strncasecmp(users[user].fullName, start, length) && strncasecmp(users[user].name, start, length)) continue;
    selection = user;
    return true;
  }
  return false;
}

static void handlePicking(uint32_t key) {
  int oldTop = top, oldSelection = selection;
  bool isInList = mouse.x >= 0 && mouse.x < PANEL_W && mouse.y >= ROW_TOP && mouse.y < ROW_TOP + ROWS * ROW_H;
  if (!key && isInList) {
    if (mouse.pressed & WHEEL_UP && top > 0) top--;
    if (mouse.pressed & WHEEL_DOWN && top + ROWS <= userCount) top++;
    int row = top + (mouse.y - ROW_TOP) / ROW_H;
    if (row <= userCount) {
      selection = row;
      if (mouse.pressed & CLICK) key = XKB_KEY_Return;
    }
  }

  // Everything but text and modifiers
  if (key >= XKB_KEY_BackSpace && key <= XKB_KEY_End) early.count = 0;

  char utf8[8];
  switch (key) {
    case XKB_KEY_Up: case XKB_KEY_ISO_Left_Tab: selection = (selection + userCount) % (userCount + 1); break;
    case XKB_KEY_Down: case XKB_KEY_Tab: selection = (selection + 1) % (userCount + 1); break;
    case XKB_KEY_Home: selection = 0; break;
    case XKB_KEY_End: selection = userCount; break;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter:
      isFromList = selection < userCount;
      early.count = 0;
      if (isFromList) {
        // Safe because the user is already public. For a typed name, this is done by the manager after the login,
        // otherwise a button changing by itself would reveal that the account exists.
        restore(LAYOUT, users[selection].layout);
        restore(LANGUAGE, users[selection].language);
      }
      requestLogin(isFromList ? users[selection].name : "");
      return;
    default:
      if (!key || xkb_keysym_to_utf8(key, utf8, sizeof utf8) < 2 || (uint8_t)*utf8 < ' ' || *utf8 == 127) break;
      if (early.count < (int)G_N_ELEMENTS(early.keys)) early.keys[early.count++] = key;
      if (findUser()) break;
      requestLogin(""); // Not in the list. The question will receive what is already typed
      return;
  }

  // Keep the selection visible
  if (selection < top) top = selection;
  else if (selection >= top + ROWS) top = selection - ROWS + 1;
  if (top != oldTop || selection != oldSelection) draw();
}

static void handleAsking(uint32_t key) {
  if (key == XKB_KEY_Escape || (!key && mouse.pressed & CLICK && isMouseInBar() && mouse.x < BACK_W)) {
    sendToManager(MSG_CANCEL, "", "");
    clearText();
    pickUser();
    return;
  }

  char utf8[8];
  size_t length = strlen(prompt.text);
  int size = key ? xkb_keysym_to_utf8(key, utf8, sizeof utf8) - 1 : 0; // Don't count the terminator
  if (size < 1) return;
  if (*utf8 == '\r') {
    sendToManager(MSG_ANSWER, "", prompt.text);
    *prompt.info = 0;
    waitManager();
    return;
  }
  if (*utf8 == '\b') {
    // Go back to the first byte of the character
    while (length > 0 && (prompt.text[--length] & 0xc0) == 0x80);
    prompt.text[length] = 0;
  } else if ((uint8_t)*utf8 >= ' ' && *utf8 != 127 && length + size < sizeof prompt.text) {
    memcpy(prompt.text + length, utf8, size + 1);
  }
  draw();
}

static void handleInput(uint32_t key) {
  int option = toggleOption(key);
  if (option == LANGUAGE && state == ASKING) {
    // The prompts are already translated by PAM modules, so the only way to change them is to restart it
    sendToManager(MSG_CANCEL, "", "");
    requestLogin(prompt.user);
  } else if (option >= 0) draw();
  else if (state == PICKING) handlePicking(key);
  else if (state == ASKING) handleAsking(key);
  else if (key && early.count < (int)G_N_ELEMENTS(early.keys)) early.keys[early.count++] = key;
}

void greeterClientMessage(const uint8_t *message) {
  mouse.pressed = 0;
  switch (message[0]) {
    case UPDATE_REQUEST:
      flushPanel();
      return;

    // Releases are ignored
    case KEY_EVENT:
      if (message[1]) handleInput(u32(message + 4));
      return;
    case QEMU_EVENT:
      if (u16(message + 2)) handleInput(u32(message + 4));
      return;

    case POINTER_EVENT:
      mouse.x = u16(message + 2) - (client.screenW - PANEL_W) / 2;
      mouse.y = u16(message + 4) - (client.screenH - PANEL_H) / 2;
      mouse.pressed = message[1] & ~mouse.buttons;
      mouse.buttons = message[1];
      handleInput(0);
      return;
  }
}

// end region

void initGreeter(int channel) {
  initScreen();
  manager = channel;
  gethostname(host, sizeof host - 1);
  loadOption(LAYOUT, "LAYOUTS");
  loadOption(LANGUAGE, "LANGS");
  loadOption(THEME, "THEMES");

  struct message message;
  while (receiveMessage(manager, &message, NULL)) {
    if (message.type == MSG_READY) return;
    if (message.type != MSG_USER || userCount == MAX_USERS) continue;
    snprintf(users[userCount].name, sizeof users->name, "%s", message.name);
    snprintf(users[userCount].fullName, sizeof users->fullName, "%.95s", message.text);
    snprintf(users[userCount].layout, sizeof users->layout, "%s", message.layout);
    snprintf(users[userCount].language, sizeof users->language, "%s", message.language);
    users[userCount++].id = message.value;
  }
  exit(1);
}

void startGreeter(bool isIdle) {
  mouse.buttons = 0;
  client.refresh = true;
  pickUser();
  if (isIdle) say(language->idle);
}
