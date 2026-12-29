#!/bin/bash
#
# Install or update laps on an OpenWrt router over SSH.
#
# Build the binary first with: make image-openwrt-mt7621
#
# usage: install-openwrt.sh root@<router> [ssh options...]
#
# An existing /etc/config/laps and certificate on the router are kept.

set -euo pipefail

if [[ $# -lt 1 ]]; then
    echo "usage: $0 root@<router> [ssh options...]" >&2
    exit 1
fi

TARGET=$1
shift
SSH=(ssh "$@" "$TARGET")

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BINARY=${LAPS_BINARY:-$ROOT/build-openwrt-mt7621/lapsRelay}

# OpenWrt has no sftp server by default, so copy through ssh instead of scp.
# Files are written under a temporary name and then renamed into place.
put() { # local-file remote-path mode
    "${SSH[@]}" "cat > '$2.new' && chmod $3 '$2.new' && mv '$2.new' '$2'" < "$1"
}

ARCH=$("${SSH[@]}" '. /etc/openwrt_release; echo "$DISTRIB_ARCH"')
if [[ $ARCH != mipsel_24kc ]]; then
    echo "Router is '$ARCH', but this binary is for mipsel_24kc" >&2
    exit 1
fi

echo "Copying lapsRelay"
put "$BINARY" /usr/bin/lapsRelay 755

echo "Installing service"
put "$ROOT/scripts/openwrt/laps.init" /etc/init.d/laps 755
if ! "${SSH[@]}" '[ -f /etc/config/laps ]'; then
    put "$ROOT/scripts/openwrt/laps.config" /etc/config/laps 644
fi

"${SSH[@]}" 'sh -s' << 'END'
set -e
mkdir -p /etc/laps
cd /etc/laps
if [ ! -f server-key.pem ] || [ ! -f server-cert.pem ]; then
    echo "Creating self-signed certificate"
    printf '[req]\ndistinguished_name=dn\n[dn]\n' > /tmp/laps-openssl.cnf
    umask 077
    # P-256 handshakes are much cheaper than RSA on a router CPU
    openssl req -config /tmp/laps-openssl.cnf -nodes -x509 -days 3650 \
        -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 \
        -subj "/CN=$(cat /proc/sys/kernel/hostname)" \
        -keyout server-key.pem -out server-cert.pem 2>/dev/null
    rm -f /tmp/laps-openssl.cnf
fi
chown -R nobody /etc/laps
chmod 755 /etc/laps
chmod 600 server-key.pem
chmod 644 server-cert.pem

/etc/init.d/laps enable
/etc/init.d/laps restart
END

echo "Installed. Logs: ssh $TARGET logread -e laps -f"
