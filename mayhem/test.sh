#!/usr/bin/env bash
#
# mayhem/test.sh — known-answer tests for smenu (upstream's own tests/ need ptyrec + hlvt, which
# are not packaged). Each case runs the normally-built smenu (mayhem/out/smenu_pty, no sanitizers)
# on a pseudo-terminal with fixed words, options and keystrokes, and compares the word smenu
# prints on stdout with the expected selection. A neutered smenu prints nothing and fails all.
set -uo pipefail
[ -n "${SOURCE_DATE_EPOCH:-}" ] || unset SOURCE_DATE_EPOCH
: "${SRC:=$(cd "$(dirname "$0")/.." && pwd)}"
cd "$SRC"

emit_ctrf() {
  local tool="$1" passed="$2" failed="$3" skipped="${4:-0}" pending="${5:-0}" other="${6:-0}"
  local tests=$(( passed + failed + skipped + pending + other ))
  cat > "${CTRF_REPORT:-$SRC/ctrf-report.json}" <<JSON
{
  "results": {
    "tool": { "name": "$tool" },
    "summary": {
      "tests": $tests,
      "passed": $passed,
      "failed": $failed,
      "pending": $pending,
      "skipped": $skipped,
      "other": $other
    }
  }
}
JSON
  printf 'CTRF {"results":{"tool":{"name":"%s"},"summary":{"tests":%d,"passed":%d,"failed":%d,"pending":%d,"skipped":%d,"other":%d}}}\n' \
    "$tool" "$tests" "$passed" "$failed" "$pending" "$skipped" "$other"
  [ "$failed" -eq 0 ]
}

BIN="$SRC/mayhem/out/smenu_pty"
[ -x "$BIN" ] || { echo "missing $BIN — run mayhem/build.sh" >&2; emit_ctrf smenu-kat 0 1; exit 1; }

T="$(mktemp -d "${TMPDIR:-/tmp}/smenu-test.XXXXXX")"
trap 'rm -rf "$T"' EXIT
printf 'one two three\nfour five six\n' > "$T/words"
printf 'caf\xc3\xa9 na\xc3\xafve\n' > "$T/utf8"
printf 'a\tb\tc\nd\te\tf\n' > "$T/tabs"

passed=0 failed=0
# check <name> <expected> <keys (printf format)> <smenu args...>
check() {
  local name="$1" want="$2" keys="$3"; shift 3
  local got
  printf "$keys" > "$T/keys"
  got="$(timeout 20 "$BIN" exec "$T/keys" "$@" 2>"$T/err")"
  if [ "$got" = "$want" ]; then
    passed=$((passed + 1)); echo "PASS $name"
  else
    failed=$((failed + 1)); echo "FAIL $name: want [$want] got [$got] $(head -c 300 "$T/err")"
  fi
}

check default_first       one   '\r'                       "$T/words"
check move_right          three '\033[C\033[C\r'           "$T/words"
check column_down         four  '\033[B\r'                 -c "$T/words"
check column_down_right   five  '\033[B\033[C\r'           -c "$T/words"
check substitution        0ne   '\r'                       -S '/o/0/g' "$T/words"
check include_regex       four  '\r'                       -i '^f' "$T/words"
check exclude_regex       two   '\r'                       -e '^o' "$T/words"
check utf8_subst          cafe  '\r'                       -S '/é/e/' "$T/utf8"
check utf8_second         naïve '\033[C\r'                 "$T/utf8"
check tab_mode            e     '\033[B\033[C\r'           -t 3 "$T/tabs"
check line_mode           four '\033[B\r'       -l "$T/words"

emit_ctrf smenu-kat "$passed" "$failed"
