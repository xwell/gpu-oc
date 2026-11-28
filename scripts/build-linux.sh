#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
mkdir -p build
"${CC:-cc}" -std=c11 -m64 -Os -Wall -Wextra -Werror -Wl,-z,relro,-z,now \
    -s -o build/gpu-oc src/gpu-oc.c -ldl
