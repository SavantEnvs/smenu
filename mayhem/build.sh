#!/usr/bin/env bash
#
# mayhem/build.sh — build smenu's fuzz target and the functional-test driver.
#
# smenu is one interactive binary (no library); every input surface (word stream, command line,
# ~/.smenu ini file, keystrokes) is reached through its real main(). mayhem/smenu_pty.c gives
# main() a pseudo-terminal and builds the command line for each surface; smenu.c is compiled with
# -Dmain=smenu_main so the wrapper can call it.
#
#   mayhem/out/smenu_pty_afl  AFL-instrumented, ASan+UBSan (halting), DWARF 3 — the Mayhem target
#                             (afl: true file-input target; an AFL target is its own reproducer)
#   mayhem/out/smenu_pty      normal flags, no sanitizers — the oracle mayhem/test.sh drives
#
# Air-gapped and re-runnable: only ./configure (out of tree, in mayhem/build-cfg) to get config.h,
# then plain compiles; all trees are under mayhem/ and gitignored by mayhem/.gitignore.
set -euo pipefail
[ -n "${SOURCE_DATE_EPOCH:-}" ] || unset SOURCE_DATE_EPOCH

: "${SANITIZER_FLAGS=-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer}"
: "${DEBUG_FLAGS:=-g -gdwarf-3}"
: "${CC:=clang}"
: "${AFL_CC:=afl-clang-fast}"
: "${MAYHEM_JOBS:=$(nproc)}"
: "${COVERAGE_FLAGS=}"
: "${SRC:=$(cd "$(dirname "$0")/.." && pwd)}"
export AFL_QUIET=1

cd "$SRC"
M="$SRC/mayhem"
SOURCES="smenu.c ctxopt.c fgetc.c index.c ini.c list.c safe.c usage.c utf8.c utils.c xmalloc.c"
LIBS="-ltinfo -lutil -lpthread -lm"

# 1) config.h from upstream's configure (out of tree; the generated files stay in build-cfg).
mkdir -p "$M/build-cfg" "$M/build-fuzz" "$M/build-test" "$M/out"
( cd "$M/build-cfg" && CFLAGS="-O2" "$SRC/configure" --quiet CC="$CC" >/dev/null )
test -f "$M/build-cfg/config.h"

# compile_all <cc> <objdir> <flags...> — every upstream source + the wrapper + the LSan hook.
compile_all() {
  local cc="$1" dir="$2"; shift 2
  local f pids=()
  for f in $SOURCES; do
    local extra=""
    [ "$f" = smenu.c ] && extra="-Dmain=smenu_main"
    "$cc" "$@" $extra -DHAVE_CONFIG_H -I"$M/build-cfg" -I"$SRC" -c "$SRC/$f" -o "$dir/${f%.c}.o" &
    pids+=($!)
    if [ "${#pids[@]}" -ge "$MAYHEM_JOBS" ]; then wait "${pids[0]}"; pids=("${pids[@]:1}"); fi
  done
  "$cc" "$@" -c "$M/smenu_pty.c" -o "$dir/smenu_pty.o" &
  pids+=($!)
  for p in "${pids[@]}"; do wait "$p"; done
}

# 2) Fuzz target: the whole project instrumented (AFL edges + ASan/UBSan) with DWARF 3.
FUZZ_FLAGS="$SANITIZER_FLAGS $DEBUG_FLAGS -O1"
compile_all "$AFL_CC" "$M/build-fuzz" $FUZZ_FLAGS
"$AFL_CC" $FUZZ_FLAGS -c "$M/lsan_off.c" -o "$M/build-fuzz/lsan_off.o"
"$AFL_CC" $FUZZ_FLAGS "$M"/build-fuzz/*.o $LIBS -o "$M/out/smenu_pty_afl"

# 3) Oracle build: project's normal flags, no sanitizers, no fuzz instrumentation.
compile_all "$CC" "$M/build-test" -O2 $COVERAGE_FLAGS
"$CC" -O2 $COVERAGE_FLAGS "$M/build-test/smenu_pty.o" $(for f in $SOURCES; do echo "$M/build-test/${f%.c}.o"; done) \
  $LIBS -o "$M/out/smenu_pty"

echo "built: $M/out/smenu_pty_afl $M/out/smenu_pty"
