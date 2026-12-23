#define _GNU_SOURCE
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/ssl.h>

#include "wlvncd.h"

enum { MAX_MESSAGE = 256 << 20, MAX_CLIPBOARD = 1 << 20 };

struct client client = {
  .screenW = 1920, .screenH = 1080,
  .format = {SET_FORMAT, 0, 0, 0, 32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0},
  .encodings = {SET_ENCODINGS},
};

static SSL_CTX *context;
static SSL *tls;


// region utils

uint8_t *append(struct buffer *buffer, size_t size) {
  if (buffer->size + size > MAX_MESSAGE) exit(1);
  if (buffer->size + size > buffer->capacity) {
    buffer->capacity = 2 * (buffer->size + size);
    buffer->data = realloc(buffer->data, buffer->capacity);
    if (!buffer->data) exit(1);
  }
  buffer->size += size;
  return buffer->data + buffer->size - size;
}

int u16(const uint8_t *b) { return b[0] << 8 | b[1]; }
uint32_t u32(const uint8_t *b) { return (uint32_t)u16(b) << 16 | u16(b + 2); }

uint8_t *putRect(uint8_t *to, int x, int y, int w, int h, int encoding) {
  uint16_t header[] = {htons(x), htons(y), htons(w), htons(h), htons(encoding >> 16), htons(encoding)};
  return mempcpy(to, header, sizeof header);
}

int pixelSize(void) { return client.format[4] / 8; }

uint8_t *putPixel(uint8_t *to, uint32_t color) {
  const uint8_t *format = client.format;
  int size = pixelSize();
  bool bigEndian = format[6];

  // Start with all bits set and subtract the complement of each channel, instead of adding channels to zero.
  // The result is the same but unused bits stay at 1. Old noVNC versions take them as alpha channel.
  uint32_t pixel = -1;
  for (int i=0; i<3; i++) {
    int max = u16(format + 8 + 2 * i), shift = format[14 + i] & 31;
    pixel -= (~color >> (16 - 8 * i) & 0xff) * max / 255 << shift;
  }

  for (int i=0; i<size; i++) *to++ = pixel >> 8 * (bigEndian ? size - 1 - i : i);
  return to;
}

// end region
// region io

/** @return the number of bytes read, `0` if there is nothing for us yet, or `-1` if the client is gone. */
static int readSome(void *to, int size) {
  if (!tls) {
    int n = read(STDIN_FILENO, to, size);
    return n > 0 ? n : -1;
  }
  int n = SSL_read(tls, to, size);
  if (n > 0) return n;
  return SSL_get_error(tls, n) == SSL_ERROR_WANT_READ ? 0 : -1;
}

static void readClient(void *to, size_t size) {
  while (size > 0) {
    int n = readSome(to, size);
    if (n < 0) exit(0);
    to += n;
    size -= n;
  }
}

void writeClient(const void *from, size_t size) {
  while (size > 0) {
    int n = tls ? SSL_write(tls, from, size) : write(STDIN_FILENO, from, size);
    if (n <= 0) exit(0);
    from += n;
    size -= n;
  }
}

void closeClient(void) {
  char ignored[4096];
  if (tls) SSL_shutdown(tls);
  shutdown(STDIN_FILENO, SHUT_WR);
  // Closing with unread data would be a reset, that clients show as an error
  alarm(5);
  while (read(STDIN_FILENO, ignored, sizeof ignored) > 0);
  exit(0);
}

bool isClientBuffered(void) { return tls && SSL_pending(tls) > 0; }

// end region
// region handshake

void loadCertificate(void) {
  context = SSL_CTX_new(TLS_server_method());
  SSL_CTX_set_min_proto_version(context, TLS1_2_VERSION);
  // By default, SSL_read() blocks until there is real data, even if it only received a TLS control message.
  // This would freeze the other direction of the relay.
  SSL_CTX_clear_mode(context, SSL_MODE_AUTO_RETRY);
  if (SSL_CTX_use_certificate_chain_file(context, "/etc/wlvnc/cert.pem") != 1 ||
      SSL_CTX_use_PrivateKey_file(context, "/etc/wlvnc/key.pem", SSL_FILETYPE_PEM) != 1) {
    fprintf(stderr, "Cannot load the certificate from /etc/wlvnc\n");
    exit(1);
  }
}

/** Encryption is mandatory, except from the machine itself: SSH tunnel or websockify. */
void negotiate(bool isLocal) {
  const char *geometry = getenv("GEOM");
  uint8_t data[256];
  if (geometry) sscanf(geometry, "%dx%d", &client.screenW, &client.screenH);
  if (client.screenW < PANEL_W || client.screenH < PANEL_H || client.screenW > 16384 || client.screenH > 16384) {
    fprintf(stderr, "Invalid size: %s\n", geometry);
    exit(1);
  }

  writeClient("RFB 003.008\n", 12);
  readClient(data, 12);
  if (memcmp(data, "RFB 003.", 8) || data[10] < '8') exit(1); // Also accepts the 003.889 of macOS

  // None must be the first, because noVNC selects VeNCrypt if it can, but doesn't support certificates
  if (isLocal) writeClient((uint8_t[]){2, SEC_NONE, SEC_VENCRYPT}, 3);
  else writeClient((uint8_t[]){1, SEC_VENCRYPT}, 2);
  readClient(data, 1);

  if (data[0] == SEC_VENCRYPT) {
    writeClient("\0\2", 2); // Version 0.2
    readClient(data, 2);
    writeClient((uint8_t[]){0, 1, 0, 0, SEC_X509_NONE >> 8, SEC_X509_NONE & 0xff}, 6); // Accepted, one sub-type
    readClient(data, 4);
    if (u32(data) != SEC_X509_NONE) exit(1);
    writeClient("\1", 1);
    SSL *ssl = SSL_new(context);
    if (!SSL_set_fd(ssl, STDIN_FILENO) || SSL_accept(ssl) != 1) exit(1);
    tls = ssl;
  } else if (data[0] != SEC_NONE || !isLocal) exit(1);

  writeClient("\0\0\0", 4); // Security is ok
  readClient(data, 1);      // Shared flag, unused

  char host[65] = "";
  gethostname(host, sizeof host - 1);
  uint32_t length = strlen(host), nameLength = htonl(length);
  uint8_t *to = mempcpy(data, (uint16_t[]){htons(client.screenW), htons(client.screenH)}, 4);
  to = mempcpy(to, client.format + 4, 16);
  to = mempcpy(to, &nameLength, 4);
  to = mempcpy(to, host, length);
  writeClient(data, to - data);
}

// end region
// region messages

/**
 * The relay must know where each message of the session ends, so only what it understands is requested.
 * Others are mostly extensions that need a state in both sides, and it would be lost between two sessions.
 */
static bool isRelayable(int encoding) {
  switch (encoding) {
    case ENC_RAW: case ENC_COPY: case ENC_TIGHT: case ENC_LAST_RECT:
    case ENC_CURSOR: case ENC_DESKTOP_SIZE: case ENC_EXT_DESKTOP_SIZE: case ENC_QEMU_KEY: case ENC_EXT_CLIPBOARD:
      return true;
    default:
      // Quality and compression levels
      return (encoding >= -32 && encoding <= -23) || (encoding >= -256 && encoding <= -247) ||
             (encoding >= -512 && encoding <= -412);
  }
}

static void setEncodings(const uint8_t *list, int count) {
  client.rre = client.tight = client.zrle = client.resizable = false;
  for (int i=0; i<count; i++) {
    int encoding = u32(list + 4 * i);
    if (encoding == ENC_RRE) client.rre = true;
    else if (encoding == ENC_TIGHT) client.tight = true;
    else if (encoding == ENC_ZRLE) client.zrle = true;
    else if (encoding == ENC_DESKTOP_SIZE) client.resizable = true;
  }
  // Unlike Tight, there is no way to reset the compression of ZRLE. Only use it when there is nothing better.
  if (client.tight) client.zrle = false;

  int kept = 0;
  for (int i=0; i<count && kept<MAX_ENCODINGS; i++) {
    int encoding = u32(list + 4 * i);
    if (!isRelayable(encoding) && !(client.zrle && encoding == ENC_ZRLE)) continue;
    memcpy(client.encodings + 4 + 4 * kept++, list + 4 * i, 4);
  }
  client.encodings[2] = kept >> 8;
  client.encodings[3] = kept;
}

/** The message being received. */
static struct buffer message;

static void receive(size_t size) {
  readClient(append(&message, size), size);
}

const uint8_t *readClientMessage(size_t *size) {
  uint8_t type;
  int n = readSome(&type, 1);
  if (n < 0) exit(0);
  if (n == 0) return NULL;

  message.size = 0;
  *append(&message, 1) = type;

  switch (type) {
    case SET_FORMAT: {
      receive(19);
      int depth = message.data[4];
      if ((depth != 8 && depth != 16 && depth != 32) || !message.data[7]) exit(1); // Color maps are not supported
      memcpy(client.format, message.data, sizeof client.format);
      break;
    }

    case SET_ENCODINGS:
      receive(3);
      receive(4 * u16(message.data + 2));
      setEncodings(message.data + 4, u16(message.data + 2));
      break;

    case UPDATE_REQUEST:
      receive(9);
      client.waiting = true;
      if (!message.data[1]) client.refresh = true; // Not incremental
      break;

    case KEY_EVENT: receive(7); break;
    case POINTER_EVENT: receive(5); break;

    case CUT_TEXT: {
      receive(7);
      int64_t length = llabs((int64_t)(int32_t)u32(message.data + 4)); // Negative for the extended clipboard
      if (length <= MAX_CLIPBOARD) {
        receive(length);
        break;
      }
      // Skip it, else anyone could take all the memory before the login
      uint8_t skipped[4096];
      for (int n; length > 0; length -= n) readClient(skipped, n = MIN(length, (int)sizeof skipped));
      return NULL;
    }

    // Extensions, only used if a session announced them. But clients keep them after a logout.
    case SET_DESKTOP_SIZE:
      receive(7);
      receive(16 * message.data[6]);
      break;

    case QEMU_EVENT:
      receive(11);
      if (message.data[1] != 0) exit(1); // Only the keyboard
      break;

    default: exit(1);
  }

  *size = message.size;
  return message.data;
}

// end region
