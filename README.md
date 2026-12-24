# wlvncd

A login screen for headless Linux machines, over VNC, with Wayland and X11 desktops. Like RDP on Windows: you connect, you log in, and your desktop appears **in the same connection**. After a logout, the login screen comes back, still without reconnecting.

![Login screen](docs/login.png)

Made for shared machines accessed remotely, like computer labs: one port for everyone, one session per user, and accounts from anything supported by PAM (local, LDAP, Active Directory, Kerberos, one-time codes...).

It uses the desktop and the VNC server that are already installed, see [Desktops](#desktops). GNOME and KDE need their X11 session for now.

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

There are many of them, so none is installed with wlvncd. It looks for what is there when a user logs in: labwc and sway on Wayland, or XFCE, MATE, Cinnamon, KDE and GNOME on X11. They also need a VNC server, wayvnc or the one of TigerVNC. For example, one of these on Debian and Ubuntu:

```sh
sudo apt install labwc wayvnc wlr-randr foot
sudo apt install xfce4 tigervnc-standalone-server
```

[docs/desktops.md](docs/desktops.md) has the full list, and how to choose when there are several.

## Configuration

Everything is in `/etc/wlvnc/conf`: screen size, desktop, accounts to list, keyboard layouts, languages, themes, and when to close sessions. PAM rules are in `/etc/pam.d/wlvnc`. See [docs/configuration.md](docs/configuration.md).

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

## Sources

| | |
|---|---|
| `src/frontend` | What talks to the network, without privileges: VNC, login screen, and its drawing |
| `src/manager` | What runs as root: accounts, PAM and sessions |
| `src/common.c` | Messages between them, and settings |
| `data` | Installed files, like `wlvnc-session` that starts the desktop |
| `packaging` | Description and scripts of the packages |

`make check` tests everything but the root part, with fake clients, sessions and accounts. No root needed. `FUZZ=5000 make check` to insist.

## License

[GPLv3](LICENSE)
