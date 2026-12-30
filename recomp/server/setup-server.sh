#!/bin/sh
# setup-server.sh - installs the online room server on a Linux server (any Debian/Ubuntu or Oracle Linux
# with systemd; the project's runs on a Vultr Ubuntu 24.04 server) and keeps it running.
#
# Copy this file and room_server.py to the server (same folder), then run:   sudo sh setup-server.sh
# Running it again updates the server to the room_server.py next to it and restarts it.
#
# What it does:
#   - installs Python 3 if it's missing
#   - puts room_server.py in /opt/sfa-rooms, owned by root, run by its own unprivileged user (sfa-rooms)
#   - a systemd service (sfa-rooms) that starts with the machine and restarts if it stops
#   - opens TCP port 47821 in the machine's own firewall (iptables on Oracle's Ubuntu images, or firewalld/ufw)
# It doesn't change the cloud's network rules: the port must also be allowed there (see SERVER-SETUP.txt).
#
# SFA_DRY_RUN=1 prints what it would do instead.
set -eu

PORT=47821
DIR=/opt/sfa-rooms
USER_NAME=sfa-rooms
HERE=$(cd "$(dirname "$0")" && pwd)

run() {
    if [ "${SFA_DRY_RUN:-}" = 1 ]; then echo "+ $*"; else "$@"; fi
}

if [ "${SFA_DRY_RUN:-}" != 1 ] && [ "$(id -u)" != 0 ]; then
    echo "Run it with sudo:  sudo sh $0" >&2
    exit 1
fi
if [ ! -f "$HERE/room_server.py" ]; then
    echo "room_server.py isn't next to this script ($HERE)" >&2
    exit 1
fi

echo "== Python"
if ! command -v python3 >/dev/null 2>&1; then
    if command -v apt-get >/dev/null 2>&1; then run apt-get update; run apt-get install -y python3
    elif command -v dnf >/dev/null 2>&1; then run dnf install -y python3
    else echo "Install Python 3, then run this again." >&2; exit 1; fi
fi
python3 --version || true

echo "== Files and user"
if ! id "$USER_NAME" >/dev/null 2>&1; then
    run useradd --system --no-create-home --shell /usr/sbin/nologin "$USER_NAME"
fi
run mkdir -p "$DIR"
run install -o root -g root -m 0644 "$HERE/room_server.py" "$DIR/room_server.py"
run install -d -o root -g "$USER_NAME" -m 0750 /etc/sfa-rooms   # (the Discord webhook's address, if there is one)
if [ -f "$HERE/discord-webhook.sh" ]; then
    run install -o root -g root -m 0755 "$HERE/discord-webhook.sh" /usr/local/sbin/sfa-discord-webhook
fi

echo "== Service"
UNIT=/etc/systemd/system/sfa-rooms.service
UNIT_TEXT="[Unit]
Description=Star Fox Assault recomp online room server
After=network-online.target
Wants=network-online.target

[Service]
User=$USER_NAME
Group=$USER_NAME
ExecStart=/usr/bin/env python3 -u $DIR/room_server.py --host 0.0.0.0 --port $PORT --no-hint --discord-webhook-file /etc/sfa-rooms/discord-webhook
Restart=always
RestartSec=3
# it needs nothing but its port
NoNewPrivileges=yes
ProtectSystem=strict
ProtectHome=yes
PrivateTmp=yes
PrivateDevices=yes
ProtectKernelTunables=yes
ProtectKernelModules=yes
ProtectControlGroups=yes
RestrictAddressFamilies=AF_INET AF_INET6 AF_UNIX
LimitNOFILE=4096

[Install]
WantedBy=multi-user.target
"
if [ "${SFA_DRY_RUN:-}" = 1 ]; then echo "+ write $UNIT:"; echo "$UNIT_TEXT"; else printf '%s' "$UNIT_TEXT" > "$UNIT"; fi
run systemctl daemon-reload
run systemctl enable sfa-rooms
run systemctl restart sfa-rooms

echo "== Firewall (this machine)"
if command -v firewall-cmd >/dev/null 2>&1 && firewall-cmd --state >/dev/null 2>&1; then
    run firewall-cmd --permanent --add-port=$PORT/tcp
    run firewall-cmd --reload
elif command -v ufw >/dev/null 2>&1 && ufw status 2>/dev/null | grep -q "Status: active"; then
    run ufw allow $PORT/tcp
elif command -v iptables >/dev/null 2>&1; then
    # Oracle's Ubuntu images end the INPUT chain with a REJECT rule: the port goes in before it
    if ! iptables -C INPUT -p tcp --dport $PORT -m state --state NEW -j ACCEPT 2>/dev/null; then
        LINE=$(iptables -L INPUT --line-numbers -n | awk '$2 == "REJECT" {print $1; exit}')
        if [ -n "$LINE" ]; then run iptables -I INPUT "$LINE" -p tcp --dport $PORT -m state --state NEW -j ACCEPT
        else run iptables -A INPUT -p tcp --dport $PORT -m state --state NEW -j ACCEPT; fi
    fi
    if command -v netfilter-persistent >/dev/null 2>&1; then run netfilter-persistent save
    elif [ -d /etc/iptables ]; then
        if [ "${SFA_DRY_RUN:-}" = 1 ]; then echo "+ iptables-save > /etc/iptables/rules.v4"; else iptables-save > /etc/iptables/rules.v4; fi
    else echo "(the port rule lasts until a restart: install iptables-persistent to keep it)"; fi
else
    echo "(no firewall tool found: nothing to open)"
fi

echo "== Check"
if [ "${SFA_DRY_RUN:-}" != 1 ]; then
    sleep 2
    if systemctl is-active --quiet sfa-rooms; then
        echo "The room server is running on port $PORT."
        echo "In the game (Online > Room server), enter this server's public IP address (shown on its page in the cloud console)."
        echo "Its log:  sudo journalctl -u sfa-rooms -f"
    else
        echo "The service didn't start; its log:" >&2
        journalctl -u sfa-rooms -n 30 --no-pager >&2 || true
        exit 1
    fi
fi
