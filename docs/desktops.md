# Desktops

There are many of them, so none is installed with wlvncd. It looks for what is there when a user logs in:

| Desktop | VNC server | |
|---|---|---|
| labwc, sway | [wayvnc](https://github.com/any1/wayvnc), and wlr-randr for the screen size | Used first if installed |
| XFCE, MATE, Cinnamon, KDE before 6.8, and GNOME before 49 | Xvnc, from [TigerVNC](https://tigervnc.org) | On X11. The most compatible, also with old distributions |
| XFCE 4.20 on Wayland | wayvnc, wlr-randr and labwc | With `SESSION=xfce-wayland` |
| Others on X11 | Xvnc | Should work, not tested |

For example, one of these on Debian and Ubuntu:

```sh
sudo apt install labwc wayvnc wlr-randr foot
sudo apt install xfce4 tigervnc-standalone-server
```

`SESSION` selects a desktop when there are several. It's the name of a file in `/usr/share/xsessions` or `/usr/share/wayland-sessions`, as for other login managers, or the command of a wlroots compositor. If a desktop has both, X11 is used when Xvnc is installed.

`VNC` replaces wayvnc by another server for Wayland, as long as it can listen on a unix socket without password. Tested with the `w0vncserver` of TigerVNC 1.16.

A VNC server that is already running cannot be used: it only shows the screen of who started it, and wlvncd needs one for each user.
