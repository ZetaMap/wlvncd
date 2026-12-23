#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/sendfile.h>
#include <time.h>
#include <unistd.h>

#include <glib.h>
#include <rfb/rfbclient.h>

#include "wlvncd.h"

/** Pixels are the same as for Cairo and most compositors, to not have to convert them. */
enum { RED_SHIFT = 16, GREEN_SHIFT = 8, BLUE_SHIFT = 0 };
enum { SEC_VENCRYPT = 19 };

#ifdef rfbQemuEvent
#define HAS_LIBVNC_0914 1
#else // Ubuntu 22.04, Debian 11 and RHEL 9: no physical keys, no UTF-8 in clipboards and no change of size
#define SendExtendedKeyEvent(session, key, code, isDown) FALSE
#define SendExtDesktopSize(session, width, height) FALSE
#endif

/** Exported by LibVNCServer but not in its headers, because it only uses it for WebSockets. */
int rfbssl_init(rfbClientPtr client);

rfbScreenInfoPtr screen;
static rfbClientPtr client;
/** The VNC server of the user, seen from its client. `NULL` when the login screen is visible. */
static rfbClient *session;
/** Waiting for the manager after a session. */
static bool isLeaving;
static int64_t lastInput; //ms


// region client

/** In milliseconds, and not affected by changes of the system clock. */
static int64_t now(void) {
  struct timespec time;
  clock_gettime(CLOCK_MONOTONIC, &time);
  return time.tv_sec * 1000LL + time.tv_nsec / 1000000;
}

/** LibVNCServer only opens it when needed, but the privileges will be dropped before. */
static char *keepReadable(const char *path) {
  char *copy;
  int file = open(path, O_RDONLY | O_CLOEXEC), memory = memfd_create(path, MFD_CLOEXEC);
  if (file < 0 || sendfile(memory, file, NULL, 1 << 20) < 0) perror(path);
  close(file);
  return asprintf(&copy, "/proc/self/fd/%d", memory) < 0 ? NULL : copy;
}

/** LibVNCServer has encryption for WebSockets, but not the one of clients like TigerVNC. */
static void useVeNCrypt(rfbClientPtr client) {
  char version[2], type[4];
  if (rfbWriteExact(client, "\0\2", 2) > 0 && rfbReadExact(client, version, 2) > 0 &&
      rfbWriteExact(client, "\0\1\0\0\1\4", 6) > 0 && rfbReadExact(client, type, 4) > 0 && // Only X509None
      !memcmp(type, "\0\0\1\4", 4) && rfbWriteExact(client, "\1", 1) > 0 && rfbssl_init(client) >= 0 &&
      rfbWriteExact(client, "\0\0\0\0", 4) > 0) client->state = RFB_INITIALISATION;
  else rfbCloseClient(client);
}

static void handleKey(bool isDown, uint32_t key, uint32_t code) {
  lastInput = now();
  if (session) {
    if (!code || !SendExtendedKeyEvent(session, key, code, isDown)) SendKeyEvent(session, key, isDown);
  } else if (isDown && !isLeaving) greeterKey(key);
}

static void onKey(rfbBool isDown, rfbKeySym key, rfbClientPtr client) { handleKey(isDown, key, 0); }

static void onPointer(int buttons, int x, int y, rfbClientPtr client) {
  lastInput = now();
  if (session) SendPointerEvent(session, x, y, buttons);
  else if (!isLeaving) greeterPointer(x, y, buttons);
  rfbDefaultPtrAddEvent(buttons, x, y, client);
}

/** Clients and servers send Latin-1 or UTF-8, some with a null byte at the end and Windows line endings. */
static char *toUTF8(const char *text, int length) {
  g_autofree char *copy = g_malloc(length + 1);
  int size = 0;
  for (int i=0; i<length && text[i]; i++) {
    if (text[i] != '\r') copy[size++] = text[i];
  }
  copy[size] = 0;
  return g_utf8_validate(copy, size, NULL) ? g_steal_pointer(&copy) :
                                             g_convert(copy, size, "UTF-8", "ISO-8859-1", NULL, NULL, NULL);
}

static char *toLatin1(const char *text) {
  return g_convert_with_fallback(text, -1, "ISO-8859-1", "UTF-8", "?", NULL, NULL, NULL);
}

static void onClipboard(char *text, int length, rfbClientPtr client) {
  if (!session) return;
  g_autofree char *utf8 = toUTF8(text, length);
#ifdef HAS_UTF8_CLIPBOARD
  if (SendClientCutTextUTF8(session, utf8, strlen(utf8))) return;
#endif
  // The original protocol only has Latin-1, but wayvnc didn't convert it for a long time
  g_autofree char *latin1 = strcmp(session->desktopName, "WayVNC") ? toLatin1(utf8) : g_steal_pointer(&utf8);
  SendClientCutText(session, latin1, strlen(latin1));
}

static int onResize(int width, int height, int count, struct rfbExtDesktopScreen *_, rfbClientPtr client) {
  return session && SendExtDesktopSize(session, width, height) ? rfbExtDesktopSize_Success :
                                                                 rfbExtDesktopSize_ResizeProhibited;
}

#ifdef HAS_LIBVNC_0914
/** Physical keys, so the layout is the one of the session and not the one of the client. */
static rfbBool enableKeyCodes(rfbClientPtr client, void **data, int encoding) {
  static const uint8_t update[] = {rfbFramebufferUpdate, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0xfe, 0xfe};
  return rfbWriteExact(client, (const char*)update, sizeof update) > 0;
}

static rfbBool onKeyCode(rfbClientPtr client, void *data, const rfbClientToServerMsg *message) {
  rfbQemuExtendedKeyEventMsg event;
  if (message->type != rfbQemuEvent || rfbReadExact(client, (char*)&event + 1, sizeof event - 1) <= 0) return FALSE;
  handleKey(ntohs(event.down), ntohl(event.keysym), ntohl(event.keycode));
  return TRUE;
}
#endif

static void onGone(rfbClientPtr client) { exit(0); }

void setSize(int width, int height) {
  char *old = screen->frameBuffer;
  rfbNewFramebuffer(screen, calloc(width * height, 4), width, height, 8, 3, 4);
  screen->serverFormat.redShift = RED_SHIFT;
  screen->serverFormat.blueShift = BLUE_SHIFT;
  if (client) rfbSetTranslateFunction(client);
  free(old);
}

void initServer(void) {
  int width = 1920, height = 1080;
  const char *geometry = setting("GEOM");
  if (geometry) sscanf(geometry, "%dx%d", &width, &height);

  rfbLogEnable(FALSE);
  rfbEnableClientLogging = FALSE;
  screen = rfbGetScreen(NULL, NULL, width, height, 8, 3, 4);
  screen->sslcertfile = keepReadable("/etc/wlvnc/cert.pem");
  screen->sslkeyfile = keepReadable("/etc/wlvnc/key.pem");
  screen->deferUpdateTime = screen->deferPtrUpdateTime = 0;
  screen->cursor = NULL;
  static char name[65];
  gethostname(name, sizeof name - 1);
  screen->desktopName = name;
  screen->kbdAddEvent = onKey;
  screen->ptrAddEvent = onPointer;
  screen->setXCutText = onClipboard;
  screen->setDesktopSizeHook = onResize;
  setSize(width, height);

  static rfbSecurityHandler veNCrypt = {SEC_VENCRYPT, useVeNCrypt, NULL};
  rfbRegisterSecurityHandler(&veNCrypt);
#ifdef HAS_LIBVNC_0914
  screen->setXCutTextUTF8 = onClipboard;
  static int encodings[] = {rfbEncodingQemuExtendedKeyEvent, 0};
  static rfbProtocolExtension keyCodes = {.pseudoEncodings = encodings, .enablePseudoEncoding = enableKeyCodes,
                                          .handleMessage = onKeyCode};
  rfbRegisterProtocolExtension(&keyCodes);
#endif
}

// end region
// region session

static rfbBool onSize(rfbClient *session) {
  if (session->width != screen->width || session->height != screen->height) setSize(session->width, session->height);
  session->frameBuffer = (uint8_t*)screen->frameBuffer;
  return TRUE;
}

static void onUpdate(rfbClient *session, int x, int y, int width, int height) {
  rfbMarkRectAsModified(screen, x, y, x + width, y + height);
}

static void onText(rfbClient *session, const char *text, int length) {
  g_autofree char *utf8 = toUTF8(text, length);
#ifdef HAS_LIBVNC_0914
  if (client->enableExtendedClipboard) {
    rfbSendServerCutTextUTF8(screen, utf8, strlen(utf8), NULL, 0); // Its fallback has the wrong length
    return;
  }
#endif
  g_autofree char *latin1 = toLatin1(utf8);
  rfbSendServerCutText(screen, latin1, strlen(latin1));
}

static void onCursor(rfbClient *session, int x, int y, int width, int height, int pixelSize) {
  rfbCursorPtr cursor = calloc(1, sizeof *cursor);
  cursor->cleanup = cursor->cleanupMask = cursor->cleanupRichSource = TRUE;
  cursor->xhot = x;
  cursor->yhot = y;
  cursor->width = width;
  cursor->height = height;
  cursor->richSource = memcpy(malloc(width * height * pixelSize + 1), session->rcSource, width * height * pixelSize);
  int stride = (width + 7) / 8;
  cursor->mask = calloc(stride * height + 1, 1);
  for (int i=0; i<width*height; i++) {
    if (session->rcMask[i]) cursor->mask[i / width * stride + i % width / 8] |= 0x80 >> i % width % 8;
  }
  rfbSetCursor(screen, cursor);
}

static void closeSession(void) {
  rfbClientCleanup(session);
  session = NULL;
  rfbSetCursor(screen, NULL);
}

static bool openSession(int socket) {
  session = rfbGetClient(8, 3, 4);
  session->sock = socket;
  session->format.redShift = RED_SHIFT;
  session->format.greenShift = GREEN_SHIFT;
  session->format.blueShift = BLUE_SHIFT;
  // Compression would be useless here, and must be done again for the client
  session->appData.encodingsString = "copyrect raw";
  session->appData.useRemoteCursor = TRUE;
  session->canHandleNewFBSize = TRUE;
  session->MallocFrameBuffer = onSize;
  session->GotFrameBufferUpdate = onUpdate;
  session->GotCursorShape = onCursor;
  session->GotXCutText = onText;
#ifdef HAS_UTF8_CLIPBOARD
  session->GotXCutTextUTF8 = onText;
#endif

  if (InitialiseRFBConnection(session)) {
    session->width = session->updateRect.w = session->si.framebufferWidth;
    session->height = session->updateRect.h = session->si.framebufferHeight;
    session->updateRect.x = session->updateRect.y = 0;
    // GNOME creates its keyboard on the first key, which is lost. So send one that does nothing.
    if (onSize(session) && SetFormatAndEncodings(session) &&
        SendFramebufferUpdateRequest(session, 0, 0, session->width, session->height, FALSE) &&
        SendKeyEvent(session, XK_Shift_L, TRUE) && SendKeyEvent(session, XK_Shift_L, FALSE)) return true;
  }
  closeSession();
  return false;
}

static bool readSession(void) {
  do {
    if (!HandleRFBServerMessage(session)) return false;
  } while (session->buffered > 0);
  return true;
}

// end region
// region main loop

static void leave(int manager, bool canResume) {
  sendMessage(manager, &(struct message){.type = canResume ? MSG_RESUME : MSG_LEAVE}, -1);
}

_Noreturn void serve(int manager, bool isLocal) {
  int64_t started = 0, resumeUntil = 0, idleTimeout = 0; //ms
  bool isIdle = false;
  int loginTimeout = MAX(0, duration("LOGIN_TIMEOUT", setting("LOGIN_TIMEOUT")));
  alarm(loginTimeout); // Kills the process if not logged in at time
  signal(SIGPIPE, SIG_IGN);

  client = rfbNewClient(screen, STDIN_FILENO);
  if (!client) exit(0);
  client->clientGoneHook = onGone;
  // Without encryption, only propose the password of VNC, and never accept it
  if (!isLocal && !client->sslctx) screen->authPasswdData = "";
  initGreeter(manager);
  startGreeter(false);

  while (true) {
    rfbUpdateClient(client);
    if (client->sock == RFB_INVALID_SOCKET) exit(0);

    // Negative descriptors are ignored by poll()
    int sessionSocket = session ? session->sock : -1;
    struct pollfd sources[] = {{manager, POLLIN, 0}, {sessionSocket, POLLIN, 0}, {client->sock, POLLIN, 0}};
    int timeout = session && idleTimeout > 0 ? MIN(INT_MAX, MAX(0, lastInput + idleTimeout - now())) : -1;
    if (poll(sources, 3, timeout) < 0) exit(1);
    if (sources[2].revents) rfbCheckFds(screen, 0);

    bool isExpired = session && idleTimeout > 0 && now() - lastInput >= idleTimeout;
    if (isExpired || (sources[1].revents && !readSession())) {
      closeSession();
      isIdle = isExpired;
      isLeaving = true;
      alarm(loginTimeout);
      // Let a chance to find it back, except if it fails in loop
      bool canResume = !isIdle && now() - started > 2000;
      if (canResume) resumeUntil = now() + 1000;
      leave(manager, canResume);
    }

    if (sources[0].revents) {
      struct message message;
      int fd;
      if (!receiveMessage(manager, &message, &fd)) {
        rfbCloseClient(client);
        exit(0);
      }
      if (message.type == MSG_SESSION && fd >= 0) {
        isLeaving = !openSession(fd);
        if (isLeaving) {
          usleep(20000); // A VNC server that stops can still accept connections for a short time
          leave(manager, now() < resumeUntil);
        } else {
          alarm(0);
          idleTimeout = message.value * 1000LL;
          started = lastInput = now();
        }
      } else if (isLeaving && message.type == MSG_READY) {
        isLeaving = false;
        startGreeter(isIdle);
        isIdle = false;
      } else greeterMessage(&message);
      explicit_bzero(&message, sizeof message);
    }
  }
}

// end region
