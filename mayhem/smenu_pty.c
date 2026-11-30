/*
 * mayhem/smenu_pty.c — run smenu's real main() on a pseudo-terminal.
 *
 * smenu refuses to run without a controlling terminal (it freopen()s /dev/tty
 * before parsing anything), so this wrapper gives the process a fresh pty as
 * its controlling terminal, points HOME/PWD at a private scratch directory,
 * builds the command line for the selected input surface, and calls smenu's
 * main (compiled from smenu.c with -Dmain=smenu_main).
 *
 * A pump thread drains everything smenu draws on the terminal (so output never
 * blocks) and types keystrokes: first the "initial" keys of the mode, then —
 * only whenever the terminal's input queue is empty — a rotating trailer of
 * Enter / ESC / q, the keys smenu uses to select or quit. That ends the
 * interactive session the way a user would; there is no timer or watchdog:
 * an input that keeps smenu from ever finishing is a hang, which Mayhem's
 * per-exec timeout reports.
 *
 * Usage: smenu_pty <mode> <input-file>
 *   words   the file is the word stream             smenu FILE
 *   argv    the file is a command line (NUL/LF separated args) + fixed words
 *   ini     the file is $HOME/.smenu                smenu WORDS
 *   keys    byte 0 picks an option set, the rest is typed on the terminal
 *   layout  byte 0 picks a column/line/tab option set, the rest is the words
 *   subst   byte 0 picks a substitution/selector option, the first line is
 *           its expression, the rest is the words
 *   exec    test driver: smenu_pty exec KEYSFILE [smenu args...]
 *           (KEYSFILE's bytes are typed first; '-' types nothing)
 *
 * Everything the run writes lives in a mkdtemp() dir under $TMPDIR (default
 * /tmp) and is removed at exit, so each input's result depends only on it.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <limits.h>
#include <pthread.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

int smenu_main(int argc, char *argv[]);

static int            master_fd = -1, slave_fd = -1;
static unsigned char *init_keys;
static size_t         init_len;
static char           scratch[4096];

static const char *WORDS =
  "alpha beta gamma delta epsilon zeta eta theta iota kappa\n"
  "lambda mu nu xi omicron pi rho sigma tau upsilon\n"
  "phi chi psi omega \"two words\" caf\xc3\xa9 na\xc3\xafve \xe2\x82\xac 12 345\n";

static void
die(const char *msg)
{
  perror(msg);
  exit(2);
}

static unsigned char *
slurp(const char *path, size_t *len)
{
  FILE          *f = fopen(path, "rb");
  unsigned char *buf = NULL;
  size_t         cap = 0, n = 0, r;

  if (f == NULL)
    die(path);
  do
  {
    if (n == cap)
    {
      cap = cap ? cap * 2 : 4096;
      buf = realloc(buf, cap + 1);
      if (buf == NULL)
        die("realloc");
    }
    r = fread(buf + n, 1, cap - n, f);
    n += r;
  } while (r > 0);
  fclose(f);
  buf[n] = '\0';
  *len   = n;
  return buf;
}

static char *
put_file(const char *name, const void *data, size_t len)
{
  char *path;
  FILE *f;

  if (asprintf(&path, "%s/%s", scratch, name) < 0)
    die("asprintf");
  f = fopen(path, "wb");
  if (f == NULL)
    die(path);
  if (len && fwrite(data, 1, len, f) != len)
    die("fwrite");
  fclose(f);
  return path;
}

static void
cleanup(void)
{
  static const char *names[] = { "home/.smenu", "words", "home", "cwd", "" };
  char               path[4200];
  size_t             i;

  for (i = 0; i < sizeof(names) / sizeof(*names); i++)
  {
    snprintf(path, sizeof(path), "%s/%s", scratch, names[i]);
    if (remove(path) != 0 && errno != ENOENT)
      continue;
  }
}

/* A minimal terminal model: enough to answer smenu's cursor position */
/* requests (ESC [ 6 n) the way a 24x80 terminal would.                */
static int  t_row = 1, t_col = 1, t_srow = 1, t_scol = 1;
static int  t_state; /* 0 text, 1 after ESC, 2 in CSI */
static char t_par[32];
static int  t_plen;
static int  answered; /* cursor requests answered so far */

static void
term_reply(void)
{
  char   rep[32];
  int    n = snprintf(rep, sizeof(rep), "\x1b[%d;%dR", t_row, t_col);
  size_t off = 0;

  while (off < (size_t)n)
  {
    ssize_t r = write(master_fd, rep + off, (size_t)n - off);
    if (r > 0)
      off += (size_t)r;
    else if (r < 0 && errno != EAGAIN && errno != EINTR)
      return;
  }
  answered++;
}

static int
clamp(int v, int lo, int hi)
{
  return v < lo ? lo : v > hi ? hi : v;
}

static void
term_feed(const unsigned char *b, size_t n)
{
  size_t i;

  for (i = 0; i < n; i++)
  {
    unsigned char c = b[i];

    if (t_state == 1)
    {
      t_state = 0;
      if (c == '[')
      {
        t_state = 2;
        t_plen  = 0;
      }
      else if (c == '7')
      {
        t_srow = t_row;
        t_scol = t_col;
      }
      else if (c == '8')
      {
        t_row = t_srow;
        t_col = t_scol;
      }
      continue;
    }
    if (t_state == 2)
    {
      if (c >= 0x40 && c <= 0x7e)
      {
        int a = 0, b2 = 0;

        t_par[t_plen] = '\0';
        sscanf(t_par, "%d;%d", &a, &b2);
        t_state = 0;
        switch (c)
        {
          case 'n':
            if (a == 6)
              term_reply();
            break;
          case 'A': t_row = clamp(t_row - (a ? a : 1), 1, 24); break;
          case 'B': t_row = clamp(t_row + (a ? a : 1), 1, 24); break;
          case 'C': t_col = clamp(t_col + (a ? a : 1), 1, 80); break;
          case 'D': t_col = clamp(t_col - (a ? a : 1), 1, 80); break;
          case 'G': t_col = clamp(a ? a : 1, 1, 80); break;
          case 'H':
          case 'f':
            t_row = clamp(a ? a : 1, 1, 24);
            t_col = clamp(b2 ? b2 : 1, 1, 80);
            break;
          case 's': t_srow = t_row; t_scol = t_col; break;
          case 'u': t_row = t_srow; t_col = t_scol; break;
        }
      }
      else if (t_plen < (int)sizeof(t_par) - 1)
        t_par[t_plen++] = (char)c;
      continue;
    }
    if (c == 0x1b)
      t_state = 1;
    else if (c == '\n')
      t_row = clamp(t_row + 1, 1, 24);
    else if (c == '\r')
      t_col = 1;
    else if (c == '\b')
      t_col = clamp(t_col - 1, 1, 80);
    else if (c >= 0x20 && (c & 0xc0) != 0x80)
      t_col = clamp(t_col + 1, 1, 80);
  }
}

/* Length of the next "key" to type: an ESC sequence (up to the next ESC, */
/* 16 bytes max), a UTF-8 sequence, or a single byte.                     */
static size_t
next_key_len(const unsigned char *k, size_t n)
{
  size_t l = 1;

  if (k[0] == 0x1b)
    while (l < n && l < 16 && k[l] != 0x1b)
      l++;
  else if (k[0] >= 0xc0)
    while (l < n && l < 4 && (k[l] & 0xc0) == 0x80)
      l++;
  return l;
}

/* Drain smenu's terminal output, answer its cursor requests, and type */
/* one key at a time once smenu has drawn and the input queue is idle. */
static void *
pump(void *arg)
{
  static const unsigned char trailer[] = { '\r', 0x1b, 'q' };
  unsigned char              buf[4096];
  size_t                     sent = 0, t = 0, kl;
  int                        queued, idle = 0;
  ssize_t                    r;
  struct pollfd              p;

  (void)arg;
  p.fd     = master_fd;
  p.events = POLLIN;
  for (;;)
  {
    if (poll(&p, 1, 1) > 0 && (p.revents & POLLIN))
    {
      r = read(master_fd, buf, sizeof(buf));
      if (r > 0)
        term_feed(buf, (size_t)r);
      else if (r < 0 && errno != EAGAIN && errno != EINTR)
        return NULL;
      idle = 0;
      continue;
    }
    /* Type only after smenu has started its terminal session and   */
    /* has been quiet for a few ms with nothing left unread, so keys */
    /* never interleave with an answer to a cursor request.          */
    if (answered == 0 || ++idle < 5)
      continue;
    if (ioctl(slave_fd, FIONREAD, &queued) != 0 || queued != 0)
      continue;
    idle = 0;
    if (sent < init_len)
    {
      kl = next_key_len(init_keys + sent, init_len - sent);
      r  = write(master_fd, init_keys + sent, kl);
      if (r > 0)
        sent += (size_t)r;
      continue;
    }
    if (write(master_fd, &trailer[t], 1) == 1)
      t = (t + 1) % sizeof(trailer);
  }
  return NULL;
}

/* Make a fresh pty our controlling terminal. */
static void
setup_tty(void)
{
  struct winsize ws = { .ws_row = 24, .ws_col = 80 };
  struct termios tio;
  char           name[256];
  int            fd;

  if (openpty(&master_fd, &slave_fd, name, NULL, &ws) != 0)
    die("openpty");
  if (setsid() < 0)
    die("setsid");
  if (ioctl(slave_fd, TIOCSCTTY, 0) != 0)
    die("TIOCSCTTY");
  /* Raw mode from the start so keys typed before smenu switches the */
  /* terminal itself are delivered byte for byte (no CR->NL, no ^C). */
  if (tcgetattr(slave_fd, &tio) == 0)
  {
    cfmakeraw(&tio);
    tcsetattr(slave_fd, TCSANOW, &tio);
  }
  fcntl(master_fd, F_SETFL, fcntl(master_fd, F_GETFL) | O_NONBLOCK);
  fcntl(master_fd, F_SETFD, FD_CLOEXEC);
  fd = open("/dev/null", O_RDONLY);
  if (fd >= 0 && fd != 0)
  {
    dup2(fd, 0);
    close(fd);
  }
}

/* If we lead a process group setsid() fails: run in a child and mirror its */
/* fate (exit status or terminating signal).                                */
static void
ensure_not_group_leader(void)
{
  pid_t pid;
  int   st;

  if (getpgrp() != getpid())
    return;
  pid = fork();
  if (pid < 0)
    die("fork");
  if (pid == 0)
    return;
  while (waitpid(pid, &st, 0) < 0)
    if (errno != EINTR)
      die("waitpid");
  if (WIFSIGNALED(st))
  {
    signal(WTERMSIG(st), SIG_DFL);
    raise(WTERMSIG(st));
  }
  _exit(WIFEXITED(st) ? WEXITSTATUS(st) : 1);
}

int
main(int argc, char *argv[])
{
  const char    *tmp = getenv("TMPDIR");
  const char    *mode;
  unsigned char *in   = NULL;
  size_t         len  = 0;
  char         **av;
  int            ac   = 0, i;
  pthread_t      th;
  char           home[4200], cwd[4200];
  static char    abs_in[PATH_MAX];

  static const char *const keys_opts[][4] = {
    { NULL }, { "-T", NULL }, { "-N", NULL }, { "-c", NULL },
    { "-t", "3", NULL }, { "-P", NULL }, { "-d", NULL }, { "-n", "3", NULL },
  };
  static const char *const layout_opts[][4] = {
    { "-c", NULL },       { "-c", "-w", NULL },  { "-l", NULL },
    { "-t", NULL },       { "-t", "3", "-w" },   { "-c", "-g", "|" },
    { "-c", "-W", ":" },  { "-t", "4", "-n", },  { "-l", "-g", NULL },
    { "-c", "-n", "2" },  { "-w", "-n", "5" },   { "-c", "-b", NULL },
  };
  static const char *const subst_opts[][3] = {
    { "-S" }, { "-I" }, { "-E" }, { "-c", "-C" },
    { "-c", "-R" }, { "-c", "-A" }, { "-c", "-Z" }, { "-i" },
    { "-e" }, { "-ES" }, { "-1" }, { "-a" },
    { "-c", "-al" }, { "-m" }, { "-lim" }, { "-W" },
    { "-c", "-L" }, { "-D" }, { "-F" }, { "-x" },
  };

  if (argc < 3)
  {
    fprintf(stderr, "usage: %s words|argv|ini|keys|layout|subst FILE\n"
                    "       %s exec KEYSFILE [smenu args...]\n",
            argv[0], argv[0]);
    return 2;
  }
  mode = argv[1];

  snprintf(scratch, sizeof(scratch), "%s/smenu_pty.XXXXXX",
           tmp && *tmp ? tmp : "/tmp");
  if (mkdtemp(scratch) == NULL)
    die("mkdtemp");
  atexit(cleanup);
  snprintf(home, sizeof(home), "%s/home", scratch);
  snprintf(cwd, sizeof(cwd), "%s/cwd", scratch);
  if (mkdir(home, 0700) != 0 || mkdir(cwd, 0700) != 0)
    die("mkdir");
  setenv("HOME", home, 1);
  setenv("PWD", cwd, 1);
  setenv("TERM", "xterm", 1);
  setenv("LC_ALL", "C.UTF-8", 1);
  unsetenv("NO_COLOR");
  unsetenv("COLORTERM");

  av      = calloc(argc + 4096, sizeof(*av));
  av[ac++] = "smenu"; /* the ini file name is derived from argv[0] */

  if (strcmp(mode, "exec") == 0)
  {
    if (strcmp(argv[2], "-") != 0)
      init_keys = slurp(argv[2], &init_len);
    for (i = 3; i < argc; i++)
      av[ac++] = argv[i];
  }
  else
  {
    in        = slurp(argv[2], &len);
    if (realpath(argv[2], abs_in) == NULL)
      die(argv[2]);
    init_keys = (unsigned char *)"\r";
    init_len  = 1;

    if (strcmp(mode, "words") == 0)
      av[ac++] = abs_in;
    else if (strcmp(mode, "argv") == 0)
    {
      size_t s = 0, k;

      for (k = 0; k <= len && ac < 64; k++)
        if (k == len || in[k] == '\0' || in[k] == '\n')
        {
          if (k == len && k == s)
            break;
          in[k]    = '\0';
          av[ac++] = (char *)in + s;
          s        = k + 1;
        }
      av[ac++] = put_file("words", WORDS, strlen(WORDS));
    }
    else if (strcmp(mode, "ini") == 0)
    {
      put_file("home/.smenu", in, len);
      av[ac++] = put_file("words", WORDS, strlen(WORDS));
    }
    else if (strcmp(mode, "keys") == 0)
    {
      size_t n = sizeof(keys_opts) / sizeof(*keys_opts);
      int    j;

      if (len)
        for (j = 0; j < 4 && keys_opts[in[0] % n][j]; j++)
          av[ac++] = (char *)keys_opts[in[0] % n][j];
      init_keys = len ? in + 1 : in;
      init_len  = len ? len - 1 : 0;
      av[ac++]  = put_file("words", WORDS, strlen(WORDS));
    }
    else if (strcmp(mode, "layout") == 0)
    {
      size_t n = sizeof(layout_opts) / sizeof(*layout_opts);
      int    j;

      if (len)
        for (j = 0; j < 4 && layout_opts[in[0] % n][j]; j++)
          av[ac++] = (char *)layout_opts[in[0] % n][j];
      av[ac++] = put_file("words", len ? in + 1 : in, len ? len - 1 : 0);
    }
    else if (strcmp(mode, "subst") == 0)
    {
      size_t         n = sizeof(subst_opts) / sizeof(*subst_opts);
      unsigned char *nl, *body = len ? in + 1 : in;
      size_t         blen = len ? len - 1 : 0;
      int            j;

      nl = memchr(body, '\n', blen);
      if (len)
        for (j = 0; j < 3 && subst_opts[in[0] % n][j]; j++)
          av[ac++] = (char *)subst_opts[in[0] % n][j];
      if (nl)
      {
        *nl      = '\0';
        av[ac++] = (char *)body;
        av[ac++] = put_file("words", nl + 1, blen - (size_t)(nl + 1 - body));
      }
      else
      {
        av[ac++] = (char *)body; /* NUL-terminated by slurp */
        av[ac++] = put_file("words", "", 0);
      }
    }
    else
    {
      fprintf(stderr, "unknown mode %s\n", mode);
      return 2;
    }
  }
  av[ac] = NULL;

  if (chdir(cwd) != 0)
    die("chdir");
  ensure_not_group_leader();
  setup_tty();
  if (pthread_create(&th, NULL, pump, NULL) != 0)
    die("pthread_create");

  return smenu_main(ac, av);
}
