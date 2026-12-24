#define _GNU_SOURCE
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <glib.h>

#include "manager.h"

enum { MAX_TRIES = 3 };
/** Exit status of the session script. */
enum { NO_DESKTOP = 3 };

int channel, exitStatus;
pam_handle_t *pam;
bool cancelled;
struct message choices;


_Noreturn void manage(int frontend, const char *address) {
  /** Who is logged in, for `MSG_RESUME`. */
  static struct passwd user;
  static char userName[256], afterLogout[16];
  int idleTimeout = 0;
  channel = frontend;
  sendUsers();

  for (int tries=0; tries<MAX_TRIES && receiveMessage(channel, &choices, NULL);) {
    while (waitpid(-1, NULL, WNOHANG) > 0); // Leaders of closed sessions
    struct message reply = {.type = MSG_SESSION, .value = idleTimeout};

    if (choices.type == MSG_RESUME) {
      *choices.layout = 0; // Keep the current one
      int session = user.pw_name ? openSession(&user, false) : -1;
      if (session >= 0) {
        sendMessage(channel, &reply, session);
        close(session);
        continue;
      }
    }
    setPresence(NULL);
    if (choices.type == MSG_RESUME || choices.type == MSG_LEAVE) {
      if (user.pw_name && !strcmp(afterLogout, "close")) break;
      user.pw_name = NULL;
      reply.type = MSG_READY;
      sendMessage(channel, &reply, -1);
      continue;
    }
    if (choices.type != MSG_LOGIN) continue;

    user.pw_name = NULL;
    int result = authenticate(address);
    if (result == PAM_SUCCESS) {
      user = *authenticatedUser();
      user.pw_name = strncpy(userName, user.pw_name, sizeof userName - 1);
      restoreChoices(user.pw_uid);
      userSetting(&user, "LOGOUT", afterLogout);
      reply.value = idleTimeout = userDuration(&user, "IDLE_TIMEOUT");
      int session = openSession(&user, true);
      if (session < 0) {
        reply.type = MSG_FAILED;
        reply.value = WEXITSTATUS(exitStatus) == NO_DESKTOP;
      } else setPresence(&user);
      sendMessage(channel, &reply, session);
      if (session >= 0) close(session);
      tries = 0;
    } else if (!cancelled) {
      reply.type = MSG_FAILED;
      g_strlcpy(reply.text, pam_strerror(pam, result), sizeof reply.text);
      sendMessage(channel, &reply, -1);
      tries++;
    }
    pam_end(pam, result | PAM_DATA_SILENT); // Silent, as the session still uses what modules created
    pam = NULL;
  }
  _exit(0);
}
