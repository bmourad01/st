/* See LICENSE for license details.
 *
 * C implementations of the rxvt-unicode perl extensions used by the
 * urxvt configuration this st is modelled after:
 *
 *   overlays              (urxvt::overlay)
 *   selection             (smart double click selection)
 *   matcher               (underline URLs, launch them on click)
 *   searchable-scrollback (M-s)
 *   keyboard-select       (vi-like selection, M-Escape)
 *   confirm-paste         (confirm pastes with control characters)
 *   readline              (shift-click moves the readline cursor)
 *
 * This file is included by st.c and has access to its internals.
 */

#include <regex.h>
#include <wctype.h>

#define NOCH 0xFFFF /* $urxvt::NOCHAR */
#define ISWORD(u) ((u) != NOCH && ((u) == '_' || iswalnum(u)))
#define ISSPACE(u) ((u) != NOCH && iswspace(u))

/* ------------------------------------------------------------------ */
/* logical lines ($term->line)                                          */
/* ------------------------------------------------------------------ */

typedef struct {
  int beg, end; /* first and last row */
  int len;      /* length in cells */
} LLine;

static Rune *lltbuf;
static int lltsiz;

static int
validrow(int row) {
  return BETWEEN(row, -term.histn, term.row - 1);
}

static LLine
llget(int row) {
  LLine ll;

  ll.beg = ll.end = row;
  while (validrow(ll.beg - 1) && tlinewrapped(ll.beg - 1))
    --ll.beg;
  while (tlinewrapped(ll.end) && ll.end < term.row - 1)
    ++ll.end;
  ll.len = (ll.end - ll.beg) * term.col + tlinelen(ll.end);
  return ll;
}

/* the text of a logical line, one Rune per cell, NOCH for padding */
static Rune *
lltext(LLine *ll) {
  int row, x, i = 0;
  Line l;

  if (ll->len + 1 > lltsiz) {
    lltsiz = ll->len + 1;
    lltbuf = xrealloc(lltbuf, lltsiz * sizeof(Rune));
  }
  for (row = ll->beg; row <= ll->end && i < ll->len; row++) {
    if (!validrow(row))
      break;
    l = TLINE(row);
    for (x = 0; x < term.col && i < ll->len; x++)
      lltbuf[i++] = NOCHAR(l[x]) ? NOCH : l[x].u;
  }
  while (i < ll->len)
    lltbuf[i++] = ' ';
  lltbuf[i] = 0;
  return lltbuf;
}

static int
lloffset(LLine *ll, int row, int col) {
  return (row - ll->beg) * term.col + col;
}

static void
llcoord(LLine *ll, int ofs, int *row, int *col) {
  /* perl "use integer" semantics: truncating division */
  *row = ofs / term.col + ll->beg;
  *col = ofs % term.col;
}

/* ------------------------------------------------------------------ */
/* misc helpers                                                         */
/* ------------------------------------------------------------------ */

static int
viewstart(void) {
  return -term.scr;
}

/* $term->view_start ($newval): returns the old value */
static int
setviewstart(int vs) {
  int old = -term.scr;

  LIMIT(vs, -term.histn, 0);
  kscrollto(-vs);
  return old;
}

static void
extbell(void) {
  xbell();
}

/* exec_async: run a program without waiting for it */
static void
execasync(char *const argv[]) {
  pid_t p;

  switch ((p = fork())) {
  case -1:
    perror("fork");
    return;
  case 0:
    setsid();
    if (fork() != 0)
      _exit(0);
    signal(SIGCHLD, SIG_DFL);
    close(cmdfd);
    execvp(argv[0], argv);
    _exit(255);
  default:
    while (waitpid(p, NULL, 0) < 0 && errno == EINTR)
      ;
  }
}

static int
utf8width(const char *s) {
  Rune u;
  size_t n, len = strlen(s);
  int w = 0, cw;

  while (len > 0 && (n = utf8decode(s, &u, len)) > 0) {
    cw = wcwidth(u);
    w += cw > 0 ? cw : 1;
    s += n;
    len -= n;
  }
  return w;
}

/* ------------------------------------------------------------------ */
/* overlays                                                             */
/* ------------------------------------------------------------------ */

enum {
  OV_SELECT,  /* keyboard-select status */
  OV_SEARCH,  /* searchable-scrollback prompt */
  OV_MANPAGE, /* searchable-scrollback hint */
  OV_PASTE,   /* confirm-paste */
  OV_FONT,    /* resize-font:show */
  NOVERLAYS
};

typedef struct {
  int active;
  int x, y, w, h;
  int border;
  int order;
  Glyph *g;
} Overlay;

static Overlay ov[NOVERLAYS];
static int ovorder;

static void
ovdel(int id) {
  if (!ov[id].active)
    return;
  free(ov[id].g);
  ov[id].g = NULL;
  ov[id].active = 0;
  tfulldirt();
}

/* $term->overlay ($x, $y, $width, $height, OVERLAY_RSTYLE, $border) */
static void
ovnew(int id, int x, int y, int w, int h, int border) {
  int i, j;
  Glyph g = {.u = ' ', .mode = ATTR_SET, .fg = overlayfg, .bg = overlaybg};
  Rune t0, t1, t2;

  ovdel(id);
  w = MAX(w, 0);
  h = MAX(h, 0);
  if (border) {
    w += 2;
    h += 2;
  }
  ov[id].active = 1;
  ov[id].x = x;
  ov[id].y = y;
  ov[id].w = w;
  ov[id].h = h;
  ov[id].border = border;
  ov[id].order = ++ovorder;
  ov[id].g = xmalloc(MAX(w * h, 1) * sizeof(Glyph));

  for (j = 0; j < h; j++) {
    if (!border) {
      t0 = t1 = t2 = ' ';
    } else if (j == 0) {
      t0 = 0x2554, t1 = 0x2550, t2 = 0x2557;
    } else if (j < h - 1) {
      t0 = 0x2551, t1 = 0x0020, t2 = 0x2551;
    } else {
      t0 = 0x255a, t1 = 0x2550, t2 = 0x255d;
    }
    for (i = 0; i < w; i++) {
      ov[id].g[j * w + i] = g;
      ov[id].g[j * w + i].u = i == 0 ? t0 : i == w - 1 ? t2 : t1;
    }
  }
  tfulldirt();
}

/* $overlay->set ($x, $y, $text) */
static void
ovset(int id, int x, int y, const char *s) {
  Rune u;
  size_t n, len = strlen(s);
  int cw;
  Glyph *g;

  if (!ov[id].active)
    return;
  x += ov[id].border;
  y += ov[id].border;
  if (y < 0 || y >= ov[id].h)
    return;
  while (len > 0 && (n = utf8decode(s, &u, len)) > 0) {
    s += n;
    len -= n;
    cw = wcwidth(u);
    if (cw < 1)
      cw = 1;
    if (x >= 0 && x < ov[id].w) {
      g = &ov[id].g[y * ov[id].w + x];
      g->u = u;
      g->mode = ATTR_SET | (cw == 2 && x + 1 < ov[id].w ? ATTR_WIDE : 0);
      if (cw == 2 && x + 1 < ov[id].w) {
        g[1].u = 0;
        g[1].mode = ATTR_WDUMMY;
      }
    }
    x += cw;
  }
  tfulldirt();
}

static void
ovgeom(Overlay *o, int *ox, int *oy, int *ow, int *oh) {
  int mx = ((o->x % term.col) + term.col) % term.col;
  int my = ((o->y % term.row) + term.row) % term.row;

  *ox = MAX(0, MIN(mx, term.col - o->w));
  *oy = MAX(0, MIN(my, term.row - o->h));
  *ow = MIN(o->w, term.col - *ox);
  *oh = MIN(o->h, term.row - *oy);
}

/* paint the overlays covering view row y into line l */
static void
ovdraw(Line l, int y) {
  int i, k, ox, oy, ow, oh, x, best;
  int done[NOVERLAYS] = {0};

  /* draw in creation order, the newest overlay is on top */
  for (k = 0; k < NOVERLAYS; k++) {
    best = -1;
    for (i = 0; i < NOVERLAYS; i++) {
      if (!ov[i].active || done[i])
        continue;
      if (best < 0 || ov[i].order < ov[best].order)
        best = i;
    }
    if (best < 0)
      break;
    done[best] = 1;
    ovgeom(&ov[best], &ox, &oy, &ow, &oh);
    if (y < oy || y >= oy + oh)
      continue;
    for (x = 0; x < ow; x++)
      l[ox + x] = ov[best].g[(y - oy) * ov[best].w + x];
    /* don't leave half a wide character at the edges */
    if (ox > 0 && (l[ox - 1].mode & ATTR_WIDE)) {
      l[ox - 1].u = ' ';
      l[ox - 1].mode &= ~ATTR_WIDE;
    }
    if (ox + ow < term.col && (l[ox + ow].mode & ATTR_WDUMMY)) {
      l[ox + ow].u = ' ';
      l[ox + ow].mode &= ~ATTR_WDUMMY;
    }
  }
}

static int
ovcovers(int x, int y) {
  int i, ox, oy, ow, oh;

  for (i = 0; i < NOVERLAYS; i++) {
    if (!ov[i].active)
      continue;
    ovgeom(&ov[i], &ox, &oy, &ow, &oh);
    if (BETWEEN(x, ox, ox + ow - 1) && BETWEEN(y, oy, oy + oh - 1))
      return 1;
  }
  return 0;
}

/* ------------------------------------------------------------------ */
/* highlighted spans (scr_xor_span)                                     */
/* ------------------------------------------------------------------ */

typedef struct {
  int brow, bcol, erow, ecol;
  ushort mode; /* attributes to toggle */
} Span;

static void
xorspan(Line l, int row, const Span *s) {
  int x, x1, x2;

  if (row < s->brow || row > s->erow)
    return;
  x1 = row == s->brow ? s->bcol : 0;
  x2 = row == s->erow ? s->ecol : term.col;
  LIMIT(x1, 0, term.col);
  LIMIT(x2, 0, term.col);
  for (x = x1; x < x2; x++)
    l[x].mode ^= s->mode;
}

/* ------------------------------------------------------------------ */
/* matcher                                                              */
/* ------------------------------------------------------------------ */

/* [\w\-\@;\/?:&=%\$.+!*\x27,~#] */
static int
urlbody(Rune u) {
  return ISWORD(u) || (u < 128 && u && strchr("-@;/?:&=%$.+!*',~#", u));
}

/* [\w\-\@;\/?:&=%\$+*~] */
static int
urlend(Rune u) {
  return ISWORD(u) || (u < 128 && u && strchr("-@;/?:&=%$+*~", u));
}

static int
urlprefix(const Rune *t, int len, int p) {
  static const char *pfx[] = {
    "https://", "http://", "ftp://", "news://", "mailto:", "file://",
  };
  int i, j, n;

  for (i = 0; i < LEN(pfx); i++) {
    n = strlen(pfx[i]);
    if (p + n > len)
      continue;
    for (j = 0; j < n && t[p + j] == (Rune)pfx[i][j]; j++)
      ;
    if (j == n)
      return n;
  }
  /* \bwww\. */
  if (p + 4 <= len && t[p] == 'w' && t[p + 1] == 'w' && t[p + 2] == 'w' &&
      t[p + 3] == '.' && (p == 0 || !ISWORD(t[p - 1])))
    return 4;
  return 0;
}

/* ( \( [body]* \) | [end] )+ at position p, returns end or p */
static int
urltail(const Rune *t, int len, int p) {
  int q;

  for (;;) {
    if (p < len && t[p] == '(') {
      for (q = p + 1; q < len && urlbody(t[q]); q++)
        ;
      if (q < len && t[q] == ')') {
        p = q + 1;
        continue;
      }
    }
    if (p < len && urlend(t[p])) {
      p++;
      continue;
    }
    return p;
  }
}

/* the matcher's default URL regex, leftmost match at or after from */
static int
urlfind(const Rune *t, int len, int from, int *mb, int *me) {
  int p, n, j, k, kk, e;

  for (p = from; p < len; p++) {
    if (!(n = urlprefix(t, len, p)))
      continue;
    j = p + n;
    for (k = j; k < len && urlbody(t[k]); k++)
      ;
    for (kk = k; kk >= j; kk--) {
      if ((e = urltail(t, len, kk)) > kk) {
        *mb = p;
        *me = e;
        return 1;
      }
    }
  }
  return 0;
}

/* underline all URLs in the logical line that view row y belongs to */
static void
matcherdecorate(Line l, int row) {
  LLine ll;
  Rune *t;
  int p, b, e, x, rb, cb, re, ce;

  if (!matcherenabled || !validrow(row))
    return;
  ll = llget(row);
  t = lltext(&ll);
  for (p = 0; urlfind(t, ll.len, p, &b, &e); p = e) {
    llcoord(&ll, b, &rb, &cb);
    llcoord(&ll, e, &re, &ce);
    if (row < rb || row > re)
      continue;
    for (x = (row == rb ? cb : 0); x < (row == re ? ce : term.col); x++)
      l[x].mode |= ATTR_UNDERLINE;
  }
}

/* find the URL under row/col (absolute row), returns malloced UTF-8 */
static char *
matcherat(int row, int col) {
  LLine ll;
  Rune *t;
  int p, b, e, off, i;
  char *s, *q;

  if (!validrow(row))
    return NULL;
  ll = llget(row);
  t = lltext(&ll);
  off = lloffset(&ll, row, col);
  for (p = 0; urlfind(t, ll.len, p, &b, &e); p = e) {
    if (b <= off && e >= off) {
      q = s = xmalloc((e - b) * UTF_SIZ + 1);
      for (i = b; i < e; i++) {
        if (t[i] != NOCH)
          q += utf8encode(t[i], q);
      }
      *q = '\0';
      return s;
    }
  }
  return NULL;
}

static struct {
  int row, col; /* absolute */
  char *cmd;
} mpress;

static int
matchervalid(int button, uint state) {
  return button == matcherbutton && (state & matchermask) == matcherstate;
}

int
matcherpress(int button, uint state, int col, int vrow) {
  char *url;
  int row = vrow - term.scr;

  free(mpress.cmd);
  mpress.cmd = NULL;
  if (!matcherenabled || !matchervalid(button, state))
    return 0;
  if (!(url = matcherat(row, col)))
    return 0;
  mpress.row = row;
  mpress.col = col;
  mpress.cmd = url;
  return 1;
}

/* matcher:last, the most recently seen match */
void
matcheraction(const char *arg) {
  LLine ll;
  Rune *t;
  char *url, *q, *argv[3];
  int row = term.row - 1, b, e, i;

  if (strcmp(arg, "last"))
    return; /* matcher:list and matcher:select are not implemented */
  while (row >= -term.histn) {
    ll = llget(row);
    t = lltext(&ll);
    if (urlfind(t, ll.len, 0, &b, &e)) {
      q = url = xmalloc((e - b) * UTF_SIZ + 1);
      for (i = b; i < e; i++) {
        if (t[i] != NOCH)
          q += utf8encode(t[i], q);
      }
      *q = '\0';
      argv[0] = urllauncher;
      argv[1] = url;
      argv[2] = NULL;
      execasync(argv);
      free(url);
      return;
    }
    row = ll.beg - 1;
  }
}

int
matcherpending(void) {
  return mpress.cmd != NULL;
}

int
matcherrelease(int button, uint state, int col, int vrow) {
  char *url, *cmd = mpress.cmd;
  int row = vrow - term.scr;
  char *argv[3];

  if (!cmd)
    return 0;
  mpress.cmd = NULL;

  if (row == mpress.row && abs(mpress.col - col) < 2 &&
      (url = matcherat(mpress.row, mpress.col))) {
    if (!strcmp(url, cmd) && matchervalid(button, state)) {
      argv[0] = urllauncher;
      argv[1] = cmd;
      argv[2] = NULL;
      execasync(argv);
    }
    free(url);
  }
  free(cmd);
  return 1;
}

/* ------------------------------------------------------------------ */
/* selection: "more intelligent selection" on double click              */
/* ------------------------------------------------------------------ */

static int
smatch_nonspace(const Rune *t, int len, int p, int *b, int *e, int *end) {
  int q;

  for (q = p; q < len && !ISSPACE(t[q]); q++)
    ;
  if (q == p)
    return 0;
  *b = p, *e = q, *end = q;
  return 1;
}

static int
lbspace(const Rune *t, int p) {
  /* (?<![^[:space:]]) */
  return p == 0 || ISSPACE(t[p - 1]);
}

static int
laspace(const Rune *t, int len, int p) {
  /* (?![^[:space:]]) */
  return p >= len || ISSPACE(t[p]);
}

/* (?<!\S) [o] ([^o c]+) [c] (?!\S) with o, c sets of openers/closers */
static int
smatch_quoted(const Rune *t, int len, int p, const Rune *open,
              const Rune *close, int *b, int *e, int *end) {
  int q;

  if (!lbspace(t, p) || !wcschr((const wchar_t *)open, t[p]))
    return 0;
  for (q = p + 1; q < len && !wcschr((const wchar_t *)open, t[q]) &&
                  !wcschr((const wchar_t *)close, t[q]);
       q++)
    ;
  if (q == p + 1 || q >= len || !wcschr((const wchar_t *)close, t[q]))
    return 0;
  if (!laspace(t, len, q + 1))
    return 0;
  *b = p + 1, *e = q, *end = q + 1;
  return 1;
}

/* (?<![^[:space:]]) (o \S [^c]* c) */
static int
smatch_qopen(const Rune *t, int len, int p, Rune o, Rune c, int *b, int *e,
             int *end) {
  int q;

  if (!lbspace(t, p) || t[p] != o || p + 1 >= len || ISSPACE(t[p + 1]))
    return 0;
  for (q = p + 2; q < len && t[q] != c; q++)
    ;
  if (q >= len)
    return 0;
  *b = p, *e = q + 1, *end = q + 1;
  return 1;
}

/* (o [^c]* \S c) (?![^[:space:]]) */
static int
smatch_qclose(const Rune *t, int len, int p, Rune o, Rune c, int *b, int *e,
              int *end) {
  int r;

  if (t[p] != o)
    return 0;
  for (r = p + 1; r < len && t[r] != c; r++)
    ;
  if (r >= len)
    return 0;
  /* greedy: [^c]* takes everything up to r, \S = t[r] (= c) */
  if (r + 1 < len && t[r + 1] == c && laspace(t, len, r + 2)) {
    *b = p, *e = r + 2, *end = r + 2;
    return 1;
  }
  /* backtrack one: \S = t[r-1], c = t[r] */
  if (r - 1 >= p + 1 && !ISSPACE(t[r - 1]) && laspace(t, len, r + 1)) {
    *b = p, *e = r + 1, *end = r + 1;
    return 1;
  }
  return 0;
}

/* \o ([^\o\c]+) \c */
static int
smatch_paren(const Rune *t, int len, int p, Rune o, Rune c, int *b, int *e,
             int *end) {
  int q;

  if (t[p] != o)
    return 0;
  for (q = p + 1; q < len && t[q] != o && t[q] != c; q++)
    ;
  if (q == p + 1 || q >= len || t[q] != c)
    return 0;
  *b = p + 1, *e = q, *end = q + 1;
  return 1;
}

static int
selurlchar(Rune u, int last) {
  if (u >= 128)
    return 0;
  if (isalnum(u))
    return 1;
  return strchr(last ? "-@;/?:&=%$_+*()~" : "-@;/?:&=%$_.+!*'(),~#", u) != NULL;
}

static int
smatch_url(const Rune *t, int len, int p, int *b, int *e, int *end) {
  int n, j, k, m;

  if (!(n = urlprefix(t, len, p)))
    return 0;
  j = p + n;
  for (k = j; k < len && selurlchar(t[k], 0); k++)
    ;
  for (m = k - 1; m >= j + 1; m--) {
    if (selurlchar(t[m], 1)) {
      *b = p, *e = m + 1, *end = m + 1;
      return 1;
    }
  }
  return 0;
}

/*
 * \G [\ \t|&;<>()]* ( (?: [^\\"'\ \t|&;<>()]+ | \\. |
 *                         " (?: [^\\"]+ | \\. )* " | ' [^']* ' )+ )
 */
static int
shellsep(Rune u) {
  return u < 128 && u && strchr(" \t|&;<>()", u);
}

static int
smatch_shell(const Rune *t, int len, int p, int *b, int *e, int *end) {
  int q, r, n = 0;

  while (p < len && shellsep(t[p]))
    p++;
  q = p;
  for (;;) {
    if (q < len && !shellsep(t[q]) && t[q] != '\\' && t[q] != '"' &&
        t[q] != '\'') {
      while (q < len && !shellsep(t[q]) && t[q] != '\\' && t[q] != '"' &&
             t[q] != '\'')
        q++;
    } else if (q + 1 < len && t[q] == '\\') {
      q += 2;
    } else if (q < len && t[q] == '"') {
      for (r = q + 1; r < len && t[r] != '"'; r++) {
        if (t[r] == '\\') {
          if (r + 1 >= len)
            break;
          r++;
        }
      }
      if (r >= len || t[r] != '"')
        break;
      q = r + 1;
    } else if (q < len && t[q] == '\'') {
      for (r = q + 1; r < len && t[r] != '\''; r++)
        ;
      if (r >= len)
        break;
      q = r + 1;
    } else {
      break;
    }
    n++;
  }
  if (!n)
    return 0;
  *b = p, *e = q, *end = q;
  return 1;
}

enum {
  SP_NONSPACE,
  SP_QUOTE,
  SP_SQUOTE,
  SP_DQUOTE,
  SP_SQOPEN,
  SP_SQCLOSE,
  SP_BQOPEN,
  SP_BQCLOSE,
  SP_DQOPEN,
  SP_DQCLOSE,
  SP_BRACE,
  SP_PAREN,
  SP_BRACKET,
  SP_ANGLE,
  SP_URL,
  SP_SHELL,
  SP_LAST
};

static int
smatchat(int pat, const Rune *t, int len, int p, int *b, int *e, int *end) {
  static const Rune q1o[] = {'`', '\'', 0};
  static const Rune q2o[] = {0x2018, 0}, q2c[] = {0x2019, 0};
  static const Rune q3o[] = {0x201c, 0}, q3c[] = {0x201d, 0};

  switch (pat) {
  case SP_NONSPACE:
    return smatch_nonspace(t, len, p, b, e, end);
  case SP_QUOTE:
    return smatch_quoted(t, len, p, q1o, q1o, b, e, end);
  case SP_SQUOTE:
    return smatch_quoted(t, len, p, q2o, q2c, b, e, end);
  case SP_DQUOTE:
    return smatch_quoted(t, len, p, q3o, q3c, b, e, end);
  case SP_SQOPEN:
    return smatch_qopen(t, len, p, '\'', '\'', b, e, end);
  case SP_SQCLOSE:
    return smatch_qclose(t, len, p, '\'', '\'', b, e, end);
  case SP_BQOPEN:
    return smatch_qopen(t, len, p, '`', '\'', b, e, end);
  case SP_BQCLOSE:
    return smatch_qclose(t, len, p, '`', '\'', b, e, end);
  case SP_DQOPEN:
    return smatch_qopen(t, len, p, '"', '"', b, e, end);
  case SP_DQCLOSE:
    return smatch_qclose(t, len, p, '"', '"', b, e, end);
  case SP_BRACE:
    return smatch_paren(t, len, p, '{', '}', b, e, end);
  case SP_PAREN:
    return smatch_paren(t, len, p, '(', ')', b, e, end);
  case SP_BRACKET:
    return smatch_paren(t, len, p, '[', ']', b, e, end);
  case SP_ANGLE:
    return smatch_paren(t, len, p, '<', '>', b, e, end);
  case SP_URL:
    return smatch_url(t, len, p, b, e, end);
  case SP_SHELL:
    return smatch_shell(t, len, p, b, e, end);
  }
  return 0;
}

typedef struct {
  int ofs, len;
} SelMatch;

static void
simplify(const Rune *t, int *ofs, int *len) {
  int i;

  /* ^"([^\\"'\ \t|&;<>()*?]+)"$ */
  if (*len >= 3 && t[*ofs] == '"' && t[*ofs + *len - 1] == '"') {
    for (i = *ofs + 1; i < *ofs + *len - 1; i++) {
      if (t[i] < 128 && t[i] && strchr("\\\"' \t|&;<>()*?", t[i]))
        break;
    }
    if (i == *ofs + *len - 1) {
      *ofs += 1;
      *len -= 2;
    }
  }
  /* ^(.*)[,\-]$ */
  if (*len >= 1 && (t[*ofs + *len - 1] == ',' || t[*ofs + *len - 1] == '-'))
    *len -= 1;
}

int
selpatternextend(void) {
  LLine ll;
  Rune *t;
  SelMatch *m = NULL, best;
  int nm = 0, cap = 0, markofs, curlen, pat, p, b, e, end, i, found = 0;
  int br, bc, er, ec, ofs, len;

  if (!selectionext || !sel.op || !validrow(sel.mark.row))
    return 0;

  ll = llget(sel.mark.row);
  t = lltext(&ll);
  markofs = lloffset(&ll, sel.mark.row, sel.mark.col);
  curlen = lloffset(&ll, sel.end.row, sel.end.col) -
           lloffset(&ll, sel.beg.row, sel.beg.col);

#define ADDMATCH(O, L)                                                         \
  do {                                                                         \
    if (nm == cap) {                                                           \
      cap = cap ? cap * 2 : 32;                                                \
      m = xrealloc(m, cap * sizeof(*m));                                       \
    }                                                                          \
    m[nm].ofs = (O);                                                           \
    m[nm].len = (L);                                                           \
    nm++;                                                                      \
  } while (0)

  if (markofs < ll.len) {
    for (pat = 0; pat < SP_LAST; pat++) {
      p = 0;
      while (p <= ll.len) {
        if (!smatchat(pat, t, ll.len, p, &b, &e, &end)) {
          if (pat == SP_SHELL)
            break; /* \G anchored */
          p++;
          continue;
        }
        if (b <= markofs && markofs <= e) {
          ofs = b;
          len = e - b;
          simplify(t, &ofs, &len);
          ADDMATCH(ofs, len);
        }
        p = end > p ? end : p + 1;
      }
    }
  }

  /* whole line */
  ADDMATCH(0, (ll.end - ll.beg + 1) * term.col);

  /* sort by length, then by offset descending; take the first > curlen */
  for (i = 0; i < nm; i++) {
    if (m[i].len <= curlen)
      continue;
    if (!found || m[i].len < best.len ||
        (m[i].len == best.len && m[i].ofs > best.ofs)) {
      best = m[i];
      found = 1;
    }
  }
  free(m);
#undef ADDMATCH

  if (!found)
    return 0;

  llcoord(&ll, best.ofs, &br, &bc);
  llcoord(&ll, best.ofs + best.len, &er, &ec);
  sel.beg.row = br;
  sel.beg.col = bc;
  sel.end.row = er;
  sel.end.col = ec;
  selchanged();
  return 1;
}

/* $term->selection_beg ($row, $col) */
static void
extselbeg(int row, int col) {
  LIMIT(col, 0, term.col);
  LIMIT(row, -term.histn, term.row - 1);
  sel.beg.row = row;
  sel.beg.col = col;
  sel.screen = IS_SET(MODE_ALTSCREEN);
  selchanged();
}

/* $term->selection_end ($row, $col) */
static void
extselend(int row, int col) {
  if (col == 0) {
    /* col == 0 means end of previous line */
    row--;
    col = term.col;
  } else if (validrow(row) && col > tlinelen(row)) {
    /* col >= length means whole line and add newline */
    col = term.col;
  }
  LIMIT(col, 0, term.col);
  LIMIT(row, -term.histn, term.row - 1);
  sel.end.row = row;
  sel.end.col = col;
  sel.screen = IS_SET(MODE_ALTSCREEN);
  selchanged();
}

/* $term->selection_make ($time, $rect) */
static void
extselmake(int rect, int clipboard) {
  char *text;

  sel.op = SELECTION_DONE;
  sel.rect = rect;
  if (!(text = getsel()))
    return;
  if (clipboard)
    xsetclipboard(xstrdup(text));
  xsetsel(text);
}

/* ------------------------------------------------------------------ */
/* searchable-scrollback                                                */
/* ------------------------------------------------------------------ */

static struct {
  int active;
  int viewstart;
  int row;
  char search[1024];
  Span *found;
  int nfound;
} ss;

static void
ssmsg(void) {
  char buf[sizeof(ss.search) + 64];

  snprintf(buf, sizeof(buf), "(escape cancels) /%s\xe2\x96\x88", ss.search);
  ovnew(OV_SEARCH, 0, -1, term.col, 1, 0);
  ovset(OV_SEARCH, 0, 0, buf);
}

static void
ssclearfound(void) {
  free(ss.found);
  ss.found = NULL;
  ss.nfound = 0;
  tfulldirt();
}

/* translate the bits of perl regex syntax people actually type */
static char *
perl2posix(const char *re, int *icase) {
  char *out = xmalloc(strlen(re) * 6 + 1), *o = out;

  *icase = 0;
  if (!strncmp(re, "(?i)", 4)) {
    *icase = 1;
    re += 4;
  }
  for (; *re; re++) {
    if (re[0] == '\\' && re[1]) {
      switch (re[1]) {
      case 'd':
        o += sprintf(o, "[0-9]");
        re++;
        continue;
      case 'D':
        o += sprintf(o, "[^0-9]");
        re++;
        continue;
      case 'Q':
      case 'E':
        re++;
        continue;
      }
      *o++ = *re++;
      *o++ = *re;
      continue;
    }
    *o++ = *re;
  }
  *o = '\0';
  return out;
}

/* line text as UTF-8 with a map from byte offset to cell offset */
static char *
lltextutf8(LLine *ll, int **map) {
  Rune *t = lltext(ll);
  char *s = xmalloc(ll->len * UTF_SIZ + 1), *p = s;
  int i, n, k;

  *map = xmalloc((ll->len * UTF_SIZ + 1) * sizeof(int));
  for (i = 0; i < ll->len; i++) {
    if (t[i] == NOCH)
      continue;
    n = utf8encode(t[i], p);
    for (k = 0; k < n; k++)
      (*map)[p - s + k] = i;
    p += n;
  }
  (*map)[p - s] = ll->len;
  *p = '\0';
  return s;
}

static void
sssearch(int dir, int row) {
  regex_t re;
  regmatch_t rm;
  char *pat, *text;
  int *map, icase, off, rb, cb, re2, ce, err;
  LLine ll;

  pat = perl2posix(ss.search, &icase);
  err = regcomp(&re, pat, REG_EXTENDED | (icase ? REG_ICASE : 0));
  free(pat);
  if (!err) {
    while (term.row > row && row >= -term.histn) {
      ll = llget(row);
      text = lltextutf8(&ll, &map);
      off = 0;
      if (!regexec(&re, text, 1, &rm, 0)) {
        ssclearfound();
        do {
          if (rm.rm_eo < 0)
            break;
          llcoord(&ll, map[off + rm.rm_so], &rb, &cb);
          llcoord(&ll, map[off + rm.rm_eo], &re2, &ce);
          ss.found = xrealloc(ss.found, (ss.nfound + 1) * sizeof(Span));
          ss.found[ss.nfound++] = (Span){rb, cb, re2, ce, ATTR_REVERSE};
          if (rm.rm_eo == rm.rm_so) {
            if (!text[off + rm.rm_eo])
              break;
            rm.rm_eo++;
          }
          off += rm.rm_eo;
        } while (text[off] && !regexec(&re, text + off, 1, &rm, REG_NOTBOL));
        ss.found[0].mode |= ATTR_BLINK;
        free(text);
        free(map);
        regfree(&re);
        ss.row = row;
        setviewstart(row - (term.row >> 1));
        tfulldirt();
        return;
      }
      free(text);
      free(map);
      row = dir < 0 ? ll.beg - 1 : ll.end + 1;
    }
    regfree(&re);
  }
  extbell();
}

static void
ssenter(void) {
  if (ss.active || ov[OV_SEARCH].active)
    return;
  ss.active = 1;
  ss.viewstart = viewstart();
  ttysuspended = 1;
  ss.row = term.row - 1;
  strcpy(ss.search, "(?i)");
  ovnew(OV_MANPAGE, 0, -2, term.col, 1, 0);
  ovset(OV_MANPAGE, 0, 0,
        "scrollback search, see the urxvtperl manpage for details");
  ssmsg();
}

static void
ssleave(void) {
  ss.active = 0;
  ttysuspended = 0;
  ovdel(OV_MANPAGE);
  ovdel(OV_SEARCH);
  ss.search[0] = '\0';
  ssclearfound();
}

static int
ssttywrite(const char *s, size_t n) {
  char *p;
  size_t len = strlen(ss.search);
  int up;

  if (len + n >= sizeof(ss.search))
    n = sizeof(ss.search) - len - 1;
  memcpy(ss.search + len, s, n);
  ss.search[len + n] = '\0';

  /* s/\e\[20[01]~//g */
  while ((p = strstr(ss.search, "\033[200~")) ||
         (p = strstr(ss.search, "\033[201~")))
    memmove(p, p + 6, strlen(p + 6) + 1);

  /* drop (?i) if there is an upper case character */
  if (!strncmp(ss.search, "(?i)", 4)) {
    up = 0;
    for (p = ss.search; *p; p++) {
      if (*p == '(' && p == ss.search)
        continue;
      if (isupper((uchar)*p)) {
        up = 1;
        break;
      }
    }
    if (up && ss.search[0] == '(')
      memmove(ss.search, ss.search + 4, strlen(ss.search + 4) + 1);
  }

  ssclearfound();
  sssearch(-1, ss.row);
  ssmsg();
  return 1;
}

static int
sskeypress(KeySym ksym, uint state, const char *buf, int len) {
  LLine ll;
  int i;

  ovdel(OV_MANPAGE);

  if (ksym == XK_Return || ksym == XK_KP_Enter) {
    if (ss.nfound && (state & ShiftMask)) {
      extselbeg(ss.found[0].brow, ss.found[0].bcol);
      extselend(ss.found[0].erow, ss.found[0].ecol);
      extselmake(0, 0);
    }
    ssleave();
  } else if (ksym == XK_Escape) {
    setviewstart(ss.viewstart);
    ssleave();
  } else if (ksym == XK_End) {
    ss.row = term.row - 1;
    setviewstart(0);
  } else if (ksym == XK_Up) {
    ll = llget(ss.row);
    if (ll.beg > -term.histn)
      sssearch(-1, ll.beg - 1);
  } else if (ksym == XK_Down) {
    ll = llget(ss.row);
    if (ll.end < term.row)
      sssearch(+1, ll.end + 1);
  } else if (ksym == XK_Prior) {
    setviewstart(viewstart() - (term.row - 1));
  } else if (ksym == XK_Next) {
    setviewstart(viewstart() + (term.row - 1));
  } else if (ksym == XK_Insert) {
    xpasteprimary();
  } else if (ksym == XK_BackSpace) {
    if ((i = strlen(ss.search)) > 0) {
      /* remove one character */
      while (i > 0 && ((uchar)ss.search[--i] & 0xC0) == 0x80)
        ;
      ss.search[i] = '\0';
    }
    sssearch(+1, ss.row);
    ssmsg();
  } else {
    for (i = 0; i < len; i++) {
      if ((uchar)buf[i] <= 0x1f || BETWEEN((uchar)buf[i], 0x80, 0xaf))
        return 1;
    }
    return 0; /* pass to tt_write */
  }
  return 1;
}

/* ------------------------------------------------------------------ */
/* keyboard-select                                                      */
/* ------------------------------------------------------------------ */

static struct {
  int active;
  char select; /* 0, 'n', 'l' or 'b' */
  int dollar;
  int moveto, movedir;
  Rune fkey; /* f/F target */
  int havef;
  Rune search[256]; /* "/..." or "?..." */
  int searchlen;
  int searchdir, searchmode;
  Rune pattern[256];
  int patlen, haspattern, patcase;
  int offset;
  int cr, cc; /* cursor */
  int oldcr, oldcc, oldvs;
  int ar, ac; /* selection anchor */
  int srhcr, srhcc;
} ks;

static int
ksislower(Rune u) {
  return u < 128 && islower(u);
}

static void
ksstatus(const char *extra) {
  char stat[512], *p = stat;
  int i, len;

  if (ks.searchlen) {
    for (i = 0; i < ks.searchlen && p - stat < sizeof(stat) - 8; i++)
      p += utf8encode(ks.search[i], p);
    *p = '\0';
    len = term.col;
  } else {
    stat[0] = '\0';
    if (ks.select) {
      if (ks.select != 'n')
        snprintf(stat, sizeof(stat), "-V%c- ", toupper(ks.select));
      else
        snprintf(stat, sizeof(stat), "-V- ");
    }
    p = stat + strlen(stat);
    if (term.histn == 0)
      strcpy(p, "All");
    else if (viewstart() == -term.histn)
      strcpy(p, "Top");
    else if (viewstart() == 0)
      strcpy(p, "Bot");
    else
      sprintf(p, "%2d%%", (-term.histn - viewstart()) * 100 / -term.histn);
    if (extra) {
      memmove(stat + strlen(extra) + 1, stat, strlen(stat) + 1);
      memcpy(stat, extra, strlen(extra));
      stat[strlen(extra)] = ' ';
    }
    len = utf8width(stat);
  }

  if (!ov[OV_SELECT].active || ov[OV_SELECT].w != len)
    ovnew(OV_SELECT, -1, -1, len, 1, 0);
  /* clear and set */
  for (i = 0; i < ov[OV_SELECT].w; i++) {
    ov[OV_SELECT].g[i].u = ' ';
    ov[OV_SELECT].g[i].mode = ATTR_SET;
  }
  ovset(OV_SELECT, 0, 0, stat);
}

/* keep the cursor in the visible area (refresh hook) */
static void
ksfollow(void) {
  if (ks.cr < viewstart())
    setviewstart(ks.cr);
  else if (ks.cr >= viewstart() + term.row)
    setviewstart(ks.cr - term.row + 1);
}

static void
kssetcur(int row, int col) {
  ks.cr = row;
  ks.cc = col;
  ksfollow();
  tfulldirt();
}

static void
kscurline(LLine *ll, int ofs) {
  int r, c;

  llcoord(ll, ofs, &r, &c);
  kssetcur(r, c);
}

static void
kscalcspan(int *br, int *bc, int *er, int *ec) {
  LLine l1, l2;
  int t;

  if (ks.select == 'b') {
    l1 = llget(ks.cr);
    l2 = llget(ks.ar);
    *br = l1.beg;
    *bc = lloffset(&l1, ks.cr, ks.cc);
    *er = l2.beg;
    *ec = lloffset(&l2, ks.ar, ks.ac);
    if (*br > *er)
      t = *br, *br = *er, *er = t;
    if (*bc > *ec)
      t = *bc, *bc = *ec, *ec = t;
  } else {
    if (ks.cr < ks.ar) {
      *br = ks.cr, *bc = ks.cc, *er = ks.ar, *ec = ks.ac;
    } else if (ks.cr > ks.ar) {
      *br = ks.ar, *bc = ks.ac, *er = ks.cr, *ec = ks.cc;
    } else {
      *br = *er = ks.cr;
      if (ks.cc < ks.ac)
        *bc = ks.cc, *ec = ks.ac;
      else
        *bc = ks.ac, *ec = ks.cc;
    }
  }

  if (ks.select == 'l') {
    *br = llget(*br).beg;
    *er = llget(*er).end;
    *bc = 0;
    *ec = term.col;
  } else {
    ++*ec;
  }
}

/* the refresh hook: highlight the selection */
static void
ksdecorate(Line l, int row) {
  int br, bc, er, ec, r, revcur, co, dollar, b1r, b1c, e1r, e1c;
  LLine ll, cl;
  Span s;

  if (!ks.active || !ks.select)
    return;

  kscalcspan(&br, &bc, &er, &ec);
  revcur = ks.select != 'l';

  if (ks.select == 'b') {
    cl = llget(ks.cr);
    co = lloffset(&cl, ks.cr, ks.cc);
    dollar = ks.dollar && co >= ks.dollar - 1;
    r = br;
    while (r <= er && validrow(r)) {
      ll = llget(r);
      if (bc < ll.len) {
        int e = ec;
        if (dollar)
          e = ll.len;
        llcoord(&ll, bc, &b1r, &b1c);
        llcoord(&ll, e <= ll.len ? e : ll.len, &e1r, &e1c);
        s = (Span){b1r, b1c, e1r, e1c, ATTR_REVERSE};
        xorspan(l, row, &s);
      } else if (r == ks.cr) {
        revcur = 0;
      }
      r = ll.end + 1;
    }
  } else {
    s = (Span){br, bc, er, ec, ATTR_REVERSE};
    xorspan(l, row, &s);
  }

  /* make the cursor visible again */
  if (revcur && row == ks.cr && ks.cc < term.col)
    l[ks.cc].mode ^= ATTR_REVERSE;
}

static void
ksmovecursor(Rune key) {
  LLine line = llget(ks.cr);
  int cr = ks.cr, cc = ks.cc, vs, n, i;
  Rune *t;

  if (key == 'k' && line.beg > -term.histn) {
    cr = line.beg - 1;
  } else if (key == 'j' && line.end < term.row - 1) {
    cr = line.end + 1;
  } else if (key == 'h' && ks.offset > 0) {
    ks.offset = lloffset(&line, cr, cc) - 1;
    ks.dollar = 0;
  } else if (key == 'l' && ks.offset < line.len - 1) {
    ++ks.offset;
  } else if (key == 'f' || key == 'd') {
    vs = viewstart() + (key == 'd' ? term.row / 2 : term.row - 1);
    if (vs > 0)
      vs = 0;
    cr += vs - setviewstart(vs);
  } else if (key == 'b' || key == 'u') {
    vs = viewstart() - (key == 'u' ? term.row / 2 : term.row - 1);
    if (vs < -term.histn)
      vs = -term.histn;
    cr += vs - setviewstart(vs);
  } else if (key == 'g') {
    cr = -term.histn;
    ks.offset = 0;
    ks.dollar = 0;
  } else if (key == 'G') {
    cr = term.row - 1;
    ks.offset = 0;
    ks.dollar = 0;
  } else if (key == '0') {
    ks.offset = 0;
    ks.dollar = 0;
  } else if (key == '^') {
    /* leading blanks of special_decode($line->t), tabs expanded */
    t = lltext(&line);
    for (i = 0, n = 0; i < line.len; i++) {
      if (t[i] == NOCH)
        continue;
      if (t[i] == ' ')
        n++;
      else if (t[i] == '\t')
        n += 8 - n % 8;
      else
        break;
    }
    ks.offset = n;
    ks.dollar = 0;
  } else if (key == '$') {
    ks.dollar = lloffset(&line, cr, cc) + 1;
    ks.offset = line.len - 1;
  } else if (key == 'H') {
    cr = viewstart();
  } else if (key == 'M') {
    cr = viewstart() + term.row / 2;
  } else if (key == 'L') {
    cr = viewstart() + term.row - 1;
  }

  LIMIT(cr, -term.histn, term.row - 1);
  line = llget(cr);
  cc = ks.dollar || ks.offset >= line.len ? line.len - 1 : ks.offset;
  kscurline(&line, cc);
  ksstatus(NULL);
}

/* w: \w[^\w\s]|\W\w|\s\S   (and the others below) */
static int
kspair(Rune key, Rune a, Rune b) {
  switch (key) {
  case 'w':
  case 'b':
    return (ISWORD(a) && !ISWORD(b) && !ISSPACE(b)) ||
           (!ISWORD(a) && ISWORD(b)) || (ISSPACE(a) && !ISSPACE(b));
  case 'W':
  case 'B':
    return ISSPACE(a) && !ISSPACE(b);
  }
  return 0;
}

/* e: [^\w\s](?=\w)|\w(?=\W)|\S(?=\s|$) */
static int
kse(Rune key, const Rune *t, int len, int j) {
  Rune a = t[j];
  int atend = j + 1 >= len;
  Rune b = atend ? 0 : t[j + 1];

  if (key == 'e') {
    if (!ISWORD(a) && !ISSPACE(a) && !atend && ISWORD(b))
      return 1;
    if (ISWORD(a) && !atend && !ISWORD(b))
      return 1;
  }
  return !ISSPACE(a) && (atend || ISSPACE(b));
}

static void
ksmoveto(Rune key) {
  LLine line = llget(ks.cr);
  int offset = ks.offset, dir, wrap = 0, found = 0, j, len;
  Rune *t, fk = 0;

  if (key == ';' || key == ',') {
    dir = ks.movedir * (key == ',' ? -1 : 1);
    if (!ks.havef)
      return;
    fk = ks.fkey;
  } else {
    if (key == 'b' || key == 'B') {
      dir = -1;
    } else {
      dir = 1;
      if (key == 'e' || key == 'E')
        ++offset;
    }
    wrap = 1;
  }

  if (dir > 0) {
    for (;;) {
      t = lltext(&line);
      len = line.len;
      j = -1;
      if (fk) {
        /* ^.+?\Qkey\E */
        for (j = offset + 1; j < len && t[j] != fk; j++)
          ;
        if (j >= len)
          j = -1;
        else
          j += 1;
      } else if (key == 'e' || key == 'E') {
        for (j = MAX(offset, 0); j < len && !kse(key, t, len, j); j++)
          ;
        j = j < len ? j + 1 : -1;
      } else {
        for (j = MAX(offset, 0); j + 1 < len && !kspair(key, t[j], t[j + 1]);
             j++)
          ;
        j = j + 1 < len ? j + 2 : -1;
      }
      if (j >= 0) {
        offset = j - 1;
        found = 1;
      } else if (wrap && line.end + 1 < term.row) {
        line = llget(line.end + 1);
        offset = 0;
        if (key == 'e' || key == 'E')
          continue;
        found = 1;
      }
      break;
    }
  } else {
    for (;;) {
      t = lltext(&line);
      len = MIN(offset, line.len);
      j = -1;
      if (fk) {
        /* ^.*\Qkey\E */
        for (j = len - 1; j >= 0 && t[j] != fk; j--)
          ;
      } else {
        for (j = len - 2; j >= 0 && !kspair(key, t[j], t[j + 1]); j--)
          ;
        if (j >= 0)
          j += 1;
      }
      if (j >= 0) {
        offset = j;
        found = 1;
      } else if (wrap) {
        if (offset > 0) {
          offset = 0;
          found = 1;
        } else if (line.beg > -term.histn) {
          line = llget(line.beg - 1);
          offset = line.len;
          continue;
        }
      }
      break;
    }
  }

  if (found) {
    ks.dollar = 0;
    ks.offset = offset;
    kscurline(&line, offset);
  }
}

static int
kspatmatch(const Rune *t, int len, int i) {
  int k;

  if (i + ks.patlen > len)
    return 0;
  for (k = 0; k < ks.patlen; k++) {
    if (ks.patcase ? t[i + k] != ks.pattern[k]
                   : towlower(t[i + k]) != towlower(ks.pattern[k]))
      return 0;
  }
  return 1;
}

static int
ksfindnext(int dir) {
  LLine line;
  Rune *t;
  int offset, found = 0, i, last;

  if (!ks.haspattern)
    return 0;
  if (!dir)
    dir = ks.searchdir;

  line = llget(ks.cr);
  offset = lloffset(&line, ks.cr, ks.cc);
  if (dir > 0)
    ++offset;

  while (!found) {
    t = lltext(&line);
    if (dir > 0) {
      for (i = MAX(offset, 0); i < line.len; i++) {
        if (kspatmatch(t, line.len, i)) {
          found = 1;
          offset = i;
          break;
        }
      }
      if (!found) {
        if (line.end >= term.row - 1)
          break;
        line = llget(line.end + 1);
        offset = 0;
      }
    } else {
      last = -1;
      for (i = 0; i + ks.patlen <= MIN(offset, line.len); i++) {
        if (kspatmatch(t, MIN(offset, line.len), i)) {
          last = i;
          i += ks.patlen - 1;
        }
      }
      if (last >= 0) {
        found = 1;
        offset = last;
      } else {
        if (line.beg <= -term.histn)
          break;
        line = llget(line.beg - 1);
        offset = line.len;
      }
    }
  }

  if (found) {
    ks.dollar = 0;
    ks.offset = offset;
    kscurline(&line, offset);
    ksstatus(NULL);
  }
  return found;
}

static void
kssetpattern(void) {
  int i;

  ks.patlen = ks.searchlen - 1;
  if (ks.patlen <= 0) {
    ks.haspattern = 0;
    return;
  }
  memcpy(ks.pattern, ks.search + 1, ks.patlen * sizeof(Rune));
  ks.haspattern = 1;
  ks.patcase = 0;
  for (i = 0; i < ks.patlen; i++) {
    if (iswupper(ks.pattern[i]))
      ks.patcase = 1;
  }
}

static void
kstoggle(char mode) {
  if (ks.select == mode) {
    ks.select = 0;
  } else {
    if (!ks.select) {
      ks.ar = ks.cr;
      ks.ac = ks.cc;
    }
    ks.select = mode;
  }
  ksstatus(NULL);
  tfulldirt();
}

void
ksactivate(int search) {
  LLine line;

  if (ks.active)
    return;
  ks.active = 1;
  ks.select = 0;
  ks.dollar = 0;
  ks.moveto = 0;

  if (search) {
    ks.search[0] = '?';
    ks.searchlen = 1;
    ks.searchdir = -1;
    ks.searchmode = 1;
  } else {
    ks.searchlen = 0;
    ks.searchmode = 0;
  }

  ks.oldcr = ks.cr = term.c.y;
  ks.oldcc = ks.cc = term.c.x;
  ks.srhcr = ks.cr;
  ks.srhcc = ks.cc;
  ks.oldvs = viewstart();
  ttysuspended = 1;

  line = llget(ks.oldcr);
  ks.offset = lloffset(&line, ks.oldcr, ks.oldcc);

  extselbeg(1, 0);
  extselend(1, 0);

  if (ks.offset >= line.len) {
    ks.offset = line.len > 0 ? line.len - 1 : 0;
    kscurline(&line, ks.offset);
  }
  ksfollow();
  ksstatus(NULL);
  tfulldirt();
}

static void
ksdeactivate(void) {
  extselbeg(1, 0);
  extselend(1, 0);
  ovdel(OV_SELECT);
  setviewstart(ks.oldvs);
  ks.active = 0;
  ttysuspended = 0;
  tfulldirt();
}

static int
kskeypress(KeySym ksym, uint state, const char *buf, int len) {
  Rune key = ksym < 0x100 ? (Rune)ksym : 0;
  int ctrl = state & ControlMask, quit, br, bc, er, ec;
  LLine line;
  Rune u;
  size_t n;

  if (key && ksislower(key | 0x20) && (key | 0x20) == 'c' && ctrl) {
    ksdeactivate();
  } else if (ks.searchlen) {
    if (ksym == XK_Escape) {
      if (ks.searchmode) {
        ksdeactivate();
      } else {
        ks.searchlen = 0;
        ksstatus(NULL);
      }
    } else if (ksym == XK_BackSpace) {
      ks.searchlen--;
      if (!ks.searchlen && ks.searchmode)
        ksdeactivate();
      else
        ksstatus(NULL);
    } else if (ksym == XK_Return || (key && (key | 0x20) == 'm' && ctrl)) {
      kssetpattern();
      ks.searchlen = 0;
      ks.cr = ks.srhcr;
      ks.cc = ks.srhcc;
      if (!ksfindnext(0)) {
        if (ks.searchmode)
          ksdeactivate();
        else
          ksstatus(NULL);
      }
    } else if (len > 0) {
      while (len > 0 && (n = utf8decode(buf, &u, len)) > 0) {
        if (ks.searchlen < LEN(ks.search))
          ks.search[ks.searchlen++] = u;
        buf += n;
        len -= n;
      }
      kssetpattern();
      ks.cr = ks.srhcr;
      ks.cc = ks.srhcc;
      ksfindnext(0);
      ksstatus(NULL);
    }
  } else if (ks.moveto) {
    if (ksym == XK_Escape) {
      ks.moveto = 0;
      ksstatus(NULL);
    } else if (len > 0) {
      ks.moveto = 0;
      ks.fkey = key;
      ks.havef = 1;
      ksmoveto(';');
      ksstatus(NULL);
    }
  } else if (ksym == XK_Escape || (key && (key | 0x20) == 'q')) {
    ksdeactivate();
  } else if ((key && (key | 0x20) == 'y') || ksym == XK_Return ||
             (key && (key | 0x20) == 'm' && ctrl)) {
    quit = 0;
    if (key == 'Y' && ks.select != 'l') {
      quit = !ks.select;
      kstoggle('l');
    }
    if (ks.select) {
      kscalcspan(&br, &bc, &er, &ec);
      if (ks.select == 'l')
        ec = llget(er).len;
      extselbeg(br, bc);
      extselend(er, ec);
      extselmake(ks.select == 'b', kbdselectclipboard);
      if (key && (key | 0x20) == 'y') {
        extselbeg(1, 0);
        extselend(1, 0);
        ks.select = 0;
        ksstatus(NULL);
        tfulldirt();
      } else {
        quit = 1;
      }
    }
    if (quit)
      ksdeactivate();
  } else if (key == 'V') {
    kstoggle('l');
  } else if (key == 'v') {
    kstoggle(ctrl ? 'b' : 'n');
  } else if (key == 'k' || ksym == XK_Up) {
    ksmovecursor('k');
  } else if (key == 'j' || ksym == XK_Down) {
    ksmovecursor('j');
  } else if (key == 'h' || ksym == XK_Left) {
    ksmovecursor('h');
  } else if (key == 'l' || ksym == XK_Right) {
    ksmovecursor('l');
  } else if (ksym == XK_End) {
    ksmovecursor('$');
  } else if (ksym == XK_Home) {
    ksmovecursor('^');
  } else if ((key && strchr("gG0^$HML", key)) ||
             (key && strchr("fbdu", key) && ctrl)) {
    ksmovecursor(key);
  } else if (key && (key | 0x20) == 'f') {
    ks.moveto = 1;
    ks.movedir = key == 'F' ? -1 : 1;
    ksstatus(key == 'F' ? "F" : "f");
  } else if (key && strchr(";,wWbBeE", key)) {
    ksmoveto(key);
  } else if (key == '/' || key == '?') {
    ks.search[0] = key;
    ks.searchlen = 1;
    ks.searchdir = key == '?' ? -1 : 1;
    ks.srhcr = ks.cr;
    ks.srhcc = ks.cc;
    ksstatus(NULL);
  } else if (key && (key | 0x20) == 'n') {
    ksfindnext(ks.searchdir * (key == 'N' ? -1 : 1));
  }

  (void)line;
  return 1;
}

/* ------------------------------------------------------------------ */
/* confirm-paste                                                        */
/* ------------------------------------------------------------------ */

static struct {
  char *data;
  size_t len;
} cp;

void
ttypaste(const char *data, size_t len) {
  char *buf = xmalloc(len), *p;

  /* convert normal newline chars into the Return key sequence */
  memcpy(buf, data, len);
  for (p = buf; (p = memchr(p, '\n', buf + len - p)); p++)
    *p = '\r';

  if (IS_SET_WIN(MODE_BRCKTPASTE))
    ttywrite("\033[200~", 6, 0);
  ttywrite(buf, len, 1);
  if (IS_SET_WIN(MODE_BRCKTPASTE))
    ttywrite("\033[201~", 6, 0);
  free(buf);
}

static void
cpleave(void) {
  free(cp.data);
  cp.data = NULL;
  ovdel(OV_PASTE);
}

/* the tt_paste hook, returns 1 if the paste was taken over */
int
confirmpaste(const char *data, size_t len) {
  char msg[128], *prev, *p;
  size_t i, count = 0;
  Rune u;
  size_t n, left;
  int cells;

  if (!confirmpasteext)
    return 0;
  for (i = 0; i < len; i++) {
    if ((uchar)data[i] <= 0x1f)
      count++;
  }
  if (!count)
    return 0;

  free(cp.data);
  cp.data = xmalloc(len);
  memcpy(cp.data, data, len);
  cp.len = len;

  snprintf(msg, sizeof(msg),
           "Pasting %zu control characters, continue? (y/p/n)", count);
  ovnew(OV_PASTE, 0, -1, term.col, 2, 0);
  ovset(OV_PASTE, 0, 0, msg);

  /* preview: substr($str, 0, ncol) with control characters escaped */
  p = prev = xmalloc(term.col * 8 + 1);
  for (left = len, i = 0, cells = 0; left > 0 && cells < term.col; cells++) {
    if ((n = utf8decode(data + i, &u, left)) == 0)
      break;
    if (u == '\n')
      p += sprintf(p, "\\n");
    else if (u < 0x20 || BETWEEN(u, 0x80, 0x9f))
      p += sprintf(p, "\\x%02x", (unsigned)u);
    else
      p += utf8encode(u, p);
    i += n;
    left -= n;
  }
  *p = '\0';
  ovset(OV_PASTE, 0, 1, prev);
  free(prev);
  return 1;
}

static int
cpkeypress(KeySym ksym) {
  char *s, *d;
  size_t i;
  int inrun = 0;

  if (ksym == XK_y) {
    s = d = xmalloc(cp.len + 1);
    for (i = 0; i < cp.len; i++) {
      if ((uchar)cp.data[i] <= 0x1f) {
        if (!inrun)
          *d++ = ' ';
        inrun = 1;
      } else {
        *d++ = cp.data[i];
        inrun = 0;
      }
    }
    ttypaste(s, d - s);
    free(s);
    cpleave();
  } else if (ksym == XK_p) {
    ttypaste(cp.data, cp.len);
    cpleave();
  } else if (ksym == XK_n) {
    cpleave();
  }
  return 1;
}

/* ------------------------------------------------------------------ */
/* readline: shift-click moves the cursor                               */
/* ------------------------------------------------------------------ */

int
readlineclick(int col, int vrow) {
  struct termios tio;
  LLine line;
  Rune *t;
  int cur, ofs, tmp, n = 0, i;
  const char *move;

  if (!readlineext || IS_SET(MODE_ALTSCREEN) || IS_SET_WIN(MODE_HIDE))
    return 0;
  if (tcgetattr(cmdfd, &tio) < 0 || (tio.c_lflag & ICANON))
    return 0;

  line = llget(term.c.y);
  cur = lloffset(&line, term.c.y, term.c.x);
  ofs = lloffset(&line, vrow - term.scr, col);
  if (!(ofs >= 0 && ofs < line.len))
    return 0;

  if (ofs - cur < 0) {
    tmp = ofs, ofs = cur, cur = tmp;
    move = "\033[D";
  } else {
    move = "\033[C";
  }

  t = lltext(&line);
  for (i = cur; i < ofs; i++) {
    if (i >= line.len || t[i] != NOCH)
      n++;
  }
  while (n--)
    ttywrite(move, 3, 0);
  return 1;
}

/* ------------------------------------------------------------------ */
/* glue                                                                 */
/* ------------------------------------------------------------------ */

/* key_press hooks: returns 1 if the key was consumed */
int
extkeypress(KeySym ksym, uint state, const char *buf, int len) {
  /* hooks run in extension load order (alphabetical) */
  if (cp.data)
    return cpkeypress(ksym);
  if (ks.active)
    return kskeypress(ksym, state, buf, len);
  if (ss.active)
    return sskeypress(ksym, state, buf, len);
  return 0;
}

/* tt_write hooks */
int
extttywrite(const char *s, size_t n) {
  if (ks.active)
    return 1;
  if (ss.active)
    return ssttywrite(s, n);
  return 0;
}

int
extactive(void) {
  return ks.active || ss.active;
}

void
searchstart(const Arg *arg) {
  ssenter();
}

void
kbdselect(const Arg *arg) {
  ksactivate(arg->i);
}

/* resize-font:show */
void
fontoverlay(const char *const *names, const char *const *values, int n) {
  char buf[1024];
  int i, w = 0, nw = 0, l;

  if (n <= 0) {
    ovdel(OV_FONT);
    return;
  }
  for (i = 0; i < n; i++)
    nw = MAX(nw, (int)strlen(names[i]));
  nw++;
  for (i = 0; i < n; i++) {
    snprintf(buf, sizeof(buf), "%-*s %s", nw, names[i], values[i]);
    l = utf8width(buf);
    w = MAX(w, l);
  }
  ovnew(OV_FONT, 0, -1, w, n, 1);
  for (i = 0; i < n; i++) {
    snprintf(buf, sizeof(buf), "%-*s %s", nw, names[i], values[i]);
    ovset(OV_FONT, 0, i, buf);
  }
}

/* rows were pushed into the scrollback while an extension is active */
void
tsetextshift(int n) {
  int i;

  if (ks.active) {
    ks.cr -= n;
    ks.oldcr -= n;
    ks.ar -= n;
    ks.srhcr -= n;
  }
  if (ss.active)
    ss.row -= n;
  for (i = 0; i < ss.nfound; i++) {
    ss.found[i].brow -= n;
    ss.found[i].erow -= n;
  }
  if (mpress.cmd)
    mpress.row -= n;
}

/* the terminal was resized (scr_reset) */
void
textreset(void) {
  free(mpress.cmd);
  mpress.cmd = NULL;
  if (ss.nfound)
    ssclearfound();
  if (ks.active) {
    LIMIT(ks.cr, -term.histn, term.row - 1);
    LIMIT(ks.cc, 0, term.col - 1);
    LIMIT(ks.oldcr, 0, term.row - 1);
    LIMIT(ks.oldcc, 0, term.col - 1);
    ks.ar = ks.cr, ks.ac = ks.cc;
    ks.oldvs = 0;
    ksstatus(NULL);
  }
  if (ss.active) {
    ss.row = term.row - 1;
    ss.viewstart = 0;
    ssmsg();
  }
}

/* decorate a copy of view row y before it is drawn */
void
extdecorate(Line l, int y) {
  int row = y - term.scr, x, i;

  for (x = 0; x < term.col; x++) {
    if (l[x].u == '\t')
      l[x].u = ' ';
  }

  matcherdecorate(l, row);

  /* the selection is shown in reverse video */
  for (x = 0; x < term.col; x++) {
    if (!(l[x].mode & ATTR_WDUMMY) && selected(x, row))
      l[x].mode ^= ATTR_REVERSE;
  }

  for (i = 0; i < ss.nfound; i++)
    xorspan(l, row, &ss.found[i]);

  ksdecorate(l, row);

  ovdraw(l, y);
}

/* the cursor position in view coordinates, returns 0 if invisible */
int
extcursor(int *x, int *y) {
  int cx, cy;

  if (ks.active) {
    cx = ks.cc;
    cy = ks.cr + term.scr;
  } else {
    cx = term.c.x;
    cy = term.c.y + term.scr;
  }
  LIMIT(cx, 0, term.col - 1);
  if (cy < 0 || cy >= term.row)
    return 0;
  if (ovcovers(cx, cy))
    return 0;
  *x = cx;
  *y = cy;
  return 1;
}
