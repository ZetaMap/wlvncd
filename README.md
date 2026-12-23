# wlvncd

A login screen for headless Linux machines, over VNC, with Wayland and X11 desktops. Like RDP on Windows: you connect, you log in, and your desktop appears **in the same connection**. After a logout, the login screen comes back, still without reconnecting.

![Login screen](docs/login.png)

Made for shared machines accessed remotely, like computer labs: one port for everyone, one session per user, and accounts from anything supported by PAM (local, LDAP, Active Directory, Kerberos, one-time codes...).

It uses the desktop and the VNC server that are already installed, see [Desktops](#desktops). KDE needs its X11 session for now, and GNOME on Wayland is experimental.

## How it works

```
             one connection, kept until the client leaves
 VNC client <============================================> frontend ----> login screen
 (TigerVNC, noVNC)                                     (unprivileged) \-> VNC server of the user's session
                                                              |
                                                       manager (root): PAM, sessions
```

- A Wayland session cannot be moved to another compositor, but the VNC connection doesn't belong to Wayland. So the frontend keeps it, and only changes what is behind.
- The frontend is a VNC server for the client, and a VNC client for the session, both with [LibVNCServer](https://github.com/LibVNC/libvncserver). The login screen is drawn in the same image.
- Sessions are opened with logind and survive to the client. Connect again to find your applications as you left them, or from two clients at the same time to share the screen.
- On Wayland, if the VNC server crashes, it's restarted and the client doesn't notice it. On X11 it's also the display, so the session ends.

## Install

Tested on Ubuntu 24.04 and 26.04. Older distributions only need LibVNCServer 0.9.13 and TigerVNC, but were not tested. There are packages for Debian and Ubuntu, Fedora, and Arch, but nobody tried the last two on a real system yet:

```sh
sudo apt install ./wlvncd_*.deb
sudo dnf install ./wlvncd-*.rpm
sudo pacman -U wlvncd-*.pkg.tar.zst
```

A desktop is also needed if there is none yet, see [Desktops](#desktops). Then open the port 5900. The first start creates a self-signed certificate for the name of the machine:

```sh
sudo systemctl enable --now wlvncd.socket
```

<details>
<summary>From the sources</summary>

```sh
sudo apt install gcc make pkg-config libpango1.0-dev libvncserver-dev libxkbcommon-dev libpam0g-dev \
                 dbus openssl
make
sudo make install
sudo systemd-sysusers
sudo systemctl daemon-reload
```

`make deb`, `make rpm` and `make archlinux` build the packages with [nfpm](https://nfpm.goreleaser.com). A package must be built on its distribution, or an older one.
</details>

Then connect with TigerVNC, after copying `/etc/wlvnc/cert.pem` from the server:

```sh
vncviewer -SecurityTypes X509None -X509CA cert.pem server-name
```

`X509None` means that VNC itself has no password: the connection is encrypted, and the password is typed in the login screen. To use your own certificate, replace `cert.pem` and `key.pem` in `/etc/wlvnc`.

### In a browser

[noVNC](https://github.com/novnc/noVNC) can connect directly to the port 5900, with an address like `wss://server-name:5900`. Browsers only accept it if they trust the certificate, so use one that is valid for the name of the server. websockify is not needed.

Connections from the machine itself don't need encryption, so an SSH tunnel also works with any client: `ssh -L 5900:127.0.0.1:5900 server-name`.

## Desktops

There are many of them, so none is installed with wlvncd. It looks for what is there when a user logs in:

| Desktop | VNC server | |
|---|---|---|
| labwc, sway | [wayvnc](https://github.com/any1/wayvnc), and wlr-randr for the screen size | Used first if installed |
| XFCE, MATE, Cinnamon, KDE before 6.8, and GNOME before 49 | Xvnc, from [TigerVNC](https://tigervnc.org) | On X11. The most compatible, also with old distributions |
| XFCE 4.20 on Wayland | wayvnc, wlr-randr and labwc | With `SESSION=xfce-wayland` |
| GNOME on Wayland | w0vncserver, from TigerVNC 1.16 | With `SESSION=gnome`, see [below](#gnome) |
| Others on X11 | Xvnc | Should work, not tested |

For example, one of these on Debian and Ubuntu:

```sh
sudo apt install labwc wayvnc wlr-randr foot
sudo apt install xfce4 tigervnc-standalone-server
```

`SESSION` selects a desktop when there are several. It's the name of a file in `/usr/share/xsessions` or `/usr/share/wayland-sessions`, as for other login managers, or the command of a wlroots compositor. If a desktop has both, X11 is used when Xvnc is installed.

`VNC` replaces wayvnc by another server for Wayland, as long as it can listen on a unix socket without password. Tested with the `w0vncserver` of TigerVNC 1.16.

A VNC server that is already running cannot be used: it only shows the screen of who started it, and wlvncd needs one for each user.

### GNOME

Tested with GNOME 50. It's a complete session, but without any physical screen.

- TigerVNC 1.16.2 crashes in about one login out of eight, which goes back to the login screen. [This patch](docs/tigervnc-gnome.patch) fixes it.
- GNOME asks before sharing the screen, but nobody can see the question before being connected. So the answer is saved in advance for `w0vncserver`, for the user who logs in. `w0vncserver-forget` removes it.
- Users can only have one GNOME session, so not on the machine itself at the same time. The screen size is always `GEOM`.

## Configuration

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

Durations are in `s`, `m`, `h` or `d`. The last three can have exceptions for users and groups, and the last one that matches is used. For a computer lab, where a session left open on a machine is closed after half a day, except for teachers:

```sh
IDLE_TIMEOUT="30m @teachers:2h"
DISCONNECTED_TIMEOUT="12h @teachers:off"
```

By default, sessions are never left or closed by themselves. `DISCONNECTED_TIMEOUT` only applies to sessions started after changing it. When one is closed, unsaved work is lost, as with a logout. Programs started in the background can survive to it, set `KillUserProcesses=yes` in `/etc/systemd/logind.conf` to avoid that.

Users can have a `~/.config/wlvnc`, which is a shell script:

```sh
SESSION=sway
GEOM=1280x720
LAYOUT=fr:bepo       # Only if LAYOUTS is disabled
```

PAM rules are in `/etc/pam.d/wlvnc`. By default, they are the ones of a console login, without system accounts like root.

## Security

- What talks to the network runs as `wlvnc`, a user without any rights. The root part only talks to it with fixed-size messages.
- Without encryption, connections are only accepted from the machine itself.
- By default, a login must be done in two minutes. The connection is closed after three failures. To block addresses, use fail2ban or `pam_faillock`. Behind a proxy, all clients have the address of the proxy.
- There can be 256 clients at the same time, see `MaxConnections` in `wlvncd.socket`.
- As with any login screen without a reserved key like Ctrl+Alt+Del, a user can leave a fake one in fullscreen on a client that others will use. Close the client between users, `LOGOUT=close` helps for that.

## Limits

- No sound and no file transfer: VNC has none of them. Characters outside of Latin-1, like €, cannot be pasted from noVNC, and need LibVNCServer 0.9.15 to be pasted in X11 desktops. Before 0.9.14, the keyboard layout is the one of the client and its window cannot change the screen size.
- A client that disappears without closing its connection is only noticed after two minutes, or about a quarter of an hour if it was receiving an image.
- Not tested with SELinux.

## Tests

`make check` tests everything but the root part, with fake clients, sessions and accounts. No root needed. `FUZZ=5000 make check` to insist.

## License

[GPLv3](LICENSE)
