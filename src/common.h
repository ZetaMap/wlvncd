#pragma once
#include <stdbool.h>


// region messages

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

// end region
// region settings

/** @return the value of a setting, or `NULL` if missing or disabled. */
char *setting(const char *name);
/** @return the values separated by spaces, empty if missing or disabled. */
char **settingList(const char *name);
/** @return the value in seconds, or `-1` if disabled or invalid. The unit is required: s, m, h or d. */
int duration(const char *name, const char *value);
/** @return whether the value is in the list of this setting. */
bool isChoice(const char *name, const char *value);
/** Languages can be given without encoding. */
char *localeName(const char *language);

// end region
