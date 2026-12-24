/** The part that runs as root. It never reads anything from the network. */

#pragma once
#include <pwd.h>

#include <security/pam_appl.h>

#include "common.h"

/** One file per user that already logged in. Used as session lock, and to remember the layout and language. */
#define STATE_DIR "/var/lib/wlvnc"


// region manager.c

/** The frontend, or `-1` in the process of a session. */
extern int channel;
extern pam_handle_t *pam;
/** The user interrupted the authentication. */
extern bool cancelled;
/** Last message with what the user selected. */
extern struct message choices;
/** Of the last session that didn't start. */
extern int exitStatus;

/** Runs the manager until the frontend leaves. */
_Noreturn void manage(int frontend, const char *address);

// end region
// region accounts.c

void sendUsers(void);
/** Reads a setting that accepts exceptions, as "value user:value @group:value". The last one that matches wins. */
void userSetting(const struct passwd *user, const char *name, char value[16]);
int userDuration(const struct passwd *user, const char *name);
/** For a user who typed its name, the last choices couldn't be displayed before the login. */
void restoreChoices(uid_t id);

// end region
// region login.c

/** @return the result of PAM. */
int authenticate(const char *address);
/** Must be called again after using PAM, because modules can overwrite the static result. */
struct passwd *authenticatedUser(void);

// end region
// region session.c

/** Permanently becomes the user. */
void dropPrivileges(const struct passwd *user);
/** @param user can be `NULL` when the client leaves its session. */
void setPresence(const struct passwd *user);
/**
 * Opens the session of the user.
 * @param canStart whether it must be started if there is none, `pam` is then required.
 * @return a connection to its VNC server, or `-1` if there is no session or if it doesn't start. `exitStatus` can tell
 *   why.
 */
int openSession(const struct passwd *user, bool canStart);

// end region
