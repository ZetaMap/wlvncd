# Configuration

`/etc/wlvnc/conf`, applied to new connections. Everything can be disabled with `none` or `off`.

| Name | Example | |
|---|---|---|
| `GEOM` | `1920x1080` | Screen size |
| `SESSION` | `xfce` | Desktop to run, instead of the first that is found |
| `VNC` | `w0vncserver ...` | Command to run instead of wayvnc |
| `USERS` | `"auto alice"` | Accounts to list: names, and/or `auto` for local ones and those who already logged in. Other names can still be typed |
| `LAYOUTS` | `"fr us fr:bepo"` | Keyboard layouts to choose from (F1) |
| `LANGS` | `"fr_FR en_US"` | Languages to choose from (F2) |
| `THEMES` | `"dark light"` | Themes to choose from (F3), can be custom colors |
| `LOGIN_TIMEOUT` | `2m` | Time to log in, also when the login screen comes back after a session |
| `LOGOUT` | `login`, `close` | Show the login screen again after a logout, or end the connection |
| `IDLE_TIMEOUT` | `30m` | Leave the session after some time without keyboard or mouse. It stays open |
| `DISCONNECTED_TIMEOUT` | `12h` | Close the session and its applications after some time without any client. `0` to do it at once |

## Closing sessions

Durations are in `s`, `m`, `h` or `d`. The last three can have exceptions for users and groups, and the last one that matches is used. For a computer lab, where a session left open on a machine is closed after half a day, except for teachers:

```sh
IDLE_TIMEOUT="30m @teachers:2h"
DISCONNECTED_TIMEOUT="12h @teachers:off"
```

By default, sessions are never left or closed by themselves. `DISCONNECTED_TIMEOUT` only applies to sessions started after changing it. When one is closed, unsaved work is lost, as with a logout. Programs started in the background can survive to it, set `KillUserProcesses=yes` in `/etc/systemd/logind.conf` to avoid that.

## For one user

Users can have a `~/.config/wlvnc`, which is a shell script:

```sh
SESSION=sway
GEOM=1280x720
LAYOUT=fr:bepo       # Only if LAYOUTS is disabled
```

## PAM

PAM rules are in `/etc/pam.d/wlvnc`. By default, they are the ones of a console login, without system accounts like root.
