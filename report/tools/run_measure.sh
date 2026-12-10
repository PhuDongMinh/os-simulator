#!/bin/sh
# Measurement harness used by report section 3.2.4 (E1-E7).
# Builds tools/measure.c against an UNMODIFIED snapshot of the current
# working tree (uncommitted changes included, build outputs excluded) and
# runs it.  Usage (Linux/WSL, from the repository root):
#     sh report/tools/run_measure.sh
set -eu
ROOT=$(git rev-parse --show-toplevel)
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(mktemp -d /tmp/ossim-src.XXXXXX)
B=$(mktemp -d /tmp/ossim-measure.XXXXXX)
trap 'rm -rf "$SRC" "$B"' EXIT HUP INT TERM
(cd "$ROOT" && tar --exclude=./obj --exclude=./.git --exclude=./report \
     --exclude=./os --exclude=./rtl_trace.vcd -cf - .) | tar -xf - -C "$SRC"
# src/syscalltbl.lst is generated from src/syscall.tbl (as the Makefile does)
sh "$SRC/src/syscalltbl.sh" "$SRC/src/syscall.tbl" "$SRC/src/syscalltbl.lst"
flags="-std=gnu11 -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer"
inc="-iquote $SRC/include -iquote $SRC/src"
objs="libmem mm64 mm-memphy mm-vm mm syscall sys_mem sys_listsyscall libstd"
[ -f "$SRC/src/sys_xxxhandler.c" ] && objs="$objs sys_xxxhandler"
for f in $objs; do
  gcc $flags $inc -pthread -c "$SRC/src/$f.c" -o "$B/$f.o" 2>/dev/null
done
gcc $flags $inc -Wall -pthread -c "$HERE/measure.c" -o "$B/measure.o"
gcc $flags -pthread "$B"/*.o \
  -Wl,--wrap=pthread_mutex_lock -Wl,--wrap=MEMPHY_read -Wl,--wrap=MEMPHY_write \
  -o "$B/measure"
"$B/measure"
