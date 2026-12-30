#!/bin/sh
# discord-webhook.sh - asks for the address of a Discord webhook and keeps it where the room server reads it:
# public rooms are then posted in that channel as they open. Installed by setup-server.sh as sfa-discord-webhook.
# Make the webhook in Discord: the channel's settings > Integrations > Webhooks > New Webhook > Copy Webhook URL.
# The address is a secret: whoever has it can post there. An empty answer stops the posts.
set -eu
FILE=/etc/sfa-rooms/discord-webhook
[ "$(id -u)" = 0 ] || { echo "Run it with sudo." >&2; exit 1; }
printf 'Paste the webhook address (it is not shown), then press Enter: '
trap 'stty echo 2>/dev/null || true' EXIT INT TERM
stty -echo 2>/dev/null || true
read -r url || url=
stty echo 2>/dev/null || true
echo
url=$(printf '%s' "$url" | tr -d '[:space:]')
case "$url" in
    *https://*https://*) echo "That was pasted more than once. Nothing changed: run this again and paste it once." >&2; exit 1 ;;
    "") rm -f "$FILE"; echo "No address: rooms aren't posted in Discord."; exit 0 ;;
    https://discord.com/api/webhooks/*/* | https://discordapp.com/api/webhooks/*/*) ;;
    *) echo "That isn't a Discord webhook address (https://discord.com/api/webhooks/...). Nothing changed." >&2; exit 1 ;;
esac
umask 077
printf '%s\n' "$url" > "$FILE.new"
chown root:sfa-rooms "$FILE.new"
chmod 640 "$FILE.new"
mv "$FILE.new" "$FILE"
echo "Saved. The next public room that stays open for 10 seconds is posted."
