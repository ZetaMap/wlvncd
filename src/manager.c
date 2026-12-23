#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <locale.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/param.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <glib.h>
#include <security/pam_appl.h>

#include "wlvncd.h"

#define DAEMON_USER "wlvnc"
/** One file per user that already logged in. Used as session lock, and to remember the layout and language. */
#define STATE_DIR "/var/lib/wlvnc"

enum { MAX_LISTED = 64, MAX_TRIES = 3 };
enum { SESSION_TIMEOUT = 20, KILL_TIMEOUT = 10 }; //s


/** The frontend, or `-1` in the process of a session. */
static int channel;
static pam_handle_t *pam;
/** The user interrupted the authentication. */
static bool cancelled;
/** Last message with what the user selected. */
static struct message choices;


// region accounts

static bool isHuman(const struct passwd *user) {
  return user->pw_uid >= 1000 && user->pw_uid != 65534 /*nobody*/ &&
         !strstr(user->pw_shell, "nologin") && !strstr(user->pw_shell, "/false");
}

/** Reads what was selected at the last login. Texts are empty if there is nothing, or if it's not allowed anymore. */
static void readSaved(uid_t id, char layout[32], char language[32]) {
  char path[40];
  *layout = *language = 0;
  snprintf(path, sizeof path, STATE_DIR "/%u", id);
  FILE *file = fopen(path, "re");
  if (!file) return;
  if (fscanf(file, "%31s %31s", layout, language) != 2) *layout = *language = 0;
  fclose(file);
  if (!isChoice("LAYOUTS", layout)) *layout = 0;
  if (!isChoice("LANGS", language)) *language = 0;
}

static void sendUser(const struct passwd *user) {
  static uid_t sent[MAX_LISTED];
  static int count;
  if (!user || count == MAX_LISTED) return;
  for (int i=0; i<count; i++) {
    if (sent[i] == user->pw_uid) return;
  }
  sent[count++] = user->pw_uid;

  struct message message = {.type = MSG_USER, .value = user->pw_uid};
  int length = strcspn(user->pw_gecos, ","); // Other fields are the office, phone, etc.
  snprintf(message.name, sizeof message.name, "%s", user->pw_name);
  snprintf(message.text, sizeof message.text, "%.*s", MIN(length, 95), user->pw_gecos);
  // Users can edit their full name with chfn, so don't trust it
  if (!length || !g_utf8_validate(message.text, -1, NULL)) strcpy(message.text, message.name);
  readSaved(user->pw_uid, message.layout, message.language);
  sendMessage(channel, &message, -1);
}

static void sendUsers(void) {
  char *names = setting("USERS") ? strdup(setting("USERS")) : NULL;
  for (char *name = names ? strtok(names, " ,") : NULL; name; name = strtok(NULL, " ,")) {
    if (strcmp(name, "auto")) {
      sendUser(getpwnam(name));
      continue;
    }

    setpwent();
    for (struct passwd *user; (user = getpwent());) {
      if (isHuman(user)) sendUser(user);
    }
    // Directories like LDAP or AD are usually not enumerable, so also list those who already came
    DIR *dir = opendir(STATE_DIR);
    if (!dir) continue;
    for (struct dirent *file; (file = readdir(dir));) {
      if (*file->d_name != '.') sendUser(getpwuid(strtoul(file->d_name, NULL, 10)));
    }
    closedir(dir);
  }
  free(names);
  sendMessage(channel, &(struct message){.type = MSG_READY}, -1);
}

static bool isMember(const struct passwd *user, const char *name) {
  static gid_t groups[NGROUPS_MAX];
  int count = NGROUPS_MAX;
  struct group *group = getgrnam(name);
  if (!group || getgrouplist(user->pw_name, user->pw_gid, groups, &count) < 0) return false;
  while (count-- > 0) {
    if (groups[count] == group->gr_gid) return true;
  }
  return false;
}

/** Reads a setting that accepts exceptions, as "value user:value @group:value". The last one that matches wins. */
static void userSetting(const struct passwd *user, const char *name, char value[16]) {
  char item[160];
  *value = 0;
  for (const char *list = setting(name); list && *list; list += strspn(list, " ")) {
    int size = strcspn(list, " ");
    snprintf(item, sizeof item, "%.*s", size, list);
    list += size;
    char *exception = strrchr(item, ':');
    if (exception) {
      *exception++ = 0;
      if (*item == '@' ? !isMember(user, item + 1) : strcmp(item, user->pw_name)) continue;
    }
    snprintf(value, 16, "%.15s", exception ? exception : item);
  }
}

static int userDuration(const struct passwd *user, const char *name) {
  char value[16];
  userSetting(user, name, value);
  return duration(name, value);
}

// end region
// region authentication

/** @return `NULL` if cancelled, or if the frontend is gone. */
static char *ask(const char *label, bool visible) {
  struct message message = {.type = MSG_ASK, .value = visible};
  const char *user = NULL;
  pam_get_item(pam, PAM_USER, (const void**)&user);
  snprintf(message.name, sizeof message.name, "%s", user ? user : "");
  snprintf(message.text, sizeof message.text, "%s", label);
  sendMessage(channel, &message, -1);

  if (!receiveMessage(channel, &message, NULL)) _exit(0);
  cancelled = message.type != MSG_ANSWER;
  char *answer = cancelled ? NULL : strdup(message.text);
  explicit_bzero(message.text, sizeof message.text); // Can be a password
  choices = message;
  return answer;
}

/**
 * PAM conversation. The modules decide what to ask, so passwords, one-time codes, expired password changes and
 * anything else are all handled by the same screen.
 */
static int converse(int count, const struct pam_message **messages, struct pam_response **responses, void *_) {
  struct pam_response *answers = *responses = calloc(count, sizeof *answers);
  if (!answers) return PAM_BUF_ERR;

  for (int i=0; i<count; i++) {
    int style = messages[i]->msg_style;
    if (style == PAM_PROMPT_ECHO_ON || style == PAM_PROMPT_ECHO_OFF) {
      // Some modules insist even after a cancellation
      if (channel >= 0 && !cancelled) answers[i].resp = ask(messages[i]->msg, style == PAM_PROMPT_ECHO_ON);
      if (answers[i].resp) continue;
      free(answers);
      *responses = NULL;
      return PAM_CONV_ERR;
    }
    if (channel < 0 || cancelled) continue;
    struct message message = {.type = MSG_SAY};
    snprintf(message.text, sizeof message.text, "%s", messages[i]->msg);
    sendMessage(channel, &message, -1);
  }
  return PAM_SUCCESS;
}

/** Replaces the default delay after a failure, to not freeze the screen when the user has just cancelled. */
static void failDelay(int result, unsigned micros, void *_) {
  if (result != PAM_SUCCESS && !cancelled) usleep(micros);
}

static int authenticate(const char *address) {
  static const struct pam_conv conversation = {converse, NULL};
  char locale[40];
  if (*choices.language) {
    localeName(locale, sizeof locale, choices.language);
    unsetenv("LANGUAGE"); // Has priority over the locale for translations
  }
  setlocale(LC_ALL, *choices.language ? locale : "");

  cancelled = false;
  if (pam_start("wlvnc", *choices.name ? choices.name : NULL, &conversation, &pam) != PAM_SUCCESS) _exit(1);
  pam_set_item(pam, PAM_RHOST, address);
  pam_set_item(pam, PAM_FAIL_DELAY, failDelay);
  int result = pam_authenticate(pam, 0);
  if (result == PAM_SUCCESS) result = pam_acct_mgmt(pam, 0);
  if (result == PAM_NEW_AUTHTOK_REQD) result = pam_chauthtok(pam, PAM_CHANGE_EXPIRED_AUTHTOK);
  return result;
}

/** Must be called again after using PAM, because modules can overwrite the static result. */
static struct passwd *authenticatedUser(void) {
  const char *name = NULL;
  pam_get_item(pam, PAM_USER, (const void**)&name);
  struct passwd *user = name ? getpwnam(name) : NULL;
  if (!user) _exit(1);
  return user;
}

// end region
// region session

/** Held while the client uses its session, and closed by the kernel in any case. So the leader knows if it's alone. */
static int presence = -1;

static void presencePath(char path[40], uid_t id) { snprintf(path, 40, STATE_DIR "/.%u", id); }

/** @param user can be `NULL` when the client leaves its session. */
static void setPresence(const struct passwd *user) {
  char path[40];
  if (presence >= 0) close(presence);
  presence = -1;
  if (!user) return;
  presencePath(path, user->pw_uid);
  presence = open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC); // Fails if the session has no timeout
  if (presence >= 0 && write(presence, "", 1) < 0) setPresence(NULL);
}

/**
 * Waits for the end of the session, or closes it when there is no client for too long.
 * Clients open a FIFO for writing, so the kernel tells when the last one is gone, no matter how.
 */
static void superviseSession(pid_t session, const char *path, int fifo, int timeout) {
  int process = syscall(SYS_pidfd_open, session, 0);
  bool isUsed = false;
  // The first client needs time to come
  struct timespec delay = {MAX(timeout, SESSION_TIMEOUT), 0};

  while (process >= 0) {
    struct pollfd sources[] = {{process, POLLIN, 0}, {fifo, isUsed ? 0 : POLLIN, 0}};
    int count = ppoll(sources, 2, isUsed ? NULL : &delay, NULL);
    if (count < 0 || sources[0].revents) break;
    if (count == 0) {
      fprintf(stderr, "Closing the session, without client for %lds\n", (long)delay.tv_sec);
      kill(-session, SIGTERM);
      for (int i=0; !kill(-session, 0); i++) {
        waitpid(session, NULL, WNOHANG); // Else it still counts as alive
        if (i == KILL_TIMEOUT * 50) kill(-session, SIGKILL);
        usleep(20000);
      }
      break;
    }

    if (isUsed) {
      // A FIFO stays in this state once all writers are gone, so open it again. This must be done before closing the
      // old one, to not lose what a new client could have written.
      int old = fifo;
      fifo = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
      close(old);
      isUsed = false;
    } else {
      char ignored[64];
      int size;
      while ((size = read(fifo, ignored, sizeof ignored)) > 0);
      isUsed = size < 0; // Else the end of file: already gone
    }
    delay.tv_sec = timeout;
  }

  waitpid(session, NULL, 0);
}

/** Permanently becomes the user. */
static void dropPrivileges(const struct passwd *user) {
  if (initgroups(user->pw_name, user->pw_gid) ||
      setresgid(user->pw_gid, user->pw_gid, user->pw_gid) ||
      setresuid(user->pw_uid, user->pw_uid, user->pw_uid)) _exit(1);
}

static void execSession(void) {
  struct passwd *user = authenticatedUser();
  const char *geometry = setting("GEOM");
  char locale[40];

  environ = pam_getenvlist(pam);
  setenv("HOME", user->pw_dir, 1);
  setenv("SHELL", user->pw_shell, 1);
  setenv("USER", user->pw_name, 1);
  setenv("LOGNAME", user->pw_name, 1);
  setenv("PATH", "/usr/local/bin:/usr/bin:/bin", 0);
  setenv("GEOM", geometry ? geometry : "1920x1080", 1);
  if (*choices.layout) setenv("LAYOUT", choices.layout, 1);
  if (*choices.language) {
    localeName(locale, sizeof locale, choices.language);
    setenv("LANG", locale, 1);
    unsetenv("LANGUAGE");
    unsetenv("LC_ALL");
  }

  dropPrivileges(user);
  if (chdir(user->pw_dir) && chdir("/")) _exit(1);
  execl(user->pw_shell, user->pw_shell, "-lc", "exec " PREFIX "/libexec/wlvnc-session", NULL);
  _exit(127);
}

/**
 * Starts the session in another process, that will survive to this one.
 * It stays root to close the PAM session at the end. By opening it, pam_systemd moves the process to its own scope,
 * so systemd will not kill it when the client leaves.
 */
static pid_t startSession(void) {
  pid_t leader = fork();
  if (leader) return leader;

  close(channel);
  channel = -1;
  setsid();
  pam_putenv(pam, "XDG_SESSION_TYPE=wayland");
  pam_putenv(pam, "XDG_SESSION_CLASS=user");
  if (pam_setcred(pam, PAM_ESTABLISH_CRED) || pam_open_session(pam, 0)) _exit(1);

  char path[40];
  struct passwd *user = authenticatedUser();
  int timeout = userDuration(user, "DISCONNECTED_TIMEOUT"), fifo = -1;
  presencePath(path, user->pw_uid);
  unlink(path); // Can come from a session that had a timeout
  if (timeout >= 0 && !mkfifo(path, 0600)) fifo = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);

  pid_t session = fork();
  if (session == 0) {
    setpgid(0, 0);
    execSession();
  }
  if (fifo >= 0) superviseSession(session, path, fifo, timeout);
  else waitpid(session, NULL, 0);
  pam_close_session(pam, 0);
  pam_setcred(pam, PAM_DELETE_CRED);
  pam_end(pam, 0);
  _exit(0);
}

/** For everything in the directory of the user, until `becomeRoot`. */
static void becomeUser(const struct passwd *user) {
  if (initgroups(user->pw_name, user->pw_gid) || setegid(user->pw_gid) || seteuid(user->pw_uid)) _exit(1);
}

static void becomeRoot(void) {
  if (seteuid(0) || setegid(0) || setgroups(0, NULL)) _exit(1);
}

/**
 * Applies the selected layout to an already running session.
 * The keymap comes from the virtual keyboard of wayvnc, so restarting only wayvnc is enough and applications are kept.
 * The session script restarts it as soon as it exits, after reading the layout file.
 * @return whether wayvnc is restarting, so the socket is not valid anymore.
 */
static bool changeLayout(int socket, const char *dir) {
  char path[48], current[64] = "";
  if (!*choices.layout) return false;

  snprintf(path, sizeof path, "%s/layout", dir);
  int file = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (file < 0) return false;
  if (read(file, current, sizeof current - 1) < 0) *current = 0;
  current[strcspn(current, "\n")] = 0;
  bool changed = strcmp(current, choices.layout) && !ftruncate(file, 0) && !lseek(file, 0, SEEK_SET);
  if (changed) dprintf(file, "%s\n", choices.layout);
  close(file);
  if (!changed) return false;

  // The kernel knows who is listening on the other side, no need of a pid file
  struct ucred wayvnc;
  socklen_t size = sizeof wayvnc;
  if (getsockopt(socket, SOL_SOCKET, SO_PEERCRED, &wayvnc, &size) || wayvnc.pid < 2) return false;
  if (kill(wayvnc.pid, SIGTERM)) return false;
  while (!kill(wayvnc.pid, 0)) usleep(5000); // Else we could connect to the dying one
  return true;
}

/** @return a connection to the wayvnc of the user, or `-1` if not ready. */
static int connectSession(const struct passwd *user) {
  char dir[40];
  struct sockaddr_un address = {.sun_family = AF_UNIX};
  snprintf(dir, sizeof dir, "/run/user/%u/wlvnc", user->pw_uid);
  snprintf(address.sun_path, sizeof address.sun_path, "%s/vnc", dir);
  int session = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

  // This MUST be done as the user, who owns the directory and could replace the socket by a link to the one of someone
  // else, that has no password
  becomeUser(user);
  bool connected = !connect(session, (struct sockaddr*)&address, sizeof address);
  if (connected && changeLayout(session, dir)) connected = false;
  becomeRoot();
  if (connected) return session;
  close(session);
  return -1;
}

/**
 * Opens the session of the user.
 * @param canStart whether it must be started if there is none, `pam` is then required.
 * @return a connection to its wayvnc, or `-1` if there is no session or if it doesn't start.
 */
static int openSession(const struct passwd *user, bool canStart) {
  char path[40];
  snprintf(path, sizeof path, STATE_DIR "/%u", user->pw_uid);
  int lock = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600), session = -1;
  if (lock < 0) return -1;
  if (canStart && (*choices.layout || *choices.language) && !ftruncate(lock, 0)) {
    dprintf(lock, "%s %s\n", *choices.layout ? choices.layout : "-", *choices.language ? choices.language : "-");
  }

  pid_t leader = 0;
  for (int i=0; i<SESSION_TIMEOUT*50; i++) {
    // The lock is inherited by the session's leader and released by the kernel when it ends, even after a crash.
    // So being able to take it means that there is no session, and simultaneous logins cannot start two of them.
    // Must be tried each time, because the previous session can still be closing.
    if (!leader && !flock(lock, LOCK_EX | LOCK_NB)) {
      if (!canStart) break;
      leader = startSession();
      // From now, only the leader must hold it
      close(lock);
      lock = -1;
    }
    session = connectSession(user);
    if (session >= 0 || (leader && waitpid(leader, NULL, WNOHANG) == leader)) break;
    usleep(20000);
  }
  if (lock >= 0) close(lock);
  return session;
}

/** For a user who typed its name, the last choices couldn't be displayed before the login. */
static void restoreChoices(uid_t id) {
  char layout[32], language[32];
  readSaved(id, layout, language);
  if (*layout && !choices.layoutTouched) strcpy(choices.layout, layout);
  if (*language && !choices.languageTouched) strcpy(choices.language, language);
  // They become arguments of the session, so only accept what is allowed by the settings
  if (!isChoice("LAYOUTS", choices.layout)) *choices.layout = 0;
  if (!isChoice("LANGS", choices.language)) *choices.language = 0;
}

// end region

_Noreturn static void manage(int frontend, const char *address) {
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
      if (session < 0) reply.type = MSG_FAILED;
      else setPresence(&user);
      sendMessage(channel, &reply, session);
      if (session >= 0) close(session);
      tries = 0;
    } else if (!cancelled) {
      reply.type = MSG_FAILED;
      snprintf(reply.text, sizeof reply.text, "%s", pam_strerror(pam, result));
      sendMessage(channel, &reply, -1);
      tries++;
    }
    pam_end(pam, result | PAM_DATA_SILENT); // Silent, as the session still uses what modules created
    pam = NULL;
  }
  _exit(0);
}

int main(void) {
  const char *address = getenv("REMOTE_ADDR") ?: "?"; // Given by systemd
  const struct passwd *user = getpwnam(DAEMON_USER);
  int pair[2];
  if (!user) {
    fprintf(stderr, "User '" DAEMON_USER "' is missing, run systemd-sysusers\n");
    return 1;
  }
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair)) return 1;

  // When the frontend exits, systemd kills the manager as it remains in the same service
  if (fork() == 0) {
    close(pair[0]);
    dup2(open("/dev/null", O_RDWR | O_CLOEXEC), STDIN_FILENO);
    manage(pair[1], address);
  }
  close(pair[1]);

  loadCertificate();
  dropPrivileges(user);
  prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
  serve(pair[0], !strncmp(address, "127.", 4) || !strcmp(address, "::1"));
}
