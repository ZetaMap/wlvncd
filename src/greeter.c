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

enum { ROW_TOP = 62, ROW_H = 46, ROWS = 5, BAR_H = 38 };
enum { MAX_USERS = 64, MAX_CHOICES = 16 };
enum { CLICK = 1, WHEEL_UP = 8, WHEEL_DOWN = 16 };
/** Buttons of the bottom bar, bound to F1, F2 and F3. */
enum { LAYOUT, LANGUAGE, THEME, OPTIONS, BUTTON_W = 78, BUTTONS_X = PANEL_W - 14 - OPTIONS * BUTTON_W };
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


// region screen

/** `dark` if `NULL`. */
static void setTheme(const char *value) {
  memcpy(colors, themes[value && !strcmp(value, "light")], sizeof colors);
  if (!value || !strchr(value, ',')) return;

  // Custom theme. The missing colors are those of the dark one.
  for (int i=0; i<COLORS && *value; i++) {
    colors[i] = strtoul(value, (char**)&value, 16) & 0xffffff;
    if (*value == ',') value++;
  }
}

/** Cairo draws directly in the image that LibVNCServer sends. */
static void initScreen(void) {
  if (screen->width < PANEL_W || screen->height < PANEL_H) setSize(1280, 720);
  int stride = screen->width * 4;
  char *panel = screen->frameBuffer + (screen->height - PANEL_H) / 2 * stride + (screen->width - PANEL_W) / 2 * 4;
  cairo_surface_t *surface = cairo_image_surface_create_for_data((uint8_t*)panel, CAIRO_FORMAT_RGB24, PANEL_W, PANEL_H,
                                                                 stride);
  if (cairo) {
    g_object_unref(pango);
    cairo_destroy(cairo);
  }
  cairo = cairo_create(surface);
  cairo_surface_destroy(surface);
  pango = pango_cairo_create_layout(cairo);
  rfbFillRect(screen, 0, 0, screen->width, screen->height, colors[BACKGROUND]);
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

/** How to handle a text larger than its area. `TYPED` keeps the end visible, for what is being typed. */
enum { WRAP, LINE, CENTERED, TYPED };

/** @return the size of the text. */
static PangoRectangle drawText(int x, int y, int width, int mode, int size, uint32_t color, const char *text) {
  PangoRectangle area;
  pango_font_description_set_absolute_size(font, size * PANGO_SCALE);
  pango_layout_set_font_description(pango, font);
  pango_layout_set_width(pango, width * PANGO_SCALE);
  pango_layout_set_alignment(pango, mode == CENTERED ? PANGO_ALIGN_CENTER : PANGO_ALIGN_LEFT);
  pango_layout_set_ellipsize(pango, mode == WRAP ? PANGO_ELLIPSIZE_NONE : mode == TYPED ? PANGO_ELLIPSIZE_START :
                                                                                          PANGO_ELLIPSIZE_END);
  pango_layout_set_text(pango, text, -1);
  pango_layout_get_pixel_extents(pango, NULL, &area);
  setColor(color);
  cairo_move_to(cairo, x, y);
  pango_cairo_show_layout(cairo, pango);
  return area;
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
static struct { const char *choices[MAX_CHOICES]; int count, selected; bool touched; } options[OPTIONS];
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
  if (option == THEME) {
    setTheme(selected(option));
    initScreen();
  }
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
    if (mouse.x >= BUTTONS_X) option = MIN((mouse.x - BUTTONS_X) / BUTTON_W, OPTIONS - 1);
  }
  if (option < 0 || options[option].count < 2) return -1;

  options[option].selected = (options[option].selected + 1) % options[option].count;
  options[option].touched = true;
  apply(option);
  return option;
}

// end region
// region login screen

/** Buttons are only visible when there is something to choose. */
static void drawBar(const char *info, uint32_t color) {
  drawText(32, PANEL_H - 31, BUTTONS_X - 36, LINE, 13, color, info);
  for (int i=0; i<OPTIONS; i++) {
    if (options[i].count < 2) continue;
    bool isTranslated = i == LANGUAGE && !strncmp(language->code, locale, 2);
    int x = BUTTONS_X + i * BUTTON_W;
    fillRect(x, PANEL_H - 36, BUTTON_W - 6, 26, colors[FIELD]);
    drawText(x, PANEL_H - 32, BUTTON_W - 6, CENTERED, 13, colors[TEXT], isTranslated ? language->name : selected(i));
  }
}

/** The entry after the last user is the one to type another name. */
static void drawUsers(void) {
  static const uint32_t avatars[] = {0x3d7eff, 0x2f9e6e, 0xc2571a, 0x8b5cf6, 0xc0396b, 0x0e8a9c};
  drawText(32, 20, PANEL_W - 64, LINE, 22, colors[TEXT], host);

  for (int i=top; i<=userCount && i<top+ROWS; i++) {
    int y = ROW_TOP + (i - top) * ROW_H;
    bool isUser = i < userCount, showLogin = isUser && strcmp(users[i].fullName, users[i].name);
    if (i == selection) fillRect(20, y, PANEL_W - 40, ROW_H - 2, colors[SELECTED]);

    // No pictures: it would mean decoding files chosen by users, before any login
    char initial[8] = "+";
    if (isUser) g_utf8_strncpy(initial, users[i].fullName, 1);
    setColor(isUser ? avatars[users[i].id % G_N_ELEMENTS(avatars)] : colors[TRACK]);
    cairo_arc(cairo, 48, y + 22, 16, 0, 2 * G_PI);
    cairo_fill(cairo);
    drawText(32, y + 12, 32, CENTERED, 16, 0xffffff, initial);

    drawText(78, y + (showLogin ? 4 : 12), PANEL_W - 110, LINE, 16, colors[TEXT],
             isUser ? users[i].fullName : language->other);
    if (showLogin) drawText(78, y + 25, PANEL_W - 110, LINE, 12, colors[DIM], users[i].name);
  }

  if (userCount >= ROWS) {
    double unit = (double)ROWS * ROW_H / (userCount + 1);
    fillRect(PANEL_W - 12, ROW_TOP + top * unit, 4, ROWS * unit, colors[TRACK]);
  }
  drawBar(prompt.info, colors[WARN]);
}

static void drawPrompt(void) {
  static char title[256], text[3 * sizeof prompt.text];
  char *end = stpcpy(text, prompt.visible ? prompt.text : "");
  for (int i=prompt.visible ? 0 : g_utf8_strlen(prompt.text, -1); i>0; i--) end = stpcpy(end, "•");
  snprintf(title, sizeof title, "%s%s%s", prompt.user, *prompt.user ? "@" : "", host);

  int y = 24;
  y += drawText(32, y, PANEL_W - 64, WRAP, 22, colors[TEXT], title).height + 14;
  y += drawText(32, y, PANEL_W - 64, WRAP, 14, colors[DIM], prompt.label).height + 6;
  fillRect(28, y, PANEL_W - 56, 40, colors[FIELD]);
  int width = drawText(38, y + 9, PANEL_W - 80, TYPED, 17, colors[TEXT], text).width;
  fillRect(39 + width, y + 9, 2, 22, colors[ACCENT]);
  drawText(32, y + 52, PANEL_W - 64, WRAP, 14, colors[WARN], prompt.info);
  drawBar(state == ASKING && (userCount || *prompt.user) ? language->back : "", colors[ACCENT]);
}

static void draw(void) {
  fillRect(0, 0, PANEL_W, PANEL_H, colors[PANEL]);
  if (state == PICKING) drawUsers();
  else drawPrompt();
  cairo_surface_flush(cairo_get_target(cairo));
  int x = (screen->width - PANEL_W) / 2, y = (screen->height - PANEL_H) / 2;
  rfbMarkRectAsModified(screen, x, y, x + PANEL_W, y + PANEL_H);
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

void greeterMessage(const struct message *message) {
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
  if (key == XKB_KEY_Escape || (!key && mouse.pressed & CLICK && isMouseInBar() && mouse.x < BUTTONS_X)) {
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
    char *last = g_utf8_find_prev_char(prompt.text, prompt.text + length);
    if (last) *last = 0;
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

void greeterKey(uint32_t key) {
  mouse.pressed = 0;
  handleInput(key);
}

void greeterPointer(int x, int y, int buttons) {
  mouse.x = x - (screen->width - PANEL_W) / 2;
  mouse.y = y - (screen->height - PANEL_H) / 2;
  mouse.pressed = buttons & ~mouse.buttons;
  mouse.buttons = buttons;
  handleInput(0);
}

// end region

void initGreeter(int channel) {
  font = pango_font_description_from_string("sans-serif");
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
  initScreen();
  pickUser();
  if (isIdle) say(language->idle);
}
