# out-of-bounds read before the argument in ctxopt's `{`/`}` splitting (`smenu '{{{'`)

Reproduce: `mayhem/out/smenu_pty_afl argv crash.argv` — equivalent to `smenu '{{{' <words>`.

**Cause.** `ctxopt.c` (around line 3450-3475) splits leading and trailing `{`/`}` off each argument.
For an argument made only of braces the leading loop advances `start` to `len`, then the trailing loop
decrements the unsigned `end` from `len-1` down past 0 — `end > start` is false, so the escape check
never stops it — and `str[end]` is evaluated with `end == SIZE_MAX`, i.e. one byte before the string
(UBSan: pointer-overflow at `ctxopt.c:3467`; without UBSan a heap read before the buffer).

**Impact.** Out-of-bounds read / possible crash on a crafted command-line argument.

**Fix (one line).** Stop the trailing loop when `end < start` (or `end == 0`), e.g.
`while (end >= start && end != (size_t)-1 && (str[end] == '{' || str[end] == '}'))`.
