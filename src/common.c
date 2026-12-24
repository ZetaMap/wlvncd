#define _GNU_SOURCE
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include <glib.h>

#include "common.h"


// region messages

void sendMessage(int channel, const struct message *message, int fd) {
  char ancillary[CMSG_SPACE(sizeof fd)] = {0};
  struct iovec data = {(void*)message, sizeof *message};
  struct msghdr packet = {.msg_iov = &data, .msg_iovlen = 1};
  if (fd >= 0) {
    packet.msg_control = ancillary;
    packet.msg_controllen = sizeof ancillary;
    struct cmsghdr *header = CMSG_FIRSTHDR(&packet);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof fd);
    memcpy(CMSG_DATA(header), &fd, sizeof fd);
  }
  sendmsg(channel, &packet, MSG_NOSIGNAL); // If it fails, the next reception will too
}

bool receiveMessage(int channel, struct message *message, int *fd) {
  char ancillary[CMSG_SPACE(sizeof *fd)];
  struct iovec data = {message, sizeof *message};
  struct msghdr packet = {.msg_iov = &data, .msg_iovlen = 1};
  if (fd) {
    *fd = -1;
    packet.msg_control = ancillary;
    packet.msg_controllen = sizeof ancillary;
  }
  if (recvmsg(channel, &packet, MSG_CMSG_CLOEXEC) != sizeof *message) return false;

  // The manager must not trust what comes from the frontend
  message->name[sizeof message->name - 1] = message->text[sizeof message->text - 1] = 0;
  message->layout[sizeof message->layout - 1] = message->language[sizeof message->language - 1] = 0;
  struct cmsghdr *header = fd ? CMSG_FIRSTHDR(&packet) : NULL;
  if (header && header->cmsg_type == SCM_RIGHTS) memcpy(fd, CMSG_DATA(header), sizeof *fd);
  return true;
}

// end region
// region settings

static bool isOff(const char *value) {
  return !value || !*value || !strcasecmp(value, "none") || !strcasecmp(value, "off");
}

char *setting(const char *name) {
  char *value = getenv(name);
  return isOff(value) ? NULL : value;
}

int duration(const char *name, const char *value) {
  static const char units[] = "smhd";
  static const int seconds[] = {1, 60, 3600, 86400};
  if (isOff(value)) return -1;
  if (!strcmp(value, "0")) return 0;

  char *end;
  long number = strtol(value, &end, 10);
  const char *unit = *end && !end[1] ? strchr(units, *end) : NULL;
  if (unit && end != value && number >= 0 && number <= INT_MAX / seconds[unit - units]) {
    return number * seconds[unit - units];
  }
  fprintf(stderr, "Invalid duration in %s: %s\n", name, value);
  return -1;
}

char **settingList(const char *name) {
  const char *value = setting(name);
  char **list;
  return value && g_shell_parse_argv(value, NULL, &list, NULL) ? list : g_new0(char*, 1);
}

bool isChoice(const char *name, const char *value) {
  g_auto(GStrv) list = settingList(name);
  return g_strv_contains((const char* const*)list, value);
}

char *localeName(const char *language) {
  return g_strconcat(language, strchr(language, '.') ? NULL : ".UTF-8", NULL);
}

// end region
