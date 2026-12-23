#!/bin/sh
# Not for an upgrade: the argument is "upgrade" for dpkg, and the number of remaining versions for rpm
case $1 in upgrade|1) exit; esac
[ ! -d /run/systemd/system ] || systemctl disable --now wlvncd.socket || :
