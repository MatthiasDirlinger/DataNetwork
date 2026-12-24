#!/bin/sh
# build.sh - alle Programme bauen, jeweils frisch nach 'make clean'
#
#   ./build.sh              jedes Programm: make clean && make
#   ./build.sh --clean-only nur aufraeumen, nicht bauen
#   ./build.sh --no-clean   ohne vorheriges clean bauen (inkrementell)
#
# Exitcode 0 nur wenn jedes Programm fehlerfrei baut.
set -u

SRC=$(cd "$(dirname "$0")" && pwd)

PROGRAMS="datarouter udphub aprsserver dapnetserver dapnetconnector"
PROGRAMS="$PROGRAMS mmdvmserver mmdvmconnector dmrinterlink dmrparrot"
PROGRAMS="$PROGRAMS ax25bridge ax25conn hyteraserver aprsconnector aprsbridge aprsax25bridge aisbridge map"
PROGRAMS="$PROGRAMS mqttserver mqttconnector dmropenbridge dstarsserver dstarconnector dstardmrbridge winlinkserver ircgate"

DO_CLEAN=1
CLEAN_ONLY=0
for arg in "$@"; do
    case "$arg" in
        --no-clean) DO_CLEAN=0 ;;
        --clean-only) CLEAN_ONLY=1 ; DO_CLEAN=1 ;;
        -h|--help)
            sed -n '2,8p' "$0" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        *) echo "build.sh: unbekannte Option $arg" >&2; exit 2 ;;
    esac
done

# Vocoder-Bibliothek fuer dstardmrbridge (transcoder AMBE <-> AMBE+2).
# Ohne cmake baut die Bruecke ohne Transcoding (reines Bit-Umsortieren).
if [ "$CLEAN_ONLY" = 0 ] && [ -x "$SRC/third_party/build-mbevocoder.sh" ]; then
    if command -v cmake >/dev/null 2>&1; then
        printf '%-16s ' mbevocoder
        if out=$("$SRC/third_party/build-mbevocoder.sh" 2>&1); then
            echo ok
        else
            echo "FEHLER (Bruecke baut ohne Transcoding)"
            printf '%s\n' "$out" | tail -5
        fi
    fi
fi

failed=0
for dir in $PROGRAMS; do
    if [ ! -d "$SRC/$dir" ]; then
        printf '%-16s FEHLT\n' "$dir"
        failed=1
        continue
    fi
    printf '%-16s ' "$dir"
    if [ "$DO_CLEAN" = 1 ]; then
        (cd "$SRC/$dir" && make clean >/dev/null 2>&1)
    fi
    if [ "$CLEAN_ONLY" = 1 ]; then
        echo "clean"
        continue
    fi
    if out=$(cd "$SRC/$dir" && make 2>&1); then
        warn=$(printf '%s\n' "$out" | grep -c 'warning:')
        if [ "$warn" -gt 0 ]; then
            echo "ok ($warn Warnungen)"
        else
            echo ok
        fi
    else
        echo FEHLER
        printf '%s\n' "$out" | tail -5
        failed=1
    fi
done

if [ "$CLEAN_ONLY" = 1 ]; then
    echo "aufgeraeumt"
    exit 0
fi

if [ "$failed" = 0 ]; then
    echo "alle Programme gebaut"
    exit 0
fi
echo "mindestens ein Programm ist fehlgeschlagen" >&2
exit 1
