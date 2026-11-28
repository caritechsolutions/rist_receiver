#!/bin/bash
# Installs psipgen (ATSC PSIP generator) from the rist_receiver repo.
#   curl -sSL "https://raw.githubusercontent.com/caritechsolutions/rist_receiver/main/psip/install.sh?$(date +%s)" | sudo bash
# Safe to re-run: it rebuilds the binary and leaves existing configs alone.
set -e
BRANCH="${PSIP_BRANCH:-main}"
REPO="https://github.com/caritechsolutions/rist_receiver"

if [ "$(id -u)" != "0" ]; then echo "This script must be run as root" 1>&2; exit 1; fi

if [ -n "$PSIP_SRC" ]; then
    SRC="$PSIP_SRC"                      # build from a local copy (testing)
else
    command -v git >/dev/null && command -v gcc >/dev/null && command -v make >/dev/null || {
        apt-get update && apt-get install -y git build-essential; }
    TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
    git clone --depth 1 --branch "$BRANCH" "$REPO" "$TMP/repo"
    SRC="$TMP/repo/psip"
fi

BUILD="$(mktemp -d)"
cp "$SRC/psipgen.c" "$SRC/Makefile" "$BUILD/"
make -C "$BUILD" psipgen
install -m 755 "$BUILD/psipgen" /usr/local/bin/psipgen
rm -rf "$BUILD"

mkdir -p /etc/psipgen /var/lib/psipgen
install -m 644 "$SRC/example.conf" /etc/psipgen/example.conf.sample
install -m 755 "$SRC/epg_fetch.py" /usr/local/bin/psip-epg-fetch
install -m 644 "$SRC/fetch.ini.sample" /etc/psipgen/fetch.ini.sample
if [ ! -f /etc/psipgen/fetch.ini ]; then
    install -m 600 "$SRC/fetch.ini.sample" /etc/psipgen/fetch.ini
fi

if command -v systemctl >/dev/null && [ -d /etc/systemd/system ]; then
    install -m 644 "$SRC/psipgen@.service" /etc/systemd/system/psipgen@.service
    install -m 644 "$SRC/psip-epg-fetch.service" "$SRC/psip-epg-fetch.timer" /etc/systemd/system/
    systemctl daemon-reload || true
    systemctl enable --now psip-epg-fetch.timer || true
    # restart any instances that are already running so they pick up the new binary
    for u in $(systemctl list-units --plain --no-legend 'psipgen@*' 2>/dev/null | awk '{print $1}'); do
        systemctl restart "$u" || true
    done
fi

echo
echo "psipgen installed: /usr/local/bin/psipgen"
echo "Sample config:     /etc/psipgen/example.conf.sample"
echo "Guide source:      /etc/psipgen/fetch.ini  (set the CARI-IPTV address and site key)"
echo "Start one RF:      cp the sample to /etc/psipgen/<name>.conf, edit it, then"
echo "                   systemctl enable --now psipgen@<name>"
