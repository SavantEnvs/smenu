# heap-buffer-overflow in `da_options_action` (`-D l`)

Reproduce: `mayhem/out/smenu_pty_afl argv crash.argv` — equivalent to `smenu -U -D p:a l <words>`.

**Cause.** `-D`/`-data` sub-options are parsed as `<letter>:<value>`; `da_options_action`
(`smenu.c`, `case 'l':` and the other one-letter cases) does `xstrdup(value + 2)` without checking that
the value is at least two characters long. The ctxopt pre-validation lets a bare `l` through, so
`value + 2` points one byte past the terminating NUL and `strlen` reads out of bounds (ASan:
heap-buffer-overflow in `strlen` ← `xstrdup` ← `da_options_action`; a variant goes through `strprefix`).

**Impact.** Out-of-bounds heap read driven by the command line (or anything that builds smenu's
argv from untrusted data).

**Fix (one line).** Reject a sub-option whose value is shorter than `x:` before using `value + 2`
(e.g. `if (value[0] == '\0' || value[1] != ':') { usage error }`).
