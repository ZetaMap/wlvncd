#define _GNU_SOURCE
#include <locale.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <glib.h>

#include "manager.h"


/** @return `NULL` if cancelled, or if the frontend is gone. */
static char *ask(const char *label, bool visible) {
  struct message message = {.type = MSG_ASK, .value = visible};
  const char *user = NULL;
  pam_get_item(pam, PAM_USER, (const void**)&user);
  g_strlcpy(message.name, user ?: "", sizeof message.name);
  g_strlcpy(message.text, label, sizeof message.text);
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
    g_strlcpy(message.text, messages[i]->msg, sizeof message.text);
    sendMessage(channel, &message, -1);
  }
  return PAM_SUCCESS;
}

/** Replaces the default delay after a failure, to not freeze the screen when the user has just cancelled. */
static void failDelay(int result, unsigned micros, void *_) {
  if (result != PAM_SUCCESS && !cancelled) usleep(micros);
}

int authenticate(const char *address) {
  static const struct pam_conv conversation = {converse, NULL};
  g_autofree char *locale = *choices.language ? localeName(choices.language) : NULL;
  if (locale) unsetenv("LANGUAGE"); // Has priority over the locale for translations
  setlocale(LC_ALL, locale ?: "");

  cancelled = false;
  if (pam_start("wlvnc", *choices.name ? choices.name : NULL, &conversation, &pam) != PAM_SUCCESS) _exit(1);
  pam_set_item(pam, PAM_RHOST, address);
  pam_set_item(pam, PAM_FAIL_DELAY, failDelay);
  int result = pam_authenticate(pam, 0);
  if (result == PAM_SUCCESS) result = pam_acct_mgmt(pam, 0);
  if (result == PAM_NEW_AUTHTOK_REQD) result = pam_chauthtok(pam, PAM_CHANGE_EXPIRED_AUTHTOK);
  return result;
}

struct passwd *authenticatedUser(void) {
  const char *name = NULL;
  pam_get_item(pam, PAM_USER, (const void**)&name);
  struct passwd *user = name ? getpwnam(name) : NULL;
  if (!user) _exit(1);
  return user;
}
