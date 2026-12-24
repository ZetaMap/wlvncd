/**
 * wlvncd, a VNC login manager for headless Wayland and X11 sessions.
 *
 * systemd starts one process per client, with the socket as standard input. It splits itself in two:
 * - frontend/, without privileges: login screen, and relay between the client and its session. Protocol and encryption
 *   are done by LibVNCServer.
 * - manager/, as root: accounts, PAM and sessions. It never reads anything from the network.
 * They only share common.c, to talk to each other and to read the settings.
 *
 * The client keeps the same connection from the login screen to the session, and back after a logout. A Wayland session
 * cannot be handed over to another compositor, but the VNC socket doesn't belong to Wayland, so we only change what is
 * behind.
 */

#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "frontend/frontend.h"
#include "manager/manager.h"

#define DAEMON_USER "wlvnc"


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

  initServer();
  dropPrivileges(user);
  prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
  serve(pair[0], !strncmp(address, "127.", 4) || !strcmp(address, "::1"));
}
