#define _GNU_SOURCE
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <glib.h>

#include "manager.h"

#define SESSION_SCRIPT PREFIX "/libexec/wlvnc-session"

enum { SESSION_TIMEOUT = 20, KILL_TIMEOUT = 10 }; //s


/** Held while the client uses its session, and closed by the kernel in any case. So the leader knows if it's alone. */
static int presence = -1;

static void presencePath(char path[40], uid_t id) { snprintf(path, 40, STATE_DIR "/.%u", id); }

void setPresence(const struct passwd *user) {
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
      return;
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
}

void dropPrivileges(const struct passwd *user) {
  if (initgroups(user->pw_name, user->pw_gid) ||
      setresgid(user->pw_gid, user->pw_gid, user->pw_gid) ||
      setresuid(user->pw_uid, user->pw_uid, user->pw_uid)) _exit(1);
}

static void execSession(void) {
  struct passwd *user = authenticatedUser();
  static const char *names[] = {"GEOM", "SESSION", "VNC"};
  const char *values[] = {setting("GEOM"), setting("SESSION"), setting("VNC")};

  environ = pam_getenvlist(pam);
  setenv("HOME", user->pw_dir, 1);
  setenv("SHELL", user->pw_shell, 1);
  setenv("USER", user->pw_name, 1);
  setenv("LOGNAME", user->pw_name, 1);
  setenv("PATH", "/usr/local/bin:/usr/bin:/bin", 0);
  for (int i=0; i<3; i++) {
    if (values[i]) setenv(names[i], values[i], 1);
  }
  if (*choices.layout) setenv("LAYOUT", choices.layout, 1);
  if (*choices.language) {
    setenv("LANG", localeName(choices.language), 1);
    unsetenv("LANGUAGE");
    unsetenv("LC_ALL");
  }

  dropPrivileges(user);
  if (chdir(user->pw_dir) && chdir("/")) _exit(1);
  execl(user->pw_shell, user->pw_shell, "-lc", "exec " SESSION_SCRIPT, NULL);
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
  // Not known yet. The session sets the real one in its environment, that desktops then use instead of this one.
  pam_putenv(pam, "XDG_SESSION_TYPE=tty");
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
  int status = 0;
  waitpid(session, &status, 0);
  pam_close_session(pam, 0);
  pam_setcred(pam, PAM_DELETE_CRED);
  pam_end(pam, 0);
  _exit(WEXITSTATUS(status));
}

/** Until `becomeRoot`. */
static void becomeUser(const struct passwd *user) {
  if (initgroups(user->pw_name, user->pw_gid) || setegid(user->pw_gid) || seteuid(user->pw_uid)) _exit(1);
}

static void becomeRoot(void) {
  if (seteuid(0) || setegid(0) || setgroups(0, NULL)) _exit(1);
}

/**
 * Applies the selected layout to an already running session. How depends on the desktop, so the session script does it.
 * @return whether the VNC server is restarting, so the connection is not valid anymore.
 */
static bool changeLayout(const struct passwd *user) {
  int status;
  char dir[32];
  if (!*choices.layout) return false;

  pid_t script = fork();
  if (script == 0) {
    snprintf(dir, sizeof dir, "/run/user/%u", user->pw_uid);
    dropPrivileges(user);
    clearenv();
    setenv("PATH", "/usr/local/bin:/usr/bin:/bin", 1);
    setenv("XDG_RUNTIME_DIR", dir, 1);
    setenv("LAYOUT", choices.layout, 1);
    execl(SESSION_SCRIPT, SESSION_SCRIPT, "layout", NULL);
    _exit(127);
  }
  return waitpid(script, &status, 0) == script && !status;
}

/** @return a connection to the VNC server of the user, or `-1` if not ready. */
static int connectSession(const struct passwd *user) {
  struct sockaddr_un address = {.sun_family = AF_UNIX};
  snprintf(address.sun_path, sizeof address.sun_path, "/run/user/%u/wlvnc/vnc", user->pw_uid);
  int session = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

  // This MUST be done as the user, who owns the directory and could replace the socket by a link to the one of someone
  // else, that has no password
  becomeUser(user);
  bool connected = !connect(session, (struct sockaddr*)&address, sizeof address);
  becomeRoot();
  if (connected && !changeLayout(user)) return session;
  close(session);
  return -1;
}

int openSession(const struct passwd *user, bool canStart) {
  exitStatus = 0;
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
    if (session >= 0 || (leader && waitpid(leader, &exitStatus, WNOHANG) == leader)) break;
    usleep(20000);
  }
  if (lock >= 0) close(lock);
  return session;
}
