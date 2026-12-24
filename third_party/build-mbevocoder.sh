#!/bin/sh
# build-mbevocoder.sh - statische Vocoder-Bibliothek bauen (einmalig)
set -e
cd "$(dirname "$0")/mbevocoder"
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
      -DMBEVOCODER_BUILD_TESTS=OFF -DMBEVOCODER_BUILD_TOOLS=OFF >/dev/null
cmake --build build -j"$(nproc)" >/dev/null
echo "libmbevocoder.a gebaut: $(ls -la build/libmbevocoder.a | awk '{print $5}') Bytes"
