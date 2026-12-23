/**
 * wlvncd, remote graphical login for headless Wayland sessions, using any greetd greeter.
 *
 * systemd starts one process per client, with the socket as standard input. It splits itself in two parts:
 * - the relay, without privileges, handles the encryption and copies data between the client and its own wayvnc.
 * - the manager, as root, never reads anything from the network. It starts the greeter, authenticates users,
 *   opens sessions, and tells to wayvnc which compositor must be displayed.
 *
 * The client never has to reconnect because it only knows wayvnc, that can be detached from a compositor and attached
 * to another one while keeping its clients. So after a logout, we can simply go back to the greeter.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <ftw.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/param.h>
#include <sys/pidfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <jansson.h>
#include <openssl/ssl.h>
#include <security/pam_appl.h>


#define DAEMON_USER "wlvnc"
#define CERT_FILE "/etc/wlvnc/cert.pem"
#define KEY_FILE "/etc/wlvnc/key.pem"
/** One lock per user, held as long as the session is running. Contains the pid of the session's leader. */
#define STATE_DIR "/var/lib/wlvnc"

enum { SEC_NONE = 1, SEC_VENCRYPT = 19, SEC_X509_NONE = 260 };
enum { LOGIN_TIMEOUT = 120, START_TIMEOUT = 20 }; //s

/** Private directory of this client, for all the sockets. Owned by the daemon user. */
static char runDir[] = "/run/wlvnc/XXXXXX";
static struct passwd daemonUser;
static SSL_CTX *tlsContext;
static SSL *tls;

static pam_handle_t *pam;
/** Connection with the greeter. */
static int greeter = -1;
/** The greeter cancelled the authentication from the PAM conversation, so it was already answered. */
static bool cancelled;


// region utils

static struct sockaddr_un addressOf(const char *dir, const char *name) {
  struct sockaddr_un address = {.sun_family = AF_UNIX};
  snprintf(address.sun_path, sizeof address.sun_path, "%s/%s", dir, name);
  return address;
}

/** @return the socket, or `-1` if nobody is listening. */
static int connectTo(const char *dir, const char *name) {
  struct sockaddr_un address = addressOf(dir, name);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (!connect(fd, (struct sockaddr*)&address, sizeof address)) return fd;
  close(fd);
  return -1;
}

static bool readFully(int fd, void *to, size_t size) {
  return recv(fd, to, size, MSG_WAITALL) == (ssize_t)size;
}

static bool writeFully(int fd, const void *from, size_t size) {
  return send(fd, from, size, MSG_NOSIGNAL) == (ssize_t)size;
}

/** Permanently becomes the user. */
static void dropPrivileges(const struct passwd *user) {
  if (initgroups(user->pw_name, user->pw_gid) ||
      setresgid(user->pw_gid, user->pw_gid, user->pw_gid) ||
      setresuid(user->pw_uid, user->pw_uid, user->pw_uid)) _exit(1);
}

/** Only for file accesses, until `becomeRoot`. */
static void becomeUser(const struct passwd *user) {
  if (initgroups(user->pw_name, user->pw_gid) || setegid(user->pw_gid) || seteuid(user->pw_uid)) _exit(1);
}

static void becomeRoot(void) {
  if (seteuid(0) || setegid(0) || setgroups(0, NULL)) _exit(1);
}

/** Runs a shell command as the daemon user, in its own process group. */
static pid_t runHelper(const char *command) {
  pid_t pid = fork();
  if (pid) return pid;
  setpgid(0, 0);
  dropPrivileges(&daemonUser);
  setenv("XDG_RUNTIME_DIR", runDir, 1);
  setenv("HOME", runDir, 1);
  setenv("USER", DAEMON_USER, 1);
  setenv("SHELL", "/bin/sh", 1);
  setenv("WLR_BACKENDS", "headless", 1);
  if (chdir(runDir)) _exit(1);
  execl("/bin/sh", "sh", "-c", command, NULL);
  _exit(127);
}

// end region
// region wayvnc

/** Sends a command to our wayvnc, with an optional file descriptor. @return the response, or `NULL` if refused. */
static json_t *control(const char *method, int fd) {
  int socket = connectTo(runDir, "ctl");
  if (socket < 0) return NULL;

  char text[4096], ancillary[CMSG_SPACE(sizeof fd)] = {0};
  int length = snprintf(text, sizeof text, "{\"method\":\"%s\",\"id\":1}", method);
  struct iovec data = {text, length};
  struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1};
  if (fd >= 0) {
    message.msg_control = ancillary;
    message.msg_controllen = sizeof ancillary;
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof fd);
    memcpy(CMSG_DATA(header), &fd, sizeof fd);
  }

  // Responses are not delimited, so read until the json is complete
  json_t *response = NULL;
  size_t received = 0;
  if (sendmsg(socket, &message, MSG_NOSIGNAL) == length) {
    while (!response && received < sizeof text) {
      ssize_t n = recv(socket, text + received, sizeof text - received, 0);
      if (n <= 0) break;
      received += n;
      response = json_loadb(text, received, JSON_DISABLE_EOF_CHECK, NULL);
    }
  }
  close(socket);

  if (json_integer_value(json_object_get(response, "code")) == 0) return response;
  json_decref(response);
  return NULL;
}

/** Gets the size of what is displayed. It can be changed by the client at any time. */
static bool displayedSize(int *width, int *height) {
  json_t *response = control("output-list", -1), *output;
  size_t i;
  bool found = false;
  json_array_foreach(json_object_get(response, "data"), i, output) {
    if (!json_is_true(json_object_get(output, "captured"))) continue;
    *width = json_integer_value(json_object_get(output, "width"));
    *height = json_integer_value(json_object_get(output, "height"));
    found = *width > 0 && *height > 0;
  }
  json_decref(response);
  return found;
}

/** @return the logind session of the process, or an empty text if it's a service or anything else. */
static void readScope(pid_t pid, char *scope, size_t size) {
  char path[32], line[512] = "";
  *scope = 0;
  snprintf(path, sizeof path, "/proc/%d/cgroup", pid);
  FILE *file = fopen(path, "re");
  if (!file) return;
  while (fgets(line, sizeof line, file)) {
    char *start = strstr(line, "/session-");
    if (start) snprintf(scope, size, "%.*s", (int)strcspn(start + 1, "/\n"), start + 1);
  }
  fclose(file);
}

/**
 * Looks for the compositor of a session. Its socket can have any name, and the user can also have a local session,
 * so ask to the kernel who is listening and ignore those of other sessions.
 * @return a connection to it, or `-1` if not ready.
 */
static int findCompositor(const char *dir, const struct passwd *owner, pid_t leader) {
  char expected[64], actual[64];
  if (leader) readScope(leader, expected, sizeof expected);

  // Connect with the rights of the user: he owns the directory, and could make a link to the socket of someone else
  becomeUser(owner);
  int found = -1;
  DIR *files = opendir(dir);
  for (struct dirent *file; files && found < 0 && (file = readdir(files));) {
    if (strncmp(file->d_name, "wayland-", 8) || strstr(file->d_name, ".lock")) continue;
    int fd = connectTo(dir, file->d_name);
    if (fd < 0) continue;

    struct ucred server;
    socklen_t size = sizeof server;
    bool valid = !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &server, &size);
    if (valid && leader) {
      readScope(server.pid, actual, sizeof actual);
      valid = !*actual || !strcmp(actual, expected);
    }
    if (valid) found = fd;
    else close(fd);
  }
  if (files) closedir(files);
  becomeRoot();
  return found;
}

/** Changes the size of the compositor, as each one starts with its own. */
static void resizeCompositor(int fd, const struct passwd *owner, int width, int height) {
  pid_t pid = fork();
  if (pid == 0) {
    char number[12], mode[24];
    dropPrivileges(owner);
    fcntl(fd, F_SETFD, 0);
    snprintf(number, sizeof number, "%d", fd);
    snprintf(mode, sizeof mode, "%dx%d", width, height);
    setenv("WAYLAND_SOCKET", number, 1);
    execlp("wlr-randr", "wlr-randr", "--output", "HEADLESS-1", "--custom-mode", mode, NULL);
    _exit(127);
  }
  waitpid(pid, NULL, 0);
}

/** Displays a compositor to the client, once it's ready. @return `false` if it never was. */
static bool show(const char *dir, const struct passwd *owner, pid_t leader, int width, int height) {
  for (int i=0; i<START_TIMEOUT*20; i++, usleep(50000)) {
    int fd = findCompositor(dir, owner, leader);
    if (fd < 0) {
      if (leader && waitpid(leader, NULL, WNOHANG) == leader) return false;
      continue;
    }
    resizeCompositor(fd, owner, width, height);
    close(fd);

    // wayvnc cannot access to the directory of the user, so give it an already opened connection
    fd = findCompositor(dir, owner, leader);
    json_t *response = control("attach", fd);
    if (fd >= 0) close(fd);
    if (!response) continue; // Maybe without any output yet
    json_decref(response);
    return true;
  }
  return false;
}

// end region
// region greetd protocol

static void respond(json_t *response) {
  char *text = json_dumps(response, JSON_COMPACT);
  uint32_t length = strlen(text);
  writeFully(greeter, &length, sizeof length);
  writeFully(greeter, text, length);
  free(text);
  json_decref(response);
}

static void respondSuccess(void) {
  respond(json_pack("{ss}", "type", "success"));
}

static void respondError(const char *type, const char *description) {
  respond(json_pack("{ss, ss, ss}", "type", "error", "error_type", type, "description", description));
}

/** @return the next request, or `NULL` if the greeter is gone. */
static json_t *receiveRequest(void) {
  char text[8192];
  uint32_t length;
  if (!readFully(greeter, &length, sizeof length) || length > sizeof text) return NULL;
  bool received = readFully(greeter, text, length);
  json_t *request = received ? json_loadb(text, length, 0, NULL) : NULL;
  explicit_bzero(text, sizeof text); // Can contain a password
  return request;
}

static bool isType(json_t *request, const char *type) {
  const char *value = json_string_value(json_object_get(request, "type"));
  return value && !strcmp(value, type);
}

/** PAM conversation. It's almost the same as the greetd one, so just translate. */
static int converse(int count, const struct pam_message **messages, struct pam_response **responses, void *_) {
  static const char *styles[] = {
    [PAM_PROMPT_ECHO_OFF] = "secret", [PAM_PROMPT_ECHO_ON] = "visible",
    [PAM_ERROR_MSG] = "error", [PAM_TEXT_INFO] = "info",
  };
  struct pam_response *answers = *responses = calloc(count, sizeof *answers);
  if (!answers) return PAM_BUF_ERR;
  if (greeter < 0) return PAM_SUCCESS; // Session process, there is nobody to answer

  for (int i=0; i<count; i++) {
    int style = messages[i]->msg_style;
    if (style < PAM_PROMPT_ECHO_OFF || style > PAM_TEXT_INFO) continue;
    respond(json_pack("{ss, ss, ss}", "type", "auth_message", "auth_message_type", styles[style],
                      "auth_message", messages[i]->msg));

    json_t *request = receiveRequest();
    if (isType(request, "post_auth_message_response")) {
      const char *answer = json_string_value(json_object_get(request, "response"));
      if (answer) answers[i].resp = strdup(answer);
    } else {
      cancelled = true;
      if (request) respondSuccess();
    }
    json_decref(request);
    if (!cancelled) continue;
    free(answers);
    *responses = NULL;
    return PAM_CONV_ERR;
  }
  return PAM_SUCCESS;
}

static void closePam(int result) {
  if (pam) pam_end(pam, result);
  pam = NULL;
}

static void createSession(json_t *request, const char *address) {
  const struct pam_conv conversation = {converse, NULL};
  const char *name = json_string_value(json_object_get(request, "username"));
  closePam(PAM_ABORT);
  cancelled = false;
  if (!name || pam_start("wlvnc", name, &conversation, &pam) != PAM_SUCCESS) {
    respondError("error", "cannot start PAM");
    return;
  }

  pam_set_item(pam, PAM_RHOST, address);
  int result = pam_authenticate(pam, 0);
  if (result == PAM_SUCCESS) result = pam_acct_mgmt(pam, 0);
  if (result == PAM_NEW_AUTHTOK_REQD) result = pam_chauthtok(pam, PAM_CHANGE_EXPIRED_AUTHTOK);
  if (result == PAM_SUCCESS) {
    respondSuccess();
    return;
  }
  if (!cancelled) respondError("auth_error", pam_strerror(pam, result));
  closePam(result);
}

/**
 * Handles the requests of the greeter until it asks to start a session.
 * At this time, `pam` is always an authenticated user.
 * @return the start request, or `NULL` if the greeter left without logging in.
 */
static json_t *serveGreeter(const char *address) {
  for (json_t *request; (request = receiveRequest()); json_decref(request)) {
    if (isType(request, "create_session")) createSession(request, address);
    else if (isType(request, "cancel_session")) {
      closePam(PAM_ABORT);
      respondSuccess();
    } else if (isType(request, "start_session") && pam) {
      respondSuccess();
      return request;
    } else respondError("error", "unexpected request");
  }
  closePam(PAM_ABORT);
  return NULL;
}

/** Displays the greeter until someone logs in. @return the session to start. */
static json_t *login(const char *address, int width, int height) {
  static const char *socketName = "greetd";
  struct sockaddr_un path = addressOf(runDir, socketName);
  int server = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  unlink(path.sun_path);
  if (bind(server, (struct sockaddr*)&path, sizeof path) || listen(server, 1) ||
      chown(path.sun_path, daemonUser.pw_uid, daemonUser.pw_gid)) _exit(1);
  setenv("GREETD_SOCK", path.sun_path, 1);

  pid_t pid = runHelper(getenv("GREETER"));
  json_t *session = NULL;
  if (show(runDir, &daemonUser, 0, width, height)) {
    // The greeter can also die before connecting
    struct pollfd events[] = {{server, POLLIN, 0}, {pidfd_open(pid, 0), POLLIN, 0}};
    poll(events, 2, -1);
    close(events[1].fd);
    if (events[0].revents) greeter = accept4(server, NULL, NULL, SOCK_CLOEXEC);
    if (greeter >= 0) session = serveGreeter(address);
    close(greeter);
    greeter = -1;
  }
  close(server);

  // It should stop by itself after a login, but its compositor may have other opinions
  kill(-pid, SIGTERM);
  waitpid(pid, NULL, 0);
  return session;
}

// end region
// region session

/** Must be called again after using PAM, because modules can overwrite the static result. */
static struct passwd *authenticatedUser(void) {
  const char *name = NULL;
  pam_get_item(pam, PAM_USER, (const void**)&name);
  struct passwd *user = name ? getpwnam(name) : NULL;
  if (!user) _exit(1);
  return user;
}

static void execSession(json_t *request) {
  struct passwd *user = authenticatedUser();
  environ = pam_getenvlist(pam);
  setenv("HOME", user->pw_dir, 1);
  setenv("SHELL", user->pw_shell, 1);
  setenv("USER", user->pw_name, 1);
  setenv("LOGNAME", user->pw_name, 1);
  setenv("PATH", "/usr/local/bin:/usr/bin:/bin", 0);
  setenv("WLR_BACKENDS", "headless", 1);

  size_t i;
  json_t *value;
  json_array_foreach(json_object_get(request, "env"), i, value) {
    if (json_is_string(value)) putenv(strdup(json_string_value(value)));
  }
  // Like greetd, the arguments are joined and given to the shell
  char command[4096] = "exec";
  json_array_foreach(json_object_get(request, "cmd"), i, value) {
    size_t length = strlen(command);
    if (json_is_string(value)) snprintf(command + length, sizeof command - length, " %s", json_string_value(value));
  }

  dropPrivileges(user);
  if (chdir(user->pw_dir) && chdir("/")) _exit(1);
  execl(user->pw_shell, user->pw_shell, "-lc", command, NULL);
  _exit(127);
}

/**
 * Starts the session in another process, that will survive to this one.
 * It stays root to close the PAM session at the end. By opening it, pam_systemd moves the process to its own scope,
 * so systemd will not kill it when the client leaves.
 */
static pid_t startSession(json_t *request, int lock) {
  pid_t leader = fork();
  if (leader) return leader;

  setsid();
  pam_putenv(pam, "XDG_SESSION_TYPE=wayland");
  pam_putenv(pam, "XDG_SESSION_CLASS=user");
  if (pam_setcred(pam, PAM_ESTABLISH_CRED) || pam_open_session(pam, 0)) _exit(1);
  // Only now, because it also means that the scope is ready
  if (!ftruncate(lock, 0)) dprintf(lock, "%d\n", getpid());

  pid_t session = fork();
  if (session == 0) execSession(request);
  waitpid(session, NULL, 0);
  pam_close_session(pam, 0);
  pam_setcred(pam, PAM_DELETE_CRED);
  pam_end(pam, 0);
  _exit(0);
}

/** Starts the session of the authenticated user, or finds the running one. @return its leader, or `0` if failed. */
static pid_t openSession(json_t *request) {
  char path[40], content[12];
  snprintf(path, sizeof path, STATE_DIR "/%u", authenticatedUser()->pw_uid);
  int lock = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (lock < 0) return 0;

  // The lock is inherited by the leader and released by the kernel when it ends, even after a crash.
  // So being able to take it means that there is no session, and the content is outdated.
  if (!flock(lock, LOCK_EX | LOCK_NB)) {
    if (ftruncate(lock, 0)) return 0;
    startSession(request, lock);
  }

  pid_t leader = 0;
  for (int i=0; i<START_TIMEOUT*20 && !leader; i++) {
    ssize_t n = pread(lock, content, sizeof content - 1, 0);
    content[MAX(n, 0)] = 0;
    leader = atoi(content);
    if (!leader) usleep(50000);
  }
  close(lock);
  return leader;
}

static void waitExit(pid_t pid) {
  struct pollfd process = {.fd = pidfd_open(pid, 0), .events = POLLIN};
  if (process.fd < 0) return;
  while (poll(&process, 1, -1) < 0);
  close(process.fd);
  waitpid(pid, NULL, WNOHANG); // Only for our child
}

// end region
// region processes

/** Never returns. The relay stops with us, and systemd kills everything that remains when it stops. */
static void manage(const char *address, int relay) {
  // Don't start anything heavy until the other side is really a VNC client
  char ready;
  if (read(relay, &ready, 1) != 1) _exit(0);

  char command[128], dir[32];
  int width = 1920, height = 1080;
  if (getenv("GEOM")) sscanf(getenv("GEOM"), "%dx%d", &width, &height);
  snprintf(command, sizeof command, "exec %s -D -S ctl unix:vnc", getenv("WAYVNC") ?: "wayvnc");
  runHelper(command);

  alarm(LOGIN_TIMEOUT); // Kills us if not logged in at time. Not rearmed for a crashing greeter.
  while (true) {
    json_t *request = login(address, width, height);
    if (!request) {
      sleep(1);
      continue;
    }

    displayedSize(&width, &height);
    struct passwd user = *authenticatedUser();
    pid_t leader = openSession(request);
    json_decref(request);
    pam_end(pam, PAM_DATA_SILENT); // Silent, as the leader still uses the session
    pam = NULL;
    if (!leader) continue;

    snprintf(dir, sizeof dir, "/run/user/%u", user.pw_uid);
    if (!show(dir, &user, leader, width, height)) continue;
    alarm(0);
    waitExit(leader);
    alarm(LOGIN_TIMEOUT);
  }
}

/** @return the number of bytes read, `0` if there is nothing for us yet, or `-1` if the client is gone. */
static int readClient(void *to, int size) {
  if (!tls) {
    int n = read(STDIN_FILENO, to, size);
    return n > 0 ? n : -1;
  }
  int n = SSL_read(tls, to, size);
  if (n > 0) return n;
  return SSL_get_error(tls, n) == SSL_ERROR_WANT_READ ? 0 : -1;
}

static void readClientFully(void *to, int size) {
  while (size > 0) {
    int n = readClient(to, size);
    if (n < 0) exit(0);
    to += n;
    size -= n;
  }
}

static void writeClient(const void *from, int size) {
  if ((tls ? SSL_write(tls, from, size) : write(STDIN_FILENO, from, size)) != size) exit(0);
}

static void loadCertificate(void) {
  tlsContext = SSL_CTX_new(TLS_server_method());
  SSL_CTX_set_min_proto_version(tlsContext, TLS1_2_VERSION);
  // By default, SSL_read() blocks until there is real data, even if it only received a TLS control message.
  // This would freeze the other direction of the relay.
  SSL_CTX_clear_mode(tlsContext, SSL_MODE_AUTO_RETRY);
  if (SSL_CTX_use_certificate_chain_file(tlsContext, CERT_FILE) != 1 ||
      SSL_CTX_use_PrivateKey_file(tlsContext, KEY_FILE, SSL_FILETYPE_PEM) != 1) exit(1);
}

/** Encryption is mandatory, except from the machine itself: SSH tunnel or websockify. */
static void negotiate(bool isLocal) {
  uint8_t data[12];
  writeClient("RFB 003.008\n", 12);
  readClientFully(data, 12);
  if (memcmp(data, "RFB 003.", 8) || data[10] < '8') exit(1); // Also accepts the 003.889 of macOS

  // None must be the first, because noVNC selects VeNCrypt if it can, but doesn't support certificates
  if (isLocal) writeClient((uint8_t[]){2, SEC_NONE, SEC_VENCRYPT}, 3);
  else writeClient((uint8_t[]){1, SEC_VENCRYPT}, 2);
  readClientFully(data, 1);

  if (data[0] == SEC_VENCRYPT) {
    writeClient("\0\2", 2); // Version 0.2
    readClientFully(data, 2);
    writeClient((uint8_t[]){0, 1, 0, 0, SEC_X509_NONE >> 8, SEC_X509_NONE & 0xff}, 6); // Accepted, one sub-type
    readClientFully(data, 4);
    if (memcmp(data, (uint8_t[]){0, 0, SEC_X509_NONE >> 8, SEC_X509_NONE & 0xff}, 4)) exit(1);
    writeClient("\1", 1);
    SSL *ssl = SSL_new(tlsContext);
    if (!SSL_set_fd(ssl, STDIN_FILENO) || SSL_accept(ssl) != 1) exit(1);
    tls = ssl;
  } else if (data[0] != SEC_NONE || !isLocal) exit(1);
}

/** Does the same with wayvnc, where no security is needed as we are in a private directory. */
static int connectWayvnc(void) {
  int wayvnc;
  uint8_t data[256];
  while ((wayvnc = connectTo(runDir, "vnc")) < 0) usleep(20000);
  if (!readFully(wayvnc, data, 12) || !writeFully(wayvnc, "RFB 003.008\n", 12)) exit(1);
  if (!readFully(wayvnc, data, 1) || !readFully(wayvnc, data + 1, data[0])) exit(1);
  if (!writeFully(wayvnc, (uint8_t[]){SEC_NONE}, 1)) exit(1);
  return wayvnc; // The result, that is always ok, is for the client
}

static int removeFile(const char *path, const struct stat *_, int __, struct FTW *___) { return remove(path); }

/** Copies data in both directions until one side leaves, or the manager stops. */
static void relay(int wayvnc, int manager) {
  static uint8_t buffer[1 << 16];
  struct pollfd sides[] = {{STDIN_FILENO, POLLIN, 0}, {wayvnc, POLLIN, 0}, {manager, POLLIN, 0}};
  while (true) {
    // Data already decrypted by OpenSSL is not visible by poll()
    if (tls && SSL_pending(tls)) {
      sides[0].revents = POLLIN;
      sides[1].revents = 0;
    } else if (poll(sides, 3, -1) < 0 || sides[2].revents) return;

    if (sides[0].revents) {
      int size = readClient(buffer, sizeof buffer);
      if (size < 0 || (size > 0 && !writeFully(wayvnc, buffer, size))) return;
    }
    if (sides[1].revents) {
      int size = read(wayvnc, buffer, sizeof buffer);
      if (size <= 0) return;
      writeClient(buffer, size);
    }
  }
}

static void cleanup(void) {
  nftw(runDir, removeFile, 8, FTW_DEPTH | FTW_PHYS);
}

// end region

int main(void) {
  const char *address = getenv("REMOTE_ADDR") ?: "?"; // Given by systemd
  struct passwd *user = getpwnam(DAEMON_USER);
  int pair[2];
  if (!user || !getenv("GREETER") || !mkdtemp(runDir)) return 1;
  daemonUser = *user;
  daemonUser.pw_name = DAEMON_USER;
  if (chown(runDir, daemonUser.pw_uid, daemonUser.pw_gid)) return 1;
  loadCertificate();
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair)) return 1;

  if (fork() == 0) {
    close(pair[0]);
    dup2(open("/dev/null", O_RDWR | O_CLOEXEC), STDIN_FILENO); // Not our business
    manage(address, pair[1]);
  }
  close(pair[1]);

  dropPrivileges(&daemonUser);
  atexit(cleanup);
  alarm(10); // For the negotiation
  negotiate(!strncmp(address, "127.", 4) || !strcmp(address, "::1"));
  if (write(pair[0], "", 1) != 1) return 1;
  int wayvnc = connectWayvnc();
  alarm(0);
  relay(wayvnc, pair[0]);
}
