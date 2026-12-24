#define _GNU_SOURCE
#include <grp.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <glib.h>

#include "manager.h"

enum { MAX_LISTED = 64 };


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
  static GHashTable *sent;
  if (!sent) sent = g_hash_table_new(NULL, NULL);
  if (!user || g_hash_table_size(sent) == MAX_LISTED) return;
  if (!g_hash_table_add(sent, GUINT_TO_POINTER(user->pw_uid))) return;

  struct message message = {.type = MSG_USER, .value = user->pw_uid};
  int length = strcspn(user->pw_gecos, ","); // Other fields are the office, phone, etc.
  g_strlcpy(message.name, user->pw_name, sizeof message.name);
  g_strlcpy(message.text, user->pw_gecos, MIN(length, 95) + 1);
  // Users can edit their full name with chfn, so don't trust it
  if (!length || !g_utf8_validate(message.text, -1, NULL)) strcpy(message.text, message.name);
  readSaved(user->pw_uid, message.layout, message.language);
  sendMessage(channel, &message, -1);
}

void sendUsers(void) {
  g_auto(GStrv) names = g_strsplit_set(setting("USERS") ?: "", " ,", -1);
  for (char **name = names; *name; name++) {
    if (strcmp(*name, "auto")) {
      if (**name) sendUser(getpwnam(*name));
      continue;
    }

    setpwent();
    for (struct passwd *user; (user = getpwent());) {
      if (isHuman(user)) sendUser(user);
    }
    // Directories like LDAP or AD are usually not enumerable, so also list those who already came
    g_autoptr(GDir) dir = g_dir_open(STATE_DIR, 0, NULL);
    for (const char *file; dir && (file = g_dir_read_name(dir));) {
      if (*file != '.') sendUser(getpwuid(strtoul(file, NULL, 10)));
    }
  }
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

void userSetting(const struct passwd *user, const char *name, char value[16]) {
  g_auto(GStrv) list = settingList(name);
  *value = 0;
  for (char **item = list; *item; item++) {
    char *exception = strrchr(*item, ':');
    if (exception) {
      *exception++ = 0;
      if (**item == '@' ? !isMember(user, *item + 1) : strcmp(*item, user->pw_name)) continue;
    }
    g_strlcpy(value, exception ?: *item, 16);
  }
}

int userDuration(const struct passwd *user, const char *name) {
  char value[16];
  userSetting(user, name, value);
  return duration(name, value);
}

void restoreChoices(uid_t id) {
  char layout[32], language[32];
  readSaved(id, layout, language);
  if (*layout && !choices.layoutTouched) strcpy(choices.layout, layout);
  if (*language && !choices.languageTouched) strcpy(choices.language, language);
  // They become arguments of the session, so only accept what is allowed by the settings
  if (!isChoice("LAYOUTS", choices.layout)) *choices.layout = 0;
  if (!isChoice("LANGS", choices.language)) *choices.language = 0;
}
