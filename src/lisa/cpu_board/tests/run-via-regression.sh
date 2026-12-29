#!/bin/sh
set -eu

cd "$(dirname "$0")/../../../.."
build_dir=$(mktemp -d "${TMPDIR:-/tmp}/lisaem-via.XXXXXX")
trap 'rm -rf "$build_dir"' EXIT

case "$(uname -s)" in
    Darwin) dead_strip=-Wl,-dead_strip ;;
    *)      dead_strip=-Wl,--gc-sections ;;
esac

# The desktop build generates this header. The tests only need a version string.
printf '#define VERSION "via-test"\n' > "$build_dir/built_by.h"

"${CC:-cc}" -O2 -ffunction-sections -fdata-sections \
    -I"$build_dir" -Isrc -Isrc/include \
    -Isrc/lib/libGenerator/include -Isrc/lib/libdc42/include \
    src/lisa/cpu_board/tests/via-regression.c \
    src/lisa/cpu_board/irq.c src/lisa/io_board/via6522.c \
    src/lisa/motherboard/vars.c \
    "$dead_strip" -o "$build_dir/via-regression"
"$build_dir/via-regression"
