#define _GNU_SOURCE
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "wlvncd.h"

enum { UPDATE = 0, BELL = 2, SERVER_CUT_TEXT = 3 };
enum { TIGHT_FILTER = 4, TIGHT_FILL = 8, TIGHT_JPEG = 9, TIGHT_RESET_ALL = 0xf };

/** The rectangle being received. Only sent once complete, so the client never sees a truncated one. */
static struct buffer rect;


// region parsing

/** Receives more of the current rectangle. @return `false` if the session ended. */
static bool receive(int session, size_t size) {
  uint8_t *to = append(&rect, size);
  return !size || recv(session, to, size, MSG_WAITALL) == (ssize_t)size;
}

/** Tight doesn't send the unused byte of pixels, in the most common format. */
static int tightPixelSize(void) {
  static const uint8_t max[] = {0, 255, 0, 255, 0, 255};
  bool isPacked = client.format[4] == 32 && client.format[5] == 24 && !memcmp(client.format + 8, max, sizeof max);
  return isPacked ? 3 : pixelSize();
}

/** The length takes one to three bytes, the high bit tells if there is another one. */
static bool receiveTightData(int session) {
  size_t length = 0;
  for (int i=0; i<3; i++) {
    if (!receive(session, 1)) return false;
    uint8_t byte = rect.data[rect.size - 1];
    length |= (size_t)(i < 2 ? byte & 0x7f : byte) << 7 * i;
    if (!(byte & 0x80)) break;
  }
  return receive(session, length);
}

static bool receiveTight(int session, int width, int height) {
  if (!receive(session, 1)) return false;
  int control = rect.data[rect.size - 1] >> 4;
  if (control == TIGHT_FILL) return receive(session, tightPixelSize());
  if (control == TIGHT_JPEG) return receiveTightData(session);
  if (control > TIGHT_JPEG) exit(1);

  size_t size = (size_t)width * height * tightPixelSize();
  if (control & TIGHT_FILTER) {
    if (!receive(session, 1)) return false;
    if (rect.data[rect.size - 1] == 1) { // Palette
      if (!receive(session, 1)) return false;
      int count = rect.data[rect.size - 1] + 1;
      if (!receive(session, count * tightPixelSize())) return false;
      size = (size_t)(count == 2 ? (width + 7) / 8 : width) * height;
    }
  }
  // Not worth to compress
  return size < 12 ? receive(session, size) : receiveTightData(session);
}

static bool receiveRect(int session) {
  rect.size = 0;
  if (!receive(session, 12)) return false;
  int y = u16(rect.data + 2), width = u16(rect.data + 4), height = u16(rect.data + 6);
  int encoding = u32(rect.data + 8);

  switch (encoding) {
    case ENC_RAW: return receive(session, (size_t)width * height * pixelSize());
    case ENC_COPY: return receive(session, 4);
    case ENC_TIGHT: return receiveTight(session, width, height);
    case ENC_ZRLE: return receive(session, 4) && receive(session, u32(rect.data + 12));
    case ENC_CURSOR: return receive(session, (size_t)width * height * pixelSize() + (width + 7) / 8 * height);
    case ENC_QEMU_KEY: case ENC_LAST_RECT: return true;

    case ENC_EXT_DESKTOP_SIZE:
      if (!receive(session, 4) || !receive(session, 16 * rect.data[12])) return false;
      if (y != 0) return true; // The request of a client was refused
      // fall through
    case ENC_DESKTOP_SIZE:
      client.screenW = width;
      client.screenH = height;
      return true;

    default:
      fprintf(stderr, "Unexpected encoding from the session: %d\n", encoding);
      exit(1);
  }
}

// end region
// region end of session

/**
 * Tight uses four zlib streams that live as long as the connection, but the next session will start with new ones.
 * Fortunately, each rectangle can ask to reset them, so send a small one that does nothing else.
 * It's also used to replace the rectangles that were announced but will never come.
 */
static void sendReset(int count) {
  uint8_t data[32];
  while (count-- > 0) {
    uint8_t *to = putRect(data, 0, 0, 1, 1, client.tight ? ENC_TIGHT : ENC_RAW);
    if (client.tight) *to++ = TIGHT_FILL << 4 | TIGHT_RESET_ALL;
    to = putPixel(to, 0);
    if (client.tight) to -= pixelSize() - tightPixelSize(); // It's black, so we can cut anywhere
    writeClient(data, to - data);
  }
}

/** Instead of the number of rectangles, when the server doesn't know it yet. */
enum { UNTIL_LAST_RECT = 0xffff };

static bool endSession(int missing) {
  if (missing == 0) {
    writeClient((uint8_t[]){UPDATE, 0, 0, 1}, 4);
    missing = 1;
  }
  sendReset(missing == UNTIL_LAST_RECT ? 1 : missing);
  if (missing == UNTIL_LAST_RECT) {
    uint8_t last[12];
    putRect(last, 0, 0, 0, 0, ENC_LAST_RECT);
    writeClient(last, sizeof last);
  }
  // Same problem with ZRLE, but without solution. Also give up if the session was too small for the login screen.
  if (client.zrle || client.screenW < PANEL_W || client.screenH < PANEL_H) closeClient();
  return false;
}

static void leaveSession(void) { endSession(0); }

// end region
// region relay

static void sendTo(int session, const void *from, size_t size) {
  send(session, from, size, MSG_NOSIGNAL); // If it fails, the next reception will too
}

/** Same handshake as `negotiate`, but as a client. */
static bool startRelay(int session) {
  rect.size = 0;
  if (!receive(session, 12)) return false;
  sendTo(session, "RFB 003.008\n", 12);
  if (!receive(session, 1) || !receive(session, rect.data[12])) return false;
  sendTo(session, (uint8_t[]){SEC_NONE}, 1); // Only protected by the permissions of the directory
  rect.size = 0;
  if (!receive(session, 4) || u32(rect.data)) return false;
  sendTo(session, "\1", 1); // Shared, to not kick other clients of the session

  rect.size = 0;
  if (!receive(session, 24)) return false;
  int width = u16(rect.data), height = u16(rect.data + 2);
  if (!receive(session, u32(rect.data + 20))) return false; // Name

  sendTo(session, client.format, sizeof client.format);
  sendTo(session, client.encodings, 4 + 4 * u16(client.encodings + 2));

  if (width != client.screenW || height != client.screenH) {
    if (!client.resizable) {
      fprintf(stderr, "The client cannot be resized to %dx%d\n", width, height);
      exit(1);
    }
    uint8_t data[16] = {UPDATE, 0, 0, 1};
    putRect(data + 4, 0, 0, width, height, ENC_DESKTOP_SIZE);
    writeClient(data, sizeof data);
    client.screenW = width;
    client.screenH = height;
  }

  // The client's last request was for the login screen, so ask a full image for it
  uint8_t request[] = {UPDATE_REQUEST, 0, 0, 0, 0, 0, width >> 8, width, height >> 8, height};
  sendTo(session, request, sizeof request);
  return true;
}

static void relayToSession(int session, const uint8_t *message, size_t size) {
  if (message[0] == SET_ENCODINGS) sendTo(session, client.encodings, 4 + 4 * u16(client.encodings + 2));
  else sendTo(session, message, size);
}

static bool relayToClient(int session) {
  rect.size = 0;
  if (!receive(session, 1)) return endSession(0);

  switch (rect.data[0]) {
    case UPDATE: {
      if (!receive(session, 3)) return endSession(0);
      int count = u16(rect.data + 2);
      writeClient(rect.data, 4);
      for (int i=0; i<count; i++) {
        if (!receiveRect(session)) return endSession(count == UNTIL_LAST_RECT ? count : count - i);
        writeClient(rect.data, rect.size);
        if ((int)u32(rect.data + 8) == ENC_LAST_RECT) break;
      }
      client.waiting = client.refresh = false;
      return true;
    }

    case BELL:
      writeClient(rect.data, 1);
      return true;

    case SERVER_CUT_TEXT: {
      if (!receive(session, 7)) return endSession(0);
      int64_t length = (int32_t)u32(rect.data + 4);
      if (!receive(session, llabs(length))) return endSession(0);
      writeClient(rect.data, rect.size);
      return true;
    }

    default:
      fprintf(stderr, "Unexpected message from the session: %d\n", rect.data[0]);
      exit(1);
  }
}

// end region
// region main loop

static bool isInput(uint8_t type) { return type == KEY_EVENT || type == POINTER_EVENT || type == QEMU_EVENT; }

/** In milliseconds, and not affected by changes of the system clock. */
static int64_t now(void) {
  struct timespec time;
  clock_gettime(CLOCK_MONOTONIC, &time);
  return time.tv_sec * 1000LL + time.tv_nsec / 1000000;
}

_Noreturn void serve(int manager, bool isLocal) {
  int session = -1;
  int64_t started = 0, lastInput = 0, idleTimeout = 0; //ms
  /** Waiting for the manager after a session. */
  bool isLeaving = false, isIdle = false;
  int loginTimeout = MAX(0, duration("LOGIN_TIMEOUT", setting("LOGIN_TIMEOUT")));
  alarm(loginTimeout); // Kills the process if not logged in at time
  negotiate(isLocal);
  initGreeter(manager);
  startGreeter(false);

  while (true) {
    // Negative descriptors are ignored by poll()
    struct pollfd sources[] = {{STDIN_FILENO, POLLIN, 0}, {manager, POLLIN, 0}, {session, POLLIN, 0}};
    bool isBuffered = isClientBuffered(), hasEnded = false;
    int timeout = -1;
    if (session >= 0 && idleTimeout > 0) timeout = MIN(INT_MAX, MAX(0, lastInput + idleTimeout - now()));
    if (poll(sources, 3, isBuffered ? 0 : timeout) < 0) exit(1);

    if (isBuffered || sources[0].revents) {
      size_t size;
      const uint8_t *message = readClientMessage(&size);
      if (message && isInput(*message)) lastInput = now();
      if (message && session >= 0) relayToSession(session, message, size);
      else if (message && !isLeaving) greeterClientMessage(message);
    }

    // Before, because a session can always have something to display
    if (session >= 0 && idleTimeout > 0 && now() - lastInput >= idleTimeout) {
      leaveSession();
      hasEnded = isIdle = true;
    } else if (sources[2].revents) hasEnded = !relayToClient(session);

    if (hasEnded) {
      close(session);
      session = -1;
      isLeaving = true;
      alarm(loginTimeout);
      // Let a chance to find it back, except if it fails in loop
      bool canResume = !isIdle && now() - started > 2000;
      sendMessage(manager, &(struct message){.type = canResume ? MSG_RESUME : MSG_LEAVE}, -1);
    }

    if (sources[1].revents) {
      struct message message;
      int fd;
      if (!receiveMessage(manager, &message, &fd)) closeClient();
      if (message.type == MSG_SESSION && fd >= 0) {
        isLeaving = !startRelay(fd);
        if (isLeaving) {
          close(fd);
          sendMessage(manager, &(struct message){.type = MSG_LEAVE}, -1);
        } else {
          alarm(0);
          session = fd;
          idleTimeout = message.value * 1000LL;
          started = lastInput = now();
        }
      } else if (isLeaving && message.type == MSG_READY) {
        startGreeter(isIdle);
        isLeaving = isIdle = false;
      } else greeterManagerMessage(&message);
      explicit_bzero(&message, sizeof message);
    }
  }
}

// end region
