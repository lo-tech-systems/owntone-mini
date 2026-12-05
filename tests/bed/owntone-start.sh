#!/bin/sh
# Starts dbus and avahi inside the container, makes the pipe, then runs
# owntone-mini in the foreground. The log directory is a volume, so the bed's
# driver can read the log after a run.
set -e

mkdir -p /run/dbus /var/log/owntone /run/owntone-mini /run/autostream-pipes
chown owntone /var/log/owntone /run/owntone-mini
rm -f /run/dbus/pid
dbus-daemon --system --fork
avahi-daemon --daemonize --no-chroot

FIFO=/run/autostream-pipes/autostream.fifo
[ -p "$FIFO" ] || mkfifo -m 0666 "$FIFO"

exec /usr/sbin/owntone -f -c /etc/owntone-settings.json
