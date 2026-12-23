/**
 * wlvncd, a VNC login manager for headless Wayland sessions.
 *
 * systemd starts one process per client, with the socket as standard input. It splits itself in two:
 * - the frontend, without privileges: network and encryption (client.c), login screen (greeter.c), and relay with the
 *   session (frontend.c).
 * - the manager, as root: accounts, PAM and sessions (manager.c). It never reads anything from the network.
 *
 * The client keeps the same connection from the login screen to the session, and back after a logout. A Wayland session
 * cannot be handed over to another compositor, but the VNC socket doesn't belong to Wayland, so we only change what is
 * behind.
 */

#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>


// region common.c

/** What is exchanged between the two processes. */
enum {
  // From the manager
  MSG_USER,     // An account to list, with its saved layout and language. `value` is the user id
  MSG_READY,    // No more accounts, or no more session
  MSG_ASK,      // PAM needs an answer. `value` tells if it can be displayed, `name` is the user if known
  MSG_SAY,      // PAM has something to say
  MSG_FAILED,   // Must login again. An empty text means that the session cannot start, `value` if there is no desktop
  MSG_SESSION,  // Logged in, comes with a connection to the VNC server of the session. `value` is the idle timeout
  // From the frontend
  MSG_LOGIN,    // Starts an authentication. An empty name lets PAM ask it
  MSG_ANSWER,
  MSG_CANCEL,   // Instead of an answer
  MSG_RESUME,   // The session closed our connection. Maybe just a crash of its VNC server, so ask a new one
  MSG_LEAVE,    // Same, but the client must not go back to it
};

/** Sent as is, one per packet. The last fields are what the user selected, and are always filled by the frontend. */
struct message {
  int type, value;
  char name[128], text[1024];
  char layout[32], language[32];
  bool layoutTouched, languageTouched;
};

void sendMessage(int channel, const struct message *message, int fd);
/** @return `false` if the other process is gone. `fd` can be `NULL` if nothing is expected. */
bool receiveMessage(int channel, struct message *message, int *fd);

/** @return the value of a setting, or `NULL` if missing or disabled. */
char *setting(const char *name);
/** @return the value in seconds, or `-1` if disabled or invalid. The unit is required: s, m, h or d. */
int duration(const char *name, const char *value);
/** @return whether the value is in the list of this setting. */
bool isChoice(const char *name, const char *value);
/** Languages can be given without encoding. */
void localeName(char *to, size_t size, const char *language);

// end region
// region frontend.c

/** Runs the frontend until the client leaves. The client is the standard input. */
_Noreturn void serve(int manager, bool isLocal);

// end region
// region client.c

enum { SET_FORMAT = 0, SET_ENCODINGS = 2, UPDATE_REQUEST, KEY_EVENT, POINTER_EVENT, CUT_TEXT };
enum { SET_DESKTOP_SIZE = 251, QEMU_EVENT = 255 };
enum { ENC_RAW = 0, ENC_COPY = 1, ENC_RRE = 2, ENC_TIGHT = 7, ENC_ZRLE = 16 };
enum { ENC_DESKTOP_SIZE = -223, ENC_LAST_RECT = -224, ENC_CURSOR = -239, ENC_QEMU_KEY = -258,
       ENC_EXT_DESKTOP_SIZE = -308 };
enum { ENC_EXT_CLIPBOARD = -1063131698 };
enum { SEC_NONE = 1, SEC_VENCRYPT = 19, SEC_X509_NONE = 260 };
enum { MAX_ENCODINGS = 256 };

/** Everything the client told us, because it must be repeated to the VNC server of each session. */
extern struct client {
  int screenW, screenH;
  uint8_t format[20], encodings[4 + 4 * MAX_ENCODINGS];
  bool rre, tight, zrle, resizable;
  /** An update was requested, so we have the right to send one. `refresh` if everything is wanted. */
  bool waiting, refresh;
} client;

struct buffer { uint8_t *data; size_t size, capacity; };
/** @return where to write the new bytes. The previous content can be moved. */
uint8_t *append(struct buffer *buffer, size_t size);

int u16(const uint8_t *b);
uint32_t u32(const uint8_t *b);
uint8_t *putRect(uint8_t *to, int x, int y, int w, int h, int encoding);
/** Converts a color to the pixel format asked by the client. */
uint8_t *putPixel(uint8_t *to, uint32_t color);
int pixelSize(void);

void loadCertificate(void);
void negotiate(bool isLocal);
/** @return whether there is already received data, not visible by poll(). */
bool isClientBuffered(void);
/** Reads one message, and remembers what is useful in `client`. @return `NULL` if there is nothing for us yet. */
const uint8_t *readClientMessage(size_t *size);
/** Exits if the client is gone. */
void writeClient(const void *from, size_t size);
/** Tells to the client that this is not an error, then exits. */
_Noreturn void closeClient(void);

// end region
// region greeter.c

/** Size of the login screen. */
enum { PANEL_W = 480, PANEL_H = 336 };

void initGreeter(int channel);
/** Shows the login screen, from the beginning. `isIdle` to explain why. */
void startGreeter(bool isIdle);
void greeterClientMessage(const uint8_t *message);
void greeterManagerMessage(const struct message *message);

// end region
