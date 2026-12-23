#!/bin/sh
set -e
systemd-sysusers wlvncd.conf
[ ! -d /run/systemd/system ] || systemctl daemon-reload
