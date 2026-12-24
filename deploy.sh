#!/bin/sh
# deploy.sh - alle Programme bauen und nach /data/datarouter/bin installieren
#
# Quellen bleiben unter /data/devel/datarouter, gestartet wird ausschliesslich
# aus /data/datarouter. Dieses Skript baut und kopiert nur.
set -e

SRC=$(cd "$(dirname "$0")" && pwd)
DEST=${DEST:-/data/datarouter/bin}

PROGRAMS="datarouter:datarouter udphub:udphub aprsserver:aprsserver dapnetserver:dapnetserver"
PROGRAMS="$PROGRAMS dapnetconnector:dapnetconnector mmdvmserver:mmdvmserver"
PROGRAMS="$PROGRAMS mmdvmconnector:mmdvmconnector dmrinterlink:dmrinterlink"
PROGRAMS="$PROGRAMS dmrparrot:dmrparrot ax25bridge:ax25bridge ax25conn:ax25conn"
PROGRAMS="$PROGRAMS hyteraserver:hyteraserver"

mkdir -p "$DEST"

for entry in $PROGRAMS; do
    dir=${entry%%:*}
    bin=${entry##*:}
    printf '%-16s ' "$dir"
    if (cd "$SRC/$dir" && make clean >/dev/null 2>&1 && make >/dev/null 2>&1 && cp -f "$bin" "$DEST/"); then
        echo ok
    else
        echo FEHLER
        (cd "$SRC/$dir" && make clean >/dev/null 2>&1)
        exit 1
    fi
done

# Quellbaum bleibt reine Quelle: keine Binaries, keine Objekte
for entry in $PROGRAMS; do
    dir=${entry%%:*}
    (cd "$SRC/$dir" && make clean >/dev/null 2>&1)
done

chmod 755 "$DEST"/* 2>/dev/null || true
echo "installiert nach $DEST"
