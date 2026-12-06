#!/bin/sh
# loftail — a desktop viewer for log4cplus logs.
# Copyright (C) 2026 Valentyn Pavliuchenko
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program.  If not, see <https://www.gnu.org/licenses/>.
#
# SPDX-License-Identifier: GPL-3.0-or-later

# Starts the Dropbear server tst_sshlive talks to (Dockerfile.dropbear). Reads only the
# one variable that means anything to it: there is no sftp-server to leave out and no
# `stat` worth removing, the subject being the daemon rather than the tools.
#
#   LOFTAIL_CLIENT_PUBKEY  the one authorized key. Required.
set -eu

: "${LOFTAIL_CLIENT_PUBKEY:?the client public key must be passed in}"

home=/home/loftail
mkdir -p "$home/.ssh"
printf '%s\n' "$LOFTAIL_CLIENT_PUBKEY" >"$home/.ssh/authorized_keys"
chown -R loftail:loftail "$home/.ssh"
chmod 700 "$home/.ssh"
chmod 600 "$home/.ssh/authorized_keys"

# Per container start, as the OpenSSH images do, and printed in OpenSSH's public-key form
# where the harness already reads one: run-ssh-tests.sh writes known_hosts from
# /etc/ssh/ssh_host_ed25519_key.pub for every server alike.
hostkey=/etc/dropbear/dropbear_ed25519_host_key
rm -f "$hostkey"
dropbearkey -t ed25519 -f "$hostkey" >/dev/null 2>&1
dropbearkey -y -f "$hostkey" | grep '^ssh-ed25519 ' >/etc/ssh/ssh_host_ed25519_key.pub

# -F foreground, -E log to stderr (docker logs), -s no password logins, -g no password
# logins for root either, -r the one host key. No sftp-server exists in the image, so the
# subsystem request is refused and SshSession probes its way to Mode::Exec.
exec /usr/sbin/dropbear -F -E -s -g -p 22 -r "$hostkey"
