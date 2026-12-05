/* See LICENSE for license details. */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <wchar.h>

#include <X11/X.h>
#include <X11/keysym.h>

#include "st.h"
#include "win.h"

#define IS_SET_WIN(flag) ((xgetmode() & (flag)) != 0)

#if defined(__linux)
#include <pty.h>
#elif defined(__OpenBSD__) || defined(__NetBSD__) || defined(__APPLE__)
#include <util.h>
#elif defined(__FreeBSD__) || defined(__DragonFly__)
#include <libutil.h>
#endif

/* Arbitrary sizes */
#define UTF_INVALID 0xFFFD
#define UTF_SIZ 4
#define ESC_BUF_SIZ (128 * UTF_SIZ)
#define ESC_ARG_SIZ 16
#define STR_BUF_SIZ ESC_BUF_SIZ
#define STR_ARG_SIZ ESC_ARG_SIZ

/* macros */
#define IS_SET(flag) ((term.mode & (flag)) != 0)
#define ISCONTROLC0(c) (BETWEEN(c, 0, 0x1f) || (c) == 0x7f)
#define ISCONTROLC1(c) (BETWEEN(c, 0x80, 0x9f))
#define ISCONTROL(c) (ISCONTROLC0(c) || ISCONTROLC1(c))
#define ISDELIM(u) (u && wcschr(worddelimiters, u))

/* history line n (1 = newest) */
#define HLINE(n)                                                               \
  (term.hist[(term.histi - (n) + 1 + 2 * term.histsize) % term.histsize])
/* line at absolute row y: y < 0 are history lines, y >= 0 screen lines */
#define TLINE(y) ((y) < 0 ? HLINE(-(y)) : term.line[(y)])
/* line at view (displayed) row y */
#define VLINE(y) TLINE((y) - term.scr)
#define LIMIT_RET(x, a, b) ((x) < (a) ? (a) : (x) > (b) ? (b) : (x))

enum term_mode {
  MODE_WRAP = 1 << 0,
  MODE_INSERT = 1 << 1,
  MODE_ALTSCREEN = 1 << 2,
  MODE_CRLF = 1 << 3,
  MODE_ECHO = 1 << 4,
  MODE_PRINT = 1 << 5,
  MODE_UTF8 = 1 << 6,
};

enum cursor_movement { CURSOR_SAVE, CURSOR_LOAD };

enum cursor_state {
  CURSOR_DEFAULT = 0,
  CURSOR_WRAPNEXT = 1,
  CURSOR_ORIGIN = 2
};

enum charset {
  CS_GRAPHIC0,
  CS_GRAPHIC1,
  CS_UK,
  CS_USA,
  CS_MULTI,
  CS_GER,
  CS_FIN
};

enum escape_state {
  ESC_START = 1,
  ESC_CSI = 2,
  ESC_STR = 4, /* DCS, OSC, PM, APC */
  ESC_ALTCHARSET = 8,
  ESC_STR_END = 16, /* a final string was encountered */
  ESC_TEST = 32,    /* Enter in test mode */
  ESC_UTF8 = 64,
};

typedef struct {
  Glyph attr; /* current char attributes */
  int x;
  int y;
  char state;
} TCursor;

enum selection_op {
  SELECTION_CLEAR = 0, /* nothing selected */
  SELECTION_INIT,      /* marked a point */
  SELECTION_BEGIN,     /* started a selection */
  SELECTION_CONT,      /* continued selection */
  SELECTION_DONE       /* selection put in CUT_BUFFER0 */
};

typedef struct {
  int row, col;
} SelPos;

typedef struct {
  int op;                /* enum selection_op */
  int clicks;            /* number of clicks */
  int rect;              /* rectangular selection */
  int screen;            /* screen the selection was made on */
  SelPos beg, end, mark; /* end is exclusive */
} Selection;

/* Internal representation of the screen */
typedef struct {
  int row;         /* nb row */
  int col;         /* nb col */
  Line *line;      /* screen */
  Line *alt;       /* alternate screen */
  Line *hist;      /* scrollback ring buffer (shared by both screens) */
  int histsize;    /* capacity of hist */
  int histn;       /* number of lines stored in hist */
  int histi;       /* index of the newest line in hist */
  int scr;         /* view offset: lines scrolled back into hist */
  int *dirty;      /* dirtyness of lines */
  TCursor c;       /* cursor */
  int ocx;         /* old cursor col */
  int ocy;         /* old cursor row */
  int top;         /* top    scroll limit */
  int bot;         /* bottom scroll limit */
  int mode;        /* terminal mode flags */
  int esc;         /* escape state flags */
  char trantbl[4]; /* charset table translation */
  int charset;     /* current charset */
  int icharset;    /* selected charset for sequence */
  int *tabs;
  Rune lastc; /* last printed char outside of sequence, 0 if control */
} Term;

/* CSI Escape sequence structs */
/* ESC '[' [[ [<priv>] <arg> [;]] <mode> [<mode>]] */
typedef struct {
  char buf[ESC_BUF_SIZ]; /* raw string */
  size_t len;            /* raw string length */
  char priv;
  int arg[ESC_ARG_SIZ];
  int narg; /* nb of args */
  char mode[2];
} CSIEscape;

/* STR Escape sequence structs */
/* ESC type [[ [<priv>] <arg> [;]] <mode>] ESC '\' */
typedef struct {
  char type;  /* ESC type ... */
  char *buf;  /* allocated raw string */
  size_t siz; /* allocation size */
  size_t len; /* raw string length */
  char *args[STR_ARG_SIZ];
  int narg; /* nb of args */
} STREscape;

static void execsh(char *, char **);
static void stty(char **);
static void sigchld(int);
static void ttywriteraw(const char *, size_t);

static void csidump(void);
static void csihandle(void);
static void csiparse(void);
static void csireset(void);
static void osc_color_response(int, int, int);
static int eschandle(uchar);
static void strdump(void);
static void strhandle(void);
static void strparse(void);
static void strreset(void);

static void tprinter(char *, size_t);
static void tdumpsel(void);
static void tdumpline(int);
static void tdump(void);
static void tclearregion(int, int, int, int);
static void tcursor(int);
static void tdeletechar(int);
static void tdeleteline(int);
static void tinsertblank(int);
static void tinsertblankline(int);
static void tmoveto(int, int);
static void tmoveato(int, int);
static void tnewline(int);
static void tputtab(int);
static void tputtabht(int, int);
static void tuntab(Line, int);
void tsetextshift(int);
void textreset(void);
void extdecorate(Line, int);
int extcursor(int *, int *);
static void tputc(Rune);
static void treset(void);
static void tscrollup(int, int);
static void tscrolldown(int, int);
static void tsetattr(const int *, int);
static void tsetchar(Rune, const Glyph *, int, int);
static void tsetdirt(int, int);
static void tsetscroll(int, int);
static void tswapscreen(void);
static void tsetmode(int, int, const int *, int);
static int twrite(const char *, int, int);
static void tfulldirt(void);
static void tcontrolcode(uchar);
static void tdectest(char);
static void tdefutf8(char);
static int32_t tdefcolor(const int *, int *, int);
static void tdeftran(char);
static void tstrsequence(uchar);

static void drawregion(int, int, int, int);

static void selscroll(int, int, int);
static void selshift(int, int, int);
static void selclearspan(void);
static void selcheck(void);
static int selpatternextend(void);
static void histpush(Line *);
static void tzeroscroll(void);
static void tclearline(Line, int, int, Glyph);

static size_t utf8decode(const char *, Rune *, size_t);
static Rune utf8decodebyte(char, size_t *);
static char utf8encodebyte(Rune, size_t);
static size_t utf8validate(Rune *, size_t);

static char *base64dec(const char *);
static char base64dec_getc(const char **);

static ssize_t xwrite(int, const char *, size_t);

/* Globals */
static Term term;
static Selection sel;
static CSIEscape csiescseq;
static STREscape strescseq;
static int iofd = 1;
int ttysuspended; /* don't read from the tty (pty_ev_events (EV_NONE)) */
static int cmdfd;
static pid_t pid;

static const uchar utfbyte[UTF_SIZ + 1] = {0x80, 0, 0xC0, 0xE0, 0xF0};
static const uchar utfmask[UTF_SIZ + 1] = {0xC0, 0x80, 0xE0, 0xF0, 0xF8};
static const Rune utfmin[UTF_SIZ + 1] = {0, 0, 0x80, 0x800, 0x10000};
static const Rune utfmax[UTF_SIZ + 1] = {0x10FFFF, 0x7F, 0x7FF, 0xFFFF,
                                         0x10FFFF};

ssize_t
xwrite(int fd, const char *s, size_t len) {
  size_t aux = len;
  ssize_t r;

  while (len > 0) {
    r = write(fd, s, len);
    if (r < 0)
      return r;
    len -= r;
    s += r;
  }

  return aux;
}

void *
xmalloc(size_t len) {
  void *p;

  if (!(p = malloc(len)))
    die("malloc: %s\n", strerror(errno));

  return p;
}

void *
xrealloc(void *p, size_t len) {
  if ((p = realloc(p, len)) == NULL)
    die("realloc: %s\n", strerror(errno));

  return p;
}

char *
xstrdup(const char *s) {
  char *p;

  if ((p = strdup(s)) == NULL)
    die("strdup: %s\n", strerror(errno));

  return p;
}

size_t
utf8decode(const char *c, Rune *u, size_t clen) {
  size_t i, j, len, type;
  Rune udecoded;

  *u = UTF_INVALID;
  if (!clen)
    return 0;
  udecoded = utf8decodebyte(c[0], &len);
  if (!BETWEEN(len, 1, UTF_SIZ))
    return 1;
  for (i = 1, j = 1; i < clen && j < len; ++i, ++j) {
    udecoded = (udecoded << 6) | utf8decodebyte(c[i], &type);
    if (type != 0)
      return j;
  }
  if (j < len)
    return 0;
  *u = udecoded;
  utf8validate(u, len);

  return len;
}

Rune
utf8decodebyte(char c, size_t *i) {
  for (*i = 0; *i < LEN(utfmask); ++(*i))
    if (((uchar)c & utfmask[*i]) == utfbyte[*i])
      return (uchar)c & ~utfmask[*i];

  return 0;
}

size_t
utf8encode(Rune u, char *c) {
  size_t len, i;

  len = utf8validate(&u, 0);
  if (len > UTF_SIZ)
    return 0;

  for (i = len - 1; i != 0; --i) {
    c[i] = utf8encodebyte(u, 0);
    u >>= 6;
  }
  c[0] = utf8encodebyte(u, len);

  return len;
}

char
utf8encodebyte(Rune u, size_t i) {
  return utfbyte[i] | (u & ~utfmask[i]);
}

size_t
utf8validate(Rune *u, size_t i) {
  if (!BETWEEN(*u, utfmin[i], utfmax[i]) || BETWEEN(*u, 0xD800, 0xDFFF))
    *u = UTF_INVALID;
  for (i = 1; *u > utfmax[i]; ++i)
    ;

  return i;
}

char
base64dec_getc(const char **src) {
  while (**src && !isprint((unsigned char)**src))
    (*src)++;
  return **src ? *((*src)++) : '='; /* emulate padding if string ends */
}

char *
base64dec(const char *src) {
  size_t in_len = strlen(src);
  char *result, *dst;
  static const char base64_digits[256] = {
    [43] = 62, 0,  0,  0,  63, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 0,
    0,         0,  -1, 0,  0,  0,  0,  1,  2,  3,  4,  5,  6,  7,  8,  9,
    10,        11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25,
    0,         0,  0,  0,  0,  0,  26, 27, 28, 29, 30, 31, 32, 33, 34, 35,
    36,        37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51};

  if (in_len % 4)
    in_len += 4 - (in_len % 4);
  result = dst = xmalloc(in_len / 4 * 3 + 1);
  while (*src) {
    int a = base64_digits[(unsigned char)base64dec_getc(&src)];
    int b = base64_digits[(unsigned char)base64dec_getc(&src)];
    int c = base64_digits[(unsigned char)base64dec_getc(&src)];
    int d = base64_digits[(unsigned char)base64dec_getc(&src)];

    /* invalid input. 'a' can be -1, e.g. if src is "\n" (c-str) */
    if (a == -1 || b == -1)
      break;

    *dst++ = (a << 2) | ((b & 0x30) >> 4);
    if (c == -1)
      break;
    *dst++ = ((b & 0x0f) << 4) | ((c & 0x3c) >> 2);
    if (d == -1)
      break;
    *dst++ = ((c & 0x03) << 6) | d;
  }
  *dst = '\0';
  return result;
}

/*
 * Selection, ported from rxvt-unicode (screen.C) so that clicking, dragging,
 * extending and copying behave exactly like urxvt. All rows are absolute:
 * negative rows are scrollback lines, 0..term.row-1 are screen lines.
 */
#define ROWCOL_IS_AFTER(X, Y)                                                  \
  ((X).row > (Y).row || ((X).row == (Y).row && (X).col > (Y).col))
#define ROWCOL_IS_BEFORE(X, Y)                                                 \
  ((X).row < (Y).row || ((X).row == (Y).row && (X).col < (Y).col))
#define NOCHAR(g) ((g).mode & (ATTR_WDUMMY | ATTR_TABPAD | ATTR_IMAGE))

void
selinit(void) {
  memset(&sel, 0, sizeof(sel));
  sel.op = SELECTION_CLEAR;
}

/* urxvt's line_t::l: number of used columns of a line */
int
tlinelen(int y) {
  int i = term.col;
  Line line;

  if (y < -term.histn || y >= term.row)
    return 0;
  line = TLINE(y);
  if (line[i - 1].mode & ATTR_WRAP)
    return i;
  while (i > 0 && !(line[i - 1].mode & (ATTR_SET | ATTR_WDUMMY | ATTR_TABPAD)))
    --i;
  return i;
}

/* urxvt's line_t::is_longer: line continues on the next row */
int
tlinewrapped(int y) {
  if (y < -term.histn || y >= term.row)
    return 0;
  return (TLINE(y)[term.col - 1].mode & ATTR_WRAP) != 0;
}

static void
selclearspan(void) {
  /* CLEAR_SELECTION: forget the highlighted span, keep the mark */
  if (sel.op)
    tfulldirt();
  sel.beg.row = sel.beg.col = sel.end.row = sel.end.col = 0;
}

void
selclear(void) {
  /* CLEAR_ALL_SELECTION and forget about the selection */
  if (sel.op)
    tfulldirt();
  sel.beg.row = sel.beg.col = sel.end.row = sel.end.col = 0;
  sel.mark.row = sel.mark.col = 0;
  sel.op = SELECTION_CLEAR;
}

static void
selcheck(void) {
  if (!sel.op)
    return;
  if (!BETWEEN(sel.beg.row, -term.histn, term.row - 1) ||
      !BETWEEN(sel.mark.row, -term.histn, term.row - 1) ||
      !BETWEEN(sel.end.row, -term.histn, term.row))
    selclear();
}

static void
selchanged(void) {
  while (sel.beg.col < tlinelen(sel.beg.row) &&
         NOCHAR(TLINE(sel.beg.row)[sel.beg.col]))
    ++sel.beg.col;
  if (sel.end.row < term.row) {
    while (sel.end.col < tlinelen(sel.end.row) &&
           NOCHAR(TLINE(sel.end.row)[sel.end.col]))
      ++sel.end.col;
  }
  tfulldirt();
}

int
selected(int x, int y) {
  if (!sel.op || sel.screen != IS_SET(MODE_ALTSCREEN))
    return 0;

  if (sel.rect) {
    return BETWEEN(y, sel.beg.row, sel.end.row) && x >= sel.beg.col &&
           x < sel.end.col;
  }

  if (y < sel.beg.row || y > sel.end.row)
    return 0;
  if (y == sel.beg.row && x < sel.beg.col)
    return 0;
  if (y == sel.end.row && x >= sel.end.col)
    return 0;
  return 1;
}

static void
selstartcr(int col, int row) {
  sel.mark.row = row - term.scr;
  sel.mark.col = col;
  LIMIT(sel.mark.row, -term.histn, term.row - 1);
  LIMIT(sel.mark.col, 0, term.col - 1);

  while (sel.mark.col > 0 && NOCHAR(TLINE(sel.mark.row)[sel.mark.col]))
    --sel.mark.col;

  if (sel.op) {
    /* clear the old selection */
    sel.beg = sel.end = sel.mark;
  }

  sel.op = SELECTION_INIT;
  sel.screen = IS_SET(MODE_ALTSCREEN);
  tfulldirt();
}

static int
seldelimclass(Rune u) {
  if (iswspace(u))
    return 2;
  return u <= 0xff && u && strchr(cutchars, u) != NULL;
}

static void
seldelimword(int up, SelPos *mark, SelPos *ret) {
  int col, row, dirnadd, tcol, trow, w1;
  SelPos bound;
  Line l;

  if (up) {
    bound.row = -term.histn - 1;
    bound.col = 0;
    dirnadd = -1;
  } else {
    bound.row = term.row;
    bound.col = term.col - 1;
    dirnadd = 1;
  }

  row = mark->row;
  col = MAX(mark->col, 0);
  LIMIT(col, 0, term.col - 1);

  l = TLINE(row);
  w1 = seldelimclass(l[col].u);

  for (;;) {
    for (; col != bound.col; col += dirnadd) {
      if (NOCHAR(l[col + dirnadd]))
        continue;
      if (seldelimclass(l[col + dirnadd].u) != w1)
        break;
    }

    if (col == bound.col && row != bound.row) {
      if (tlinewrapped(row - (up ? 1 : 0))) {
        trow = row + dirnadd;
        tcol = up ? term.col - 1 : 0;

        if (trow < -term.histn || trow >= term.row)
          break;
        if (seldelimclass(TLINE(trow)[tcol].u) != w1)
          break;

        row = trow;
        col = tcol;
        l = TLINE(row);
        continue;
      }
    }
    break;
  }

  if (!up)
    col++; /* put us on one past the end */

  ret->row = row;
  ret->col = col;
}

static void
selextendcr(int col, int row, int button3, int buttonpress, int clickchange) {
  SelPos pos;
  int closeleft = 0;

  switch (sel.op) {
  case SELECTION_INIT:
    sel.beg.row = sel.beg.col = sel.end.row = sel.end.col = 0;
    sel.op = SELECTION_BEGIN;
    /* FALLTHROUGH */
  case SELECTION_BEGIN:
    if (row != sel.mark.row || col != sel.mark.col || (!button3 && buttonpress))
      sel.op = SELECTION_CONT;
    break;
  case SELECTION_DONE:
    sel.op = SELECTION_CONT;
    /* FALLTHROUGH */
  case SELECTION_CONT:
    break;
  case SELECTION_CLEAR:
    selstartcr(col, row);
    /* FALLTHROUGH */
  default:
    return;
  }

  if (sel.beg.col == sel.end.col && sel.beg.col != sel.mark.col &&
      sel.beg.row == sel.end.row && sel.beg.row != sel.mark.row)
    sel.beg = sel.end = sel.mark;

  pos.col = col;
  pos.row = row - term.scr;

  if (button3 && buttonpress) {
    /* button3 press: extend at whichever edge we are closest to */
    if (ROWCOL_IS_BEFORE(pos, sel.beg) ||
        (!ROWCOL_IS_AFTER(pos, sel.end) &&
         ((pos.col - sel.beg.col) + (pos.row - sel.beg.row) * term.col) <
           ((sel.end.col - pos.col) + (sel.end.row - pos.row) * term.col)))
      closeleft = 1;

    if (closeleft) {
      sel.beg = pos;
      sel.mark.row = sel.end.row;
      sel.mark.col = sel.end.col - (sel.clicks == 2);
    } else {
      sel.end = pos;
      sel.mark = sel.beg;
    }
  } else {
    /* button1 drag or button3 drag */
    if (ROWCOL_IS_AFTER(sel.mark, pos)) {
      if (sel.mark.row == sel.end.row && sel.mark.col == sel.end.col &&
          clickchange && sel.clicks == 2)
        sel.mark.col--;

      sel.beg = pos;
      sel.end.row = sel.mark.row;
      sel.end.col = sel.mark.col + (sel.clicks == 2);
    } else {
      sel.beg = sel.mark;
      sel.end = pos;
    }
  }

  if (sel.clicks == 1) {
    if (sel.beg.col > tlinelen(sel.beg.row) && !tlinewrapped(sel.beg.row) &&
        !sel.rect)
      sel.beg.col = term.col;
    if (sel.end.col > tlinelen(sel.end.row) && !tlinewrapped(sel.end.row) &&
        !sel.rect)
      sel.end.col = term.col;
  } else if (sel.clicks == 2) {
    if (ROWCOL_IS_AFTER(sel.end, sel.beg))
      sel.end.col--;
    seldelimword(1, &sel.beg, &sel.beg);
    seldelimword(0, &sel.end, &sel.end);
  } else if (sel.clicks == 3) {
    if (ROWCOL_IS_AFTER(sel.mark, sel.beg))
      sel.mark.col++;

    sel.beg.col = 0;
    sel.end.col = term.col;

    /* select a complete logical line */
    while (sel.beg.row > -term.histn && tlinewrapped(sel.beg.row - 1))
      sel.beg.row--;
    while (sel.end.row < term.row && tlinewrapped(sel.end.row))
      sel.end.row++;
  }

  if (button3 && buttonpress) {
    /* mark may need to be changed */
    if (closeleft) {
      sel.mark.row = sel.end.row;
      sel.mark.col = sel.end.col - (sel.clicks == 2);
    } else {
      sel.mark = sel.beg;
    }
  }

  if (sel.rect && sel.beg.col > sel.end.col) {
    col = sel.beg.col;
    sel.beg.col = sel.end.col;
    sel.end.col = col;
  }

  selchanged();
}

/*
 * Mark or select text based upon number of clicks: 1, 2, or 3
 * Returns the click count that should be remembered by the caller
 * (the "selection" extension resets it to 1 after extending).
 */
int
selclick(int clicks, int col, int row, int rect) {
  clicks = ((clicks - 1) % 3) + 1;
  sel.clicks = clicks;
  sel.rect = rect;

  if (clicks == 2 && !sel.rect && selpatternextend()) {
    sel.screen = IS_SET(MODE_ALTSCREEN);
    sel.op = SELECTION_CONT;
    return 1;
  }

  selstartcr(col, row);

  if (clicks == 2 || clicks == 3)
    selextendcr(sel.mark.col, sel.mark.row + term.scr, 0, 1, 0);

  return clicks;
}

/*
 * Extend the selection to the specified col/row (view coordinates)
 * flag == 0 ==> button 1 drag
 * flag == 1 ==> button 3 press
 * flag == 2 ==> button 3 motion
 */
void
selextend(int col, int row, int flag) {
  LIMIT(col, 0, term.col);
  LIMIT(row, 0, term.row - 1);

  /*
   * If we're selecting characters (single click) then we must check
   * first if we are at the same place as the original mark. If we are
   * then select nothing.
   */
  if ((sel.clicks % 3) == 1 && !flag && col == sel.mark.col &&
      row == sel.mark.row + term.scr) {
    sel.beg.row = sel.end.row = 0;
    sel.beg.col = sel.end.col = 0;
    sel.clicks = 4;
    tfulldirt();
    return;
  }

  if (sel.clicks == 4)
    sel.clicks = 1;

  selextendcr(col, row, !!flag, flag == 1, 0);
}

/* double click on button 3 when already selected */
void
selrotate(int col, int row) {
  sel.clicks = sel.clicks % 3 + 1;
  selextendcr(col, row, 1, 0, 1);
}

/* the selection is being dragged and button 1 was released */
int
selmakeready(void) {
  switch (sel.op) {
  case SELECTION_CONT:
    break;
  case SELECTION_INIT:
    sel.beg.row = sel.beg.col = sel.end.row = sel.end.col = 0;
    /* FALLTHROUGH */
  case SELECTION_BEGIN:
    sel.op = SELECTION_DONE;
    /* FALLTHROUGH */
  default:
    return 0;
  }

  sel.op = SELECTION_DONE;

  if (sel.clicks == 4)
    return 0; /* nothing selected, go away */
  return 1;
}

/* text of the span [beg, end), urxvt style */
static char *
gettext(SelPos beg, SelPos end, int rect) {
  char *str, *ptr;
  int row, col, endcol, size;
  Line l;

  if (end.row < beg.row)
    return NULL;

  size = (end.row - beg.row + 1) * (term.col + 1) * UTF_SIZ + 1;
  ptr = str = xmalloc(size);

  col = beg.col;
  for (row = beg.row; row <= end.row; row++, col = 0) {
    if (rect) {
      col = beg.col;
      endcol = end.col;
    } else {
      endcol = tlinelen(row);
    }
    col = MAX(col, 0);
    if (row == end.row)
      endcol = MIN(endcol, end.col);

    if (row < term.row && row >= -term.histn) {
      l = TLINE(row);
      for (; col < endcol && col < term.col; col++) {
        if (NOCHAR(l[col]))
          continue;
        ptr += utf8encode(l[col].u, ptr);
      }
    }

    if (rect) {
      while (ptr > str && ptr[-1] != '\n' &&
             (ptr[-1] == ' ' || ptr[-1] == '\t'))
        --ptr;
      *ptr++ = '\n';
    } else if (!tlinewrapped(row) && (row != end.row || endcol != end.col) &&
               (row != beg.row || beg.col < term.col)) {
      *ptr++ = '\n';
    }
  }
  *ptr = '\0';

  if (ptr == str) {
    free(str);
    return NULL;
  }
  return str;
}

char *
getsel(void) {
  if (!sel.op)
    return NULL;
  return gettext(sel.beg, sel.end, sel.rect);
}

/* programmatic selection (used by the extensions), absolute rows */
void
selset(int brow, int bcol, int erow, int ecol, int rect) {
  sel.op = SELECTION_DONE;
  sel.screen = IS_SET(MODE_ALTSCREEN);
  sel.rect = rect;
  sel.clicks = 1;
  sel.beg.row = brow;
  sel.beg.col = bcol;
  sel.end.row = erow;
  sel.end.col = ecol;
  sel.mark = sel.beg;
  tfulldirt();
}

/* selection rows move when lines are pushed into the scrollback */
static void
selshift(int top, int bot, int n) {
  if (!sel.op || sel.screen != IS_SET(MODE_ALTSCREEN))
    return;
  if (sel.beg.row <= bot) {
    sel.beg.row -= n;
    sel.end.row -= n;
    sel.mark.row -= n;
    selcheck();
  }
}

void
die(const char *errstr, ...) {
  va_list ap;

  va_start(ap, errstr);
  vfprintf(stderr, errstr, ap);
  va_end(ap);
  exit(1);
}

void
execsh(char *cmd, char **args) {
  char *sh, *prog, *arg;
  const struct passwd *pw;

  errno = 0;
  if ((pw = getpwuid(getuid())) == NULL) {
    if (errno)
      die("getpwuid: %s\n", strerror(errno));
    else
      die("who are you?\n");
  }

  if ((sh = getenv("SHELL")) == NULL)
    sh = (pw->pw_shell[0]) ? pw->pw_shell : cmd;

  if (args) {
    prog = args[0];
    arg = NULL;
  } else if (scroll) {
    prog = scroll;
    arg = utmp ? utmp : sh;
  } else if (utmp) {
    prog = utmp;
    arg = NULL;
  } else {
    prog = sh;
    arg = NULL;
  }
  DEFAULT(args, ((char *[]){prog, arg, NULL}));

  unsetenv("COLUMNS");
  unsetenv("LINES");
  unsetenv("TERMCAP");
  setenv("LOGNAME", pw->pw_name, 1);
  setenv("USER", pw->pw_name, 1);
  setenv("SHELL", sh, 1);
  setenv("HOME", pw->pw_dir, 1);
  setenv("TERM", termname, 1);

  signal(SIGCHLD, SIG_DFL);
  signal(SIGHUP, SIG_DFL);
  signal(SIGINT, SIG_DFL);
  signal(SIGQUIT, SIG_DFL);
  signal(SIGTERM, SIG_DFL);
  signal(SIGALRM, SIG_DFL);

  execvp(prog, args);
  _exit(1);
}

void
sigchld(int a) {
  int stat, olderrno;
  pid_t p;

  olderrno = errno;
  do {
    p = waitpid(pid, &stat, WNOHANG);
  } while (p < 0 && errno == EINTR);

  if (p < 0)
    _exit(1);

  if (pid != p) {
    errno = olderrno;
    return;
  }

  if ((WIFEXITED(stat) && WEXITSTATUS(stat)) || WIFSIGNALED(stat))
    _exit(1);
  _exit(0);
}

void
stty(char **args) {
  char cmd[_POSIX_ARG_MAX], **p, *q, *s;
  size_t n, siz;

  if ((n = strlen(stty_args)) > sizeof(cmd) - 1)
    die("incorrect stty parameters\n");
  memcpy(cmd, stty_args, n);
  q = cmd + n;
  siz = sizeof(cmd) - n;
  for (p = args; p && (s = *p); ++p) {
    if ((n = strlen(s)) > siz - 1)
      die("stty parameter length too long\n");
    *q++ = ' ';
    memcpy(q, s, n);
    q += n;
    siz -= n + 1;
  }
  *q = '\0';
  if (system(cmd) != 0)
    perror("Couldn't call stty");
}

int
ttynew(const char *line, char *cmd, const char *out, char **args) {
  int m, s;

  if (out) {
    term.mode |= MODE_PRINT;
    iofd = (!strcmp(out, "-")) ? 1 : open(out, O_WRONLY | O_CREAT, 0666);
    if (iofd < 0) {
      fprintf(stderr, "Error opening %s:%s\n", out, strerror(errno));
    }
  }

  if (line) {
    if ((cmdfd = open(line, O_RDWR)) < 0)
      die("open line '%s' failed: %s\n", line, strerror(errno));
    dup2(cmdfd, 0);
    stty(args);
    return cmdfd;
  }

  /* seems to work fine on linux, openbsd and freebsd */
  if (openpty(&m, &s, NULL, NULL, NULL) < 0)
    die("openpty failed: %s\n", strerror(errno));

  switch (pid = fork()) {
  case -1:
    die("fork failed: %s\n", strerror(errno));
    break;
  case 0:
    close(iofd);
    close(m);
    setsid(); /* create a new process group */
    dup2(s, 0);
    dup2(s, 1);
    dup2(s, 2);
    if (ioctl(s, TIOCSCTTY, NULL) < 0)
      die("ioctl TIOCSCTTY failed: %s\n", strerror(errno));
    if (s > 2)
      close(s);
#ifdef __OpenBSD__
    if (pledge("stdio getpw proc exec", NULL) == -1)
      die("pledge\n");
#endif
    execsh(cmd, args);
    break;
  default:
#ifdef __OpenBSD__
    if (pledge("stdio rpath tty proc", NULL) == -1)
      die("pledge\n");
#endif
    close(s);
    cmdfd = m;
    signal(SIGCHLD, sigchld);
    break;
  }
  return cmdfd;
}

size_t
ttyread(void) {
  static char buf[BUFSIZ];
  static int buflen = 0;
  int ret, written;

  /* append read bytes to unprocessed bytes */
  ret = read(cmdfd, buf + buflen, LEN(buf) - buflen);

  switch (ret) {
  case 0:
    exit(0);
  case -1:
    die("couldn't read from shell: %s\n", strerror(errno));
  default:
    buflen += ret;
    written = twrite(buf, buflen, 0);
    buflen -= written;
    /* keep any incomplete UTF-8 byte sequence for the next call */
    if (buflen > 0)
      memmove(buf, buf + written, buflen);
    return ret;
  }
}

void
ttywrite(const char *s, size_t n, int may_echo) {
  const char *next;

  /* the tt_write hooks of the extensions */
  if (extttywrite(s, n))
    return;

  if (may_echo && IS_SET(MODE_ECHO))
    twrite(s, n, 1);

  if (!IS_SET(MODE_CRLF)) {
    ttywriteraw(s, n);
    return;
  }

  /* This is similar to how the kernel handles ONLCR for ttys */
  while (n > 0) {
    if (*s == '\r') {
      next = s + 1;
      ttywriteraw("\r\n", 2);
    } else {
      next = memchr(s, '\r', n);
      DEFAULT(next, s + n);
      ttywriteraw(s, next - s);
    }
    n -= next - s;
    s = next;
  }
}

void
ttywriteraw(const char *s, size_t n) {
  fd_set wfd, rfd;
  ssize_t r;
  size_t lim = 256;

  /*
   * Remember that we are using a pty, which might be a modem line.
   * Writing too much will clog the line. That's why we are doing this
   * dance.
   * FIXME: Migrate the world to Plan 9.
   */
  while (n > 0) {
    FD_ZERO(&wfd);
    FD_ZERO(&rfd);
    FD_SET(cmdfd, &wfd);
    FD_SET(cmdfd, &rfd);

    /* Check if we can write. */
    if (pselect(cmdfd + 1, &rfd, &wfd, NULL, NULL, NULL) < 0) {
      if (errno == EINTR)
        continue;
      die("select failed: %s\n", strerror(errno));
    }
    if (FD_ISSET(cmdfd, &wfd)) {
      /*
       * Only write the bytes written by ttywrite() or the
       * default of 256. This seems to be a reasonable value
       * for a serial line. Bigger values might clog the I/O.
       */
      if ((r = write(cmdfd, s, (n < lim) ? n : lim)) < 0)
        goto write_error;
      if (r < n) {
        /*
         * We weren't able to write out everything.
         * This means the buffer is getting full
         * again. Empty it.
         */
        if (n < lim)
          lim = ttyread();
        n -= r;
        s += r;
      } else {
        /* All bytes have been written. */
        break;
      }
    }
    if (FD_ISSET(cmdfd, &rfd))
      lim = ttyread();
  }
  return;

write_error:
  die("write error on tty: %s\n", strerror(errno));
}

void
ttyresize(int tw, int th) {
  struct winsize w;

  w.ws_row = term.row;
  w.ws_col = term.col;
  w.ws_xpixel = tw;
  w.ws_ypixel = th;
  if (ioctl(cmdfd, TIOCSWINSZ, &w) < 0)
    fprintf(stderr, "Couldn't set window size: %s\n", strerror(errno));
}

void
ttyhangup(void) {
  /* Send SIGHUP to shell */
  kill(pid, SIGHUP);
}

int
tattrset(int attr) {
  int i, j;

  for (i = 0; i < term.row; i++) {
    for (j = 0; j < term.col; j++) {
      if (VLINE(i)[j].mode & attr)
        return 1;
    }
  }

  return 0;
}

void
tsetdirt(int top, int bot) {
  int i;

  if (term.row <= 0)
    return;

  LIMIT(top, 0, term.row - 1);
  LIMIT(bot, 0, term.row - 1);

  for (i = top; i <= bot; i++)
    term.dirty[i] = 1;
}

void
tsetdirtattr(int attr) {
  int i, j;
  Line l;

  for (i = 0; i < term.row; i++) {
    l = VLINE(i);
    for (j = 0; j < term.col; j++) {
      if (l[j].mode & attr) {
        tsetdirt(i, i);
        break;
      }
    }
  }
}

void
tfulldirt(void) {
  tsetdirt(0, term.row - 1);
}

static TCursor savedc[2]; /* DECSC per screen */

void
tcursor(int mode) {
  TCursor *c = savedc;
  int alt = IS_SET(MODE_ALTSCREEN);

  if (mode == CURSOR_SAVE) {
    c[alt] = term.c;
  } else if (mode == CURSOR_LOAD) {
    term.c = c[alt];
    tmoveto(c[alt].x, c[alt].y);
  }
}

void
treset(void) {
  uint i;

  term.c = (TCursor){{.mode = ATTR_NULL, .fg = defaultfg, .bg = defaultbg},
                     .x = 0,
                     .y = 0,
                     .state = CURSOR_DEFAULT};

  memset(term.tabs, 0, term.col * sizeof(*term.tabs));
  for (i = tabspaces; i < term.col; i += tabspaces)
    term.tabs[i] = 1;
  term.top = 0;
  term.bot = term.row - 1;
  term.mode = MODE_WRAP | MODE_UTF8;
  memset(term.trantbl, CS_USA, sizeof(term.trantbl));
  term.charset = 0;

  /* a full reset also forgets the scrollback, like urxvt */
  term.histn = 0;
  term.scr = 0;
  selclear();

  for (i = 0; i < 2; i++) {
    tmoveto(0, 0);
    tcursor(CURSOR_SAVE);
    tclearregion(0, 0, term.col - 1, term.row - 1);
    tswapscreen();
  }
}

void
tnew(int col, int row) {
  term = (Term){.c = {.attr = {.fg = defaultfg, .bg = defaultbg}}};
  term.histsize = MAX(savelines, 0);
  if (term.histsize)
    term.hist = calloc(term.histsize, sizeof(Line));
  tresize(col, row);
  treset();
}

void
tswapscreen(void) {
  Line *tmp = term.line;

  term.line = term.alt;
  term.alt = tmp;
  term.mode ^= MODE_ALTSCREEN;
  term.scr = 0;
  tfulldirt();
}

void
tclearline(Line l, int x1, int x2, Glyph attr) {
  int x;

  for (x = x1; x < x2; x++) {
    l[x].fg = attr.fg;
    l[x].bg = attr.bg;
    l[x].mode = 0;
    l[x].u = ' ';
  }
}

/* move a screen line into the scrollback, *l receives a recycled line */
void
histpush(Line *l) {
  Line old;

  term.histi = (term.histi + 1) % term.histsize;
  old = term.hist[term.histi];
  term.hist[term.histi] = *l;
  if (!old)
    old = xmalloc(term.col * sizeof(Glyph));
  *l = old;
  if (term.histn < term.histsize)
    term.histn++;
}

/* scrollTtyOutput: jump to the bottom on terminal output */
void
tzeroscroll(void) {
  if (term.scr && scrollttyoutput && !ttysuspended) {
    term.scr = 0;
    tfulldirt();
  }
}

void
kscrollto(int n) {
  /* the scrollback belongs to the primary screen */
  if (IS_SET(MODE_ALTSCREEN))
    n = 0;
  LIMIT(n, 0, term.histn);
  if (n == term.scr)
    return;
  term.scr = n;
  tfulldirt();
}

int
kscroll(int n) {
  int old = term.scr;

  kscrollto(term.scr + n);
  return term.scr != old;
}

void
kscrollup(const Arg *a) {
  int n = a->i;

  if (n < 0)
    n = MAX(term.row + n, 1);
  kscroll(n);
}

void
kscrolldown(const Arg *a) {
  int n = a->i;

  if (n < 0)
    n = MAX(term.row + n, 1);
  kscroll(-n);
}

int
tiscrlf(void) {
  return IS_SET(MODE_CRLF);
}

int
tisrows(void) {
  return term.row;
}

int
tiscols(void) {
  return term.col;
}

/* "command:" keysym actions: as if received from the tty */
void
twriteinput(const char *s, size_t n) {
  twrite(s, n, 0);
}

void
selsetrect(int rect) {
  sel.rect = rect;
}

/* CLEAR_SELECTION, e.g. when somebody else took the selection */
void
selhide(void) {
  selclearspan();
}

int
tisaltscreen(void) {
  return IS_SET(MODE_ALTSCREEN);
}

int
tscrolloffset(void) {
  return term.scr;
}

int
thistlen(void) {
  return term.histn;
}

void
tscrolldown(int orig, int n) {
  int i;
  Line temp;

  LIMIT(n, 0, term.bot - orig + 1);
  if (n <= 0)
    return;

  selscroll(orig, term.bot, -n);

  /* sever the line above the region and the bottommost line */
  if (orig > 0)
    term.line[orig - 1][term.col - 1].mode &= ~ATTR_WRAP;

  tsetdirt(orig, term.bot - n);
  tclearregion(0, term.bot - n + 1, term.col - 1, term.bot);

  for (i = term.bot; i >= orig + n; i--) {
    temp = term.line[i];
    term.line[i] = term.line[i - n];
    term.line[i - n] = temp;
  }
  term.line[term.bot][term.col - 1].mode &= ~ATTR_WRAP;
}

void
tscrollup(int orig, int n) {
  int i;
  Line temp;

  LIMIT(n, 0, term.bot - orig + 1);
  if (n <= 0)
    return;

  /* sever bottommost line */
  term.line[term.bot][term.col - 1].mode &= ~ATTR_WRAP;

  if (orig == 0 && term.histsize > 0 &&
      (!IS_SET(MODE_ALTSCREEN) || secondaryscroll)) {
    /*
     * urxvt saves lines scrolled off the top of the screen
     * into the scrollback, even with a scroll region that does
     * not extend to the bottom of the screen.
     */
    for (i = 0; i < n; i++)
      histpush(&term.line[i]);
    for (i = 0; i < n; i++)
      tclearline(term.line[i], 0, term.col, term.c.attr);
    selshift(orig, term.bot, n);
    tsetextshift(n);
    if (term.scr) {
      if (scrollwithbuffer && term.scr != term.histn)
        term.scr += n;
      LIMIT(term.scr, 0, term.histn);
    }
  } else {
    selscroll(orig, term.bot, n);
    /* sever line above scroll region */
    if (orig > 0)
      term.line[orig - 1][term.col - 1].mode &= ~ATTR_WRAP;
    for (i = orig; i < orig + n; i++)
      tclearline(term.line[i], 0, term.col, term.c.attr);
  }
  tsetdirt(orig, term.bot);

  for (i = orig; i <= term.bot - n; i++) {
    temp = term.line[i];
    term.line[i] = term.line[i + n];
    term.line[i + n] = temp;
  }
  if (term.scr)
    tfulldirt();
}

/* selection handling for scrolls that don't touch the scrollback */
void
selscroll(int row1, int row2, int count) {
  if (!sel.op || sel.screen != IS_SET(MODE_ALTSCREEN))
    return;

  if ((sel.beg.row < row1 && sel.end.row > row1) ||
      (sel.beg.row < row2 && sel.end.row > row2) ||
      (sel.beg.row - count < row1 && sel.beg.row >= row1) ||
      (sel.beg.row - count > row2 && sel.beg.row <= row2) ||
      (sel.end.row - count < row1 && sel.end.row >= row1) ||
      (sel.end.row - count > row2 && sel.end.row <= row2)) {
    selclear();
  } else if (sel.end.row >= row1 && sel.end.row <= row2) {
    /* move selected region too */
    sel.beg.row -= count;
    sel.end.row -= count;
    sel.mark.row -= count;
    selcheck();
    tfulldirt();
  }
}

void
tnewline(int first_col) {
  int y = term.c.y;

  if (y == term.bot) {
    tscrollup(term.top, 1);
  } else {
    y++;
  }
  tmoveto(first_col ? 0 : term.c.x, y);
}

void
csiparse(void) {
  char *p = csiescseq.buf, *np;
  long int v;
  int sep = ';'; /* colon or semi-colon, but not both */

  csiescseq.narg = 0;
  if (*p == '?') {
    csiescseq.priv = 1;
    p++;
  } else if (*p == '>') {
    csiescseq.priv = 2;
    p++;
  }

  csiescseq.buf[csiescseq.len] = '\0';
  while (p < csiescseq.buf + csiescseq.len) {
    np = NULL;
    v = strtol(p, &np, 10);
    if (np == p)
      v = 0;
    if (v == LONG_MAX || v == LONG_MIN)
      v = -1;
    csiescseq.arg[csiescseq.narg++] = v;
    p = np;
    if (sep == ';' && *p == ':')
      sep = ':'; /* allow override to colon once */
    if (*p != sep || csiescseq.narg == ESC_ARG_SIZ)
      break;
    p++;
  }
  csiescseq.mode[0] = *p++;
  csiescseq.mode[1] = (p < csiescseq.buf + csiescseq.len) ? *p : '\0';
}

/* for absolute user moves, when decom is set */
void
tmoveato(int x, int y) {
  tmoveto(x, y + ((term.c.state & CURSOR_ORIGIN) ? term.top : 0));
}

void
tmoveto(int x, int y) {
  int miny, maxy;

  if (term.c.state & CURSOR_ORIGIN) {
    miny = term.top;
    maxy = term.bot;
  } else {
    miny = 0;
    maxy = term.row - 1;
  }
  term.c.state &= ~CURSOR_WRAPNEXT;
  term.c.x = LIMIT(x, 0, term.col - 1);
  term.c.y = LIMIT(y, miny, maxy);
  tzeroscroll();
}

void
tsetchar(Rune u, const Glyph *attr, int x, int y) {
  static const char *vt100_0[62] = {
    /* 0x41 - 0x7e */
    "↑", "↓", "→", "←", "█", "▚", "☃",      /* A - G */
    0,   0,   0,   0,   0,   0,   0,   0,   /* H - O */
    0,   0,   0,   0,   0,   0,   0,   0,   /* P - W */
    0,   0,   0,   0,   0,   0,   0,   " ", /* X - _ */
    "◆", "▒", "␉", "␌", "␍", "␊", "°", "±", /* ` - g */
    "␤", "␋", "┘", "┐", "┌", "└", "┼", "⎺", /* h - o */
    "⎻", "─", "⎼", "⎽", "├", "┤", "┴", "┬", /* p - w */
    "│", "≤", "≥", "π", "≠", "£", "·",      /* x - ~ */
  };

  /*
   * The table is proudly stolen from rxvt.
   */
  if (term.trantbl[term.charset] == CS_GRAPHIC0 && BETWEEN(u, 0x41, 0x7e) &&
      vt100_0[u - 0x41])
    utf8decode(vt100_0[u - 0x41], &u, UTF_SIZ);

  if ((term.line[y][x].mode & ATTR_TABPAD) || term.line[y][x].u == '\t')
    tuntab(term.line[y], x);

  if (term.line[y][x].mode & ATTR_WIDE) {
    if (x + 1 < term.col) {
      term.line[y][x + 1].u = ' ';
      term.line[y][x + 1].mode &= ~ATTR_WDUMMY;
    }
  } else if (term.line[y][x].mode & ATTR_WDUMMY) {
    if (x > 0) {
      term.line[y][x - 1].u = ' ';
      term.line[y][x - 1].mode &= ~ATTR_WIDE;
    }
  }

  term.dirty[y] = 1;
  term.line[y][x] = *attr;
  term.line[y][x].u = u;
  term.line[y][x].mode |= ATTR_SET;
}

/* a stored tab gets overwritten: turn it back into plain spaces */
void
tuntab(Line l, int x) {
  while (x > 0 && (l[x].mode & ATTR_TABPAD))
    x--;
  if (l[x].u == '\t')
    l[x].u = ' ';
  for (x++; x < term.col && (l[x].mode & ATTR_TABPAD); x++)
    l[x].mode &= ~ATTR_TABPAD;
}

void
tclearregion(int x1, int y1, int x2, int y2) {
  int x, y, temp;
  Glyph *gp;

  if (x1 > x2)
    temp = x1, x1 = x2, x2 = temp;
  if (y1 > y2)
    temp = y1, y1 = y2, y2 = temp;

  LIMIT(x1, 0, term.col - 1);
  LIMIT(x2, 0, term.col - 1);
  LIMIT(y1, 0, term.row - 1);
  LIMIT(y2, 0, term.row - 1);

  tzeroscroll();
  for (y = y1; y <= y2; y++) {
    term.dirty[y] = 1;
    for (x = x1; x <= x2; x++) {
      gp = &term.line[y][x];
      if (selected(x, y))
        selclearspan();
      gp->fg = term.c.attr.fg;
      gp->bg = term.c.attr.bg;
      gp->mode = 0;
      gp->u = ' ';
    }
  }
}

void
tdeletechar(int n) {
  int dst, src, size;
  Glyph *line;

  LIMIT(n, 0, term.col - term.c.x);

  dst = term.c.x;
  src = term.c.x + n;
  size = term.col - src;
  line = term.line[term.c.y];

  if (selected(term.c.x, term.c.y) || selected(term.col - 1, term.c.y))
    selclearspan();
  memmove(&line[dst], &line[src], size * sizeof(Glyph));
  tclearregion(term.col - n, term.c.y, term.col - 1, term.c.y);
}

void
tinsertblank(int n) {
  int dst, src, size;
  Glyph *line;

  LIMIT(n, 0, term.col - term.c.x);

  dst = term.c.x + n;
  src = term.c.x;
  size = term.col - dst;
  line = term.line[term.c.y];

  if (selected(term.c.x, term.c.y) || selected(term.col - 1, term.c.y))
    selclearspan();
  memmove(&line[dst], &line[src], size * sizeof(Glyph));
  tclearregion(src, term.c.y, dst - 1, term.c.y);
}

void
tinsertblankline(int n) {
  tzeroscroll();
  if (BETWEEN(term.c.y, term.top, term.bot))
    tscrolldown(term.c.y, n);
}

void
tdeleteline(int n) {
  tzeroscroll();
  if (BETWEEN(term.c.y, term.top, term.bot))
    tscrollup(term.c.y, n);
}

int32_t
tdefcolor(const int *attr, int *npar, int l) {
  int32_t idx = -1;
  uint r, g, b;

  switch (attr[*npar + 1]) {
  case 2: /* direct color in RGB space */
    if (*npar + 4 >= l) {
      fprintf(stderr, "erresc(38): Incorrect number of parameters (%d)\n",
              *npar);
      break;
    }
    r = attr[*npar + 2];
    g = attr[*npar + 3];
    b = attr[*npar + 4];
    *npar += 4;
    if (!BETWEEN(r, 0, 255) || !BETWEEN(g, 0, 255) || !BETWEEN(b, 0, 255))
      fprintf(stderr, "erresc: bad rgb color (%u,%u,%u)\n", r, g, b);
    else
      idx = TRUECOLOR(r, g, b);
    break;
  case 5: /* indexed color */
    if (*npar + 2 >= l) {
      fprintf(stderr, "erresc(38): Incorrect number of parameters (%d)\n",
              *npar);
      break;
    }
    *npar += 2;
    if (!BETWEEN(attr[*npar], 0, 255))
      fprintf(stderr, "erresc: bad fgcolor %d\n", attr[*npar]);
    else
      idx = attr[*npar];
    break;
  case 0: /* implemented defined (only foreground) */
  case 1: /* transparent */
  case 3: /* direct color in CMY space */
  case 4: /* direct color in CMYK space */
  default:
    fprintf(stderr, "erresc(38): gfx attr %d unknown\n", attr[*npar]);
    break;
  }

  return idx;
}

void
tsetattr(const int *attr, int l) {
  int i;
  int32_t idx;

  for (i = 0; i < l; i++) {
    switch (attr[i]) {
    case 0:
      term.c.attr.mode &=
        ~(ATTR_BOLD | ATTR_FAINT | ATTR_ITALIC | ATTR_UNDERLINE | ATTR_BLINK |
          ATTR_REVERSE | ATTR_INVISIBLE | ATTR_STRUCK);
      term.c.attr.fg = defaultfg;
      term.c.attr.bg = defaultbg;
      break;
    case 1:
      term.c.attr.mode |= ATTR_BOLD;
      break;
    case 2:
      term.c.attr.mode |= ATTR_FAINT;
      break;
    case 3:
      term.c.attr.mode |= ATTR_ITALIC;
      break;
    case 4:
      term.c.attr.mode |= ATTR_UNDERLINE;
      break;
    case 5: /* slow blink */
            /* FALLTHROUGH */
    case 6: /* rapid blink */
      term.c.attr.mode |= ATTR_BLINK;
      break;
    case 7:
      term.c.attr.mode |= ATTR_REVERSE;
      break;
    case 8:
      /*
       * Concealed text is ignored, like in urxvt: some programs (e.g.
       * gotop, termui/termbox with mismatched attributes) send it when
       * they mean reverse video, and hide their selection.
       */
      break;
    case 9:
      term.c.attr.mode |= ATTR_STRUCK;
      break;
    case 22:
      term.c.attr.mode &= ~(ATTR_BOLD | ATTR_FAINT);
      break;
    case 23:
      term.c.attr.mode &= ~ATTR_ITALIC;
      break;
    case 24:
      term.c.attr.mode &= ~ATTR_UNDERLINE;
      break;
    case 25:
      term.c.attr.mode &= ~ATTR_BLINK;
      break;
    case 27:
      term.c.attr.mode &= ~ATTR_REVERSE;
      break;
    case 28:
      term.c.attr.mode &= ~ATTR_INVISIBLE;
      break;
    case 29:
      term.c.attr.mode &= ~ATTR_STRUCK;
      break;
    case 38:
      if ((idx = tdefcolor(attr, &i, l)) >= 0)
        term.c.attr.fg = idx;
      break;
    case 39: /* set foreground color to default */
      term.c.attr.fg = defaultfg;
      break;
    case 48:
      if ((idx = tdefcolor(attr, &i, l)) >= 0)
        term.c.attr.bg = idx;
      break;
    case 49: /* set background color to default */
      term.c.attr.bg = defaultbg;
      break;
    case 58:
      /* This starts a sequence to change the color of
       * "underline" pixels. We don't support that and
       * instead eat up a following "5;n" or "2;r;g;b". */
      tdefcolor(attr, &i, l);
      break;
    default:
      if (BETWEEN(attr[i], 30, 37)) {
        term.c.attr.fg = attr[i] - 30;
      } else if (BETWEEN(attr[i], 40, 47)) {
        term.c.attr.bg = attr[i] - 40;
      } else if (BETWEEN(attr[i], 90, 97)) {
        term.c.attr.fg = attr[i] - 90 + 8;
      } else if (BETWEEN(attr[i], 100, 107)) {
        term.c.attr.bg = attr[i] - 100 + 8;
      } else {
        fprintf(stderr, "erresc(default): gfx attr %d unknown\n", attr[i]);
        csidump();
      }
      break;
    }
  }
}

void
tsetscroll(int t, int b) {
  int temp;

  LIMIT(t, 0, term.row - 1);
  LIMIT(b, 0, term.row - 1);
  if (t > b) {
    temp = t;
    t = b;
    b = temp;
  }
  term.top = t;
  term.bot = b;
}

void
tsetmode(int priv, int set, const int *args, int narg) {
  int alt;
  const int *lim;

  for (lim = args + narg; args < lim; ++args) {
    if (priv) {
      switch (*args) {
      case 1: /* DECCKM -- Cursor key */
        xsetmode(set, MODE_APPCURSOR);
        break;
      case 5: /* DECSCNM -- Reverse video */
        xsetmode(set, MODE_REVERSE);
        break;
      case 6: /* DECOM -- Origin */
        MODBIT(term.c.state, set, CURSOR_ORIGIN);
        tmoveato(0, 0);
        break;
      case 7: /* DECAWM -- Auto wrap */
        MODBIT(term.mode, set, MODE_WRAP);
        break;
      case 0:  /* Error (IGNORED) */
      case 2:  /* DECANM -- ANSI/VT52 (IGNORED) */
      case 3:  /* DECCOLM -- Column  (IGNORED) */
      case 4:  /* DECSCLM -- Scroll (IGNORED) */
      case 8:  /* DECARM -- Auto repeat (IGNORED) */
      case 18: /* DECPFF -- Printer feed (IGNORED) */
      case 19: /* DECPEX -- Printer extent (IGNORED) */
      case 42: /* DECNRCM -- National characters (IGNORED) */
      case 12: /* att610 -- Start blinking cursor (IGNORED) */
        break;
      case 25: /* DECTCEM -- Text Cursor Enable Mode */
        xsetmode(!set, MODE_HIDE);
        break;
      case 9: /* X10 mouse compatibility mode */
        xsetpointermotion(0);
        xsetmode(0, MODE_MOUSE);
        xsetmode(set, MODE_MOUSEX10);
        break;
      case 1000: /* 1000: report button press */
        xsetpointermotion(0);
        xsetmode(0, MODE_MOUSE);
        xsetmode(set, MODE_MOUSEBTN);
        break;
      case 1002: /* 1002: report motion on button press */
        xsetpointermotion(0);
        xsetmode(0, MODE_MOUSE);
        xsetmode(set, MODE_MOUSEMOTION);
        break;
      case 1003: /* 1003: enable all mouse motions */
        xsetpointermotion(set);
        xsetmode(0, MODE_MOUSE);
        xsetmode(set, MODE_MOUSEMANY);
        break;
      case 1004: /* 1004: send focus events to tty */
        xsetmode(set, MODE_FOCUS);
        break;
      case 1006: /* 1006: extended reporting mode */
        xsetmode(set, MODE_MOUSESGR);
        break;
      case 1034: /* 1034: enable 8-bit mode for keyboard input */
        xsetmode(set, MODE_8BIT);
        break;
      case 47: /* secondary screen */
        if (!allowaltscreen)
          break;
        alt = IS_SET(MODE_ALTSCREEN);
        if (set ^ alt) /* set is always 1 or 0 */
          tswapscreen();
        break;
      case 1047: /* secondary screen w/ clearing last */
        if (!allowaltscreen)
          break;
        alt = IS_SET(MODE_ALTSCREEN);
        if (!set)
          tclearregion(0, 0, term.col - 1, term.row - 1);
        if (set ^ alt)
          tswapscreen();
        break;
      case 1049: /* secondary screen w/ clearing first */
        if (!allowaltscreen)
          break;
        alt = IS_SET(MODE_ALTSCREEN);
        if (set)
          tcursor(CURSOR_SAVE);
        if (set ^ alt)
          tswapscreen();
        if (set)
          tclearregion(0, 0, term.col - 1, term.row - 1);
        else
          tcursor(CURSOR_LOAD);
        break;
      case 1048: /* save/restore cursor (like DECSC/DECRC) */
        tcursor((set) ? CURSOR_SAVE : CURSOR_LOAD);
        break;
      case 1010: /* rxvt: don't scroll to bottom on tty output */
        scrollttyoutput = !set;
        break;
      case 1011: /* rxvt: scroll to bottom on key press */
        scrollttykeypress = set;
        break;
      case 1005: /* UTF-8 mouse mode */
        xsetmode(set, MODE_MOUSEUTF8);
        break;
      case 1015: /* urxvt mouse mode */
        xsetmode(set, MODE_MOUSEURXVT);
        break;
      case 2004: /* 2004: bracketed paste mode */
        xsetmode(set, MODE_BRCKTPASTE);
        break;
      /* Not implemented mouse modes. See comments there. */
      case 1001: /* mouse highlight mode; can hang the
              terminal by design when implemented. */
        break;
      default:
        fprintf(stderr, "erresc: unknown private set/reset mode %d\n", *args);
        break;
      }
    } else {
      switch (*args) {
      case 0: /* Error (IGNORED) */
        break;
      case 2:
        xsetmode(set, MODE_KBDLOCK);
        break;
      case 4: /* IRM -- Insertion-replacement */
        MODBIT(term.mode, set, MODE_INSERT);
        break;
      case 12: /* SRM -- Send/Receive */
        MODBIT(term.mode, !set, MODE_ECHO);
        break;
      case 20: /* LNM -- Linefeed/new line */
        MODBIT(term.mode, set, MODE_CRLF);
        break;
      default:
        fprintf(stderr, "erresc: unknown set/reset mode %d\n", *args);
        break;
      }
    }
  }
}

void
csihandle(void) {
  char buf[40];
  int len, cw, ch;

  if (csiescseq.priv == 2)
    return; /* CSI > ... (DA2, modifyOtherKeys, ...) */

  switch (csiescseq.mode[0]) {
  default:
  unknown:
    fprintf(stderr, "erresc: unknown csi ");
    csidump();
    /* die(""); */
    break;
  case '@': /* ICH -- Insert <n> blank char */
    DEFAULT(csiescseq.arg[0], 1);
    tinsertblank(csiescseq.arg[0]);
    break;
  case 'A': /* CUU -- Cursor <n> Up */
    DEFAULT(csiescseq.arg[0], 1);
    tmoveto(term.c.x, term.c.y - csiescseq.arg[0]);
    break;
  case 'B': /* CUD -- Cursor <n> Down */
  case 'e': /* VPR --Cursor <n> Down */
    DEFAULT(csiescseq.arg[0], 1);
    tmoveto(term.c.x, term.c.y + csiescseq.arg[0]);
    break;
  case 'i': /* MC -- Media Copy */
    switch (csiescseq.arg[0]) {
    case 0:
      tdump();
      break;
    case 1:
      tdumpline(term.c.y);
      break;
    case 2:
      tdumpsel();
      break;
    case 4:
      term.mode &= ~MODE_PRINT;
      break;
    case 5:
      term.mode |= MODE_PRINT;
      break;
    }
    break;
  case 'c': /* DA -- Device Attributes */
    if (csiescseq.arg[0] == 0)
      ttywrite(vtiden, strlen(vtiden), 0);
    break;
  case 'b': /* REP -- if last char is printable print it <n> more times */
    LIMIT(csiescseq.arg[0], 1, 65535);
    if (term.lastc)
      while (csiescseq.arg[0]-- > 0)
        tputc(term.lastc);
    break;
  case 'C': /* CUF -- Cursor <n> Forward */
  case 'a': /* HPR -- Cursor <n> Forward */
    DEFAULT(csiescseq.arg[0], 1);
    tmoveto(term.c.x + csiescseq.arg[0], term.c.y);
    break;
  case 'D': /* CUB -- Cursor <n> Backward */
    DEFAULT(csiescseq.arg[0], 1);
    tmoveto(term.c.x - csiescseq.arg[0], term.c.y);
    break;
  case 'E': /* CNL -- Cursor <n> Down and first col */
    DEFAULT(csiescseq.arg[0], 1);
    tmoveto(0, term.c.y + csiescseq.arg[0]);
    break;
  case 'F': /* CPL -- Cursor <n> Up and first col */
    DEFAULT(csiescseq.arg[0], 1);
    tmoveto(0, term.c.y - csiescseq.arg[0]);
    break;
  case 'g': /* TBC -- Tabulation clear */
    switch (csiescseq.arg[0]) {
    case 0: /* clear current tab stop */
      term.tabs[term.c.x] = 0;
      break;
    case 3: /* clear all the tabs */
      memset(term.tabs, 0, term.col * sizeof(*term.tabs));
      break;
    default:
      goto unknown;
    }
    break;
  case 'G': /* CHA -- Move to <col> */
  case '`': /* HPA */
    DEFAULT(csiescseq.arg[0], 1);
    tmoveto(csiescseq.arg[0] - 1, term.c.y);
    break;
  case 'H': /* CUP -- Move to <row> <col> */
  case 'f': /* HVP */
    DEFAULT(csiescseq.arg[0], 1);
    DEFAULT(csiescseq.arg[1], 1);
    tmoveato(csiescseq.arg[1] - 1, csiescseq.arg[0] - 1);
    break;
  case 'I': /* CHT -- Cursor Forward Tabulation <n> tab stops */
    DEFAULT(csiescseq.arg[0], 1);
    tputtab(csiescseq.arg[0]);
    break;
  case 'J': /* ED -- Clear screen */
    switch (csiescseq.arg[0]) {
    case 0: /* below */
      tclearregion(term.c.x, term.c.y, term.col - 1, term.c.y);
      if (term.c.y < term.row - 1) {
        tclearregion(0, term.c.y + 1, term.col - 1, term.row - 1);
      }
      break;
    case 1: /* above */
      if (term.c.y > 0)
        tclearregion(0, 0, term.col - 1, term.c.y - 1);
      tclearregion(0, term.c.y, term.c.x, term.c.y);
      break;
    case 2: /* all */
      tclearregion(0, 0, term.col - 1, term.row - 1);
      break;
    default:
      /* urxvt ignores ED 3 (and keeps the scrollback) */
      break;
    }
    break;
  case 'K': /* EL -- Clear line */
    switch (csiescseq.arg[0]) {
    case 0: /* right */
      tclearregion(term.c.x, term.c.y, term.col - 1, term.c.y);
      break;
    case 1: /* left */
      tclearregion(0, term.c.y, term.c.x, term.c.y);
      break;
    case 2: /* all */
      tclearregion(0, term.c.y, term.col - 1, term.c.y);
      break;
    }
    break;
  case 'S': /* SU -- Scroll <n> line up */
    if (csiescseq.priv)
      break;
    DEFAULT(csiescseq.arg[0], 1);
    tscrollup(term.top, csiescseq.arg[0]);
    break;
  case 'T': /* SD -- Scroll <n> line down */
    DEFAULT(csiescseq.arg[0], 1);
    tscrolldown(term.top, csiescseq.arg[0]);
    break;
  case 'L': /* IL -- Insert <n> blank lines */
    DEFAULT(csiescseq.arg[0], 1);
    tinsertblankline(csiescseq.arg[0]);
    break;
  case 'l': /* RM -- Reset Mode */
    tsetmode(csiescseq.priv, 0, csiescseq.arg, csiescseq.narg);
    break;
  case 'M': /* DL -- Delete <n> lines */
    DEFAULT(csiescseq.arg[0], 1);
    tdeleteline(csiescseq.arg[0]);
    break;
  case 'X': /* ECH -- Erase <n> char */
    DEFAULT(csiescseq.arg[0], 1);
    tclearregion(term.c.x, term.c.y, term.c.x + csiescseq.arg[0] - 1, term.c.y);
    break;
  case 'P': /* DCH -- Delete <n> char */
    DEFAULT(csiescseq.arg[0], 1);
    tdeletechar(csiescseq.arg[0]);
    break;
  case 'Z': /* CBT -- Cursor Backward Tabulation <n> tab stops */
    DEFAULT(csiescseq.arg[0], 1);
    tputtab(-csiescseq.arg[0]);
    break;
  case 'd': /* VPA -- Move to <row> */
    DEFAULT(csiescseq.arg[0], 1);
    tmoveato(term.c.x, csiescseq.arg[0] - 1);
    break;
  case 'h': /* SM -- Set terminal mode */
    tsetmode(csiescseq.priv, 1, csiescseq.arg, csiescseq.narg);
    break;
  case 'm': /* SGR -- Terminal attribute (color) */
    tsetattr(csiescseq.arg, csiescseq.narg);
    break;
  case 'n': /* DSR -- Device Status Report */
    switch (csiescseq.arg[0]) {
    case 5: /* Status Report "OK" `0n` */
      ttywrite("\033[0n", sizeof("\033[0n") - 1, 0);
      break;
    case 6: /* Report Cursor Position (CPR) "<row>;<column>R" */
      len =
        snprintf(buf, sizeof(buf), "\033[%i;%iR", term.c.y + 1, term.c.x + 1);
      ttywrite(buf, len, 0);
      break;
    default:
      goto unknown;
    }
    break;
  case 'r': /* DECSTBM -- Set Scrolling Region */
    if (csiescseq.priv) {
      goto unknown;
    } else {
      DEFAULT(csiescseq.arg[0], 1);
      DEFAULT(csiescseq.arg[1], term.row);
      tsetscroll(csiescseq.arg[0] - 1, csiescseq.arg[1] - 1);
      tmoveato(0, 0);
    }
    break;
  case 's': /* DECSC -- Save cursor position (ANSI.SYS) */
    tcursor(CURSOR_SAVE);
    break;
  case 'u': /* DECRC -- Restore cursor position (ANSI.SYS) */
    if (csiescseq.priv) {
      goto unknown;
    } else {
      tcursor(CURSOR_LOAD);
    }
    break;
  case 't': /* XTWINOPS: only the size reports */
    if (csiescseq.priv)
      break;
    xcellsize(&cw, &ch);
    switch (csiescseq.arg[0]) {
    case 14: /* text area size in pixels */
      len = snprintf(buf, sizeof(buf), "\033[4;%d;%dt", term.row * ch,
                     term.col * cw);
      ttywrite(buf, len, 0);
      break;
    case 16: /* cell size in pixels */
      len = snprintf(buf, sizeof(buf), "\033[6;%d;%dt", ch, cw);
      ttywrite(buf, len, 0);
      break;
    case 18: /* text area size in characters */
      len = snprintf(buf, sizeof(buf), "\033[8;%d;%dt", term.row, term.col);
      ttywrite(buf, len, 0);
      break;
    }
    break;
  case ' ':
    switch (csiescseq.mode[1]) {
    case 'q': /* DECSCUSR -- Set Cursor Style */
      if (xsetcursor(csiescseq.arg[0]))
        goto unknown;
      break;
    default:
      goto unknown;
    }
    break;
  }
}

void
csidump(void) {
  size_t i;
  uint c;

  fprintf(stderr, "ESC[");
  for (i = 0; i < csiescseq.len; i++) {
    c = csiescseq.buf[i] & 0xff;
    if (isprint(c)) {
      putc(c, stderr);
    } else if (c == '\n') {
      fprintf(stderr, "(\\n)");
    } else if (c == '\r') {
      fprintf(stderr, "(\\r)");
    } else if (c == 0x1b) {
      fprintf(stderr, "(\\e)");
    } else {
      fprintf(stderr, "(%02x)", c);
    }
  }
  putc('\n', stderr);
}

void
csireset(void) {
  memset(&csiescseq, 0, sizeof(csiescseq));
}

void
osc_color_response(int num, int index, int is_osc4) {
  int n;
  char buf[32];
  unsigned char r, g, b;

  if (xgetcolor(is_osc4 ? num : index, &r, &g, &b)) {
    fprintf(stderr, "erresc: failed to fetch %s color %d\n",
            is_osc4 ? "osc4" : "osc", is_osc4 ? num : index);
    return;
  }

  n = snprintf(buf, sizeof buf, "\033]%s%d;rgb:%02x%02x/%02x%02x/%02x%02x\007",
               is_osc4 ? "4;" : "", num, r, r, g, g, b, b);
  if (n < 0 || n >= sizeof(buf)) {
    fprintf(stderr, "error: %s while printing %s response\n",
            n < 0 ? "snprintf failed" : "truncation occurred",
            is_osc4 ? "osc4" : "osc");
  } else {
    ttywrite(buf, n, 1);
  }
}

/* ------------------------------------------------------------------ */
/* inline images (iTerm2 protocol)                                      */
/* ------------------------------------------------------------------ */

/* base64 decode, returns the length */
static size_t
b64decode(const char *src, size_t n, uchar *dst) {
  static signed char tab[256];
  static int init;
  size_t i, o = 0;
  unsigned v = 0;
  int bits = 0, c;

  if (!init) {
    memset(tab, -1, sizeof(tab));
    for (i = 0; i < 64; i++)
      tab[(uchar) "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz01234567"
                  "89+/"[i]] = i;
    tab['-'] = 62; /* url safe variant */
    tab['_'] = 63;
    init = 1;
  }
  for (i = 0; i < n; i++) {
    if ((c = tab[(uchar)src[i]]) < 0)
      continue; /* padding, whitespace */
    v = (v << 6) | c;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      dst[o++] = (v >> bits) & 0xff;
    }
  }
  return o;
}

/* an iTerm2 size: N (cells), Npx, N% or auto (-1), in pixels */
static int
imgsize(const char *v, int cell, int cells) {
  char *end;
  long n;

  if (!v || !strcmp(v, "auto"))
    return -1;
  n = strtol(v, &end, 10);
  if (n <= 0)
    return -1;
  if (!strcmp(end, "px"))
    return n;
  if (!strcmp(end, "%"))
    return cells * cell * MIN(n, 100) / 100;
  return n * cell;
}

/*
 * OSC 1337 ; File = name=..;size=..;width=..;height=..;
 *                   preserveAspectRatio=..;inline=1 : base64 data
 *
 * The image is put into the cells it covers (one tile per cell), starting
 * at the cursor, scrolling like text does. The cursor ends up on the last
 * row of the image, after it.
 */
void
timage(char *args) {
  char *data, *p, *key, *val, *save = NULL, *width = NULL, *height = NULL;
  int isinline = 0, keep = 1, cw, ch, w, h, slot, cols, rows, r, c, x0, y;
  uchar *bin;
  size_t n;
  Glyph *gp;

  if (!(data = strchr(args, ':')))
    return;
  *data++ = '\0';

  for (p = strtok_r(args, ";", &save); p; p = strtok_r(NULL, ";", &save)) {
    key = p;
    if (!(val = strchr(p, '=')))
      continue;
    *val++ = '\0';
    if (!strcmp(key, "inline"))
      isinline = atoi(val);
    else if (!strcmp(key, "width"))
      width = val;
    else if (!strcmp(key, "height"))
      height = val;
    else if (!strcmp(key, "preserveAspectRatio"))
      keep = atoi(val);
  }
  if (!isinline)
    return; /* file downloads are not supported */

  n = strlen(data);
  bin = xmalloc(n / 4 * 3 + 3);
  n = b64decode(data, n, bin);

  xcellsize(&cw, &ch);
  w = imgsize(width, cw, term.col);
  h = imgsize(height, ch, term.row);
  slot = xloadimage(bin, n, &w, &h, keep, term.col * cw);
  free(bin);
  if (slot <= 0)
    return;

  cols = MIN(DIVCEIL(w, cw), 255);
  rows = MIN(DIVCEIL(h, ch), 255);
  x0 = term.c.x;
  cols = MIN(cols, term.col - x0);
  y = term.c.y;

  tzeroscroll();
  for (r = 0; r < rows; r++) {
    for (c = 0; c < cols; c++) {
      gp = &term.line[y][x0 + c];
      if (selected(x0 + c, y))
        selclearspan();
      if ((gp->mode & ATTR_TABPAD) || gp->u == '\t')
        tuntab(term.line[y], x0 + c);
      if ((gp->mode & ATTR_WDUMMY) && x0 + c > 0) {
        term.line[y][x0 + c - 1].u = ' ';
        term.line[y][x0 + c - 1].mode &= ~ATTR_WIDE;
      }
      if ((gp->mode & ATTR_WIDE) && x0 + c + 1 < term.col) {
        term.line[y][x0 + c + 1].u = ' ';
        term.line[y][x0 + c + 1].mode &= ~ATTR_WDUMMY;
      }
      *gp = term.c.attr;
      gp->mode = ATTR_SET | ATTR_IMAGE;
      gp->u = IMGTILE(slot, r, c);
    }
    term.dirty[y] = 1;
    if (r < rows - 1) {
      if (y == term.bot)
        tscrollup(term.top, 1);
      else
        y = MIN(y + 1, term.row - 1);
    }
  }

  tmoveto(x0 + cols, y);
  if (x0 + cols >= term.col) {
    tmoveto(term.col - 1, y);
    term.c.state |= CURSOR_WRAPNEXT;
  }
}

/* mark the image slots that are still shown somewhere */
void
timagesused(uchar *used, int n) {
  int y, x, i, slot;
  Line l;

  for (i = 0; i < 2; i++) {
    for (y = 0; y < term.row; y++) {
      l = i ? term.alt[y] : term.line[y];
      for (x = 0; x < term.col; x++) {
        if ((l[x].mode & ATTR_IMAGE) && (slot = IMGSLOT(l[x].u)) < n)
          used[slot] = 1;
      }
    }
  }
  for (y = 1; y <= term.histn; y++) {
    l = HLINE(y);
    for (x = 0; x < term.col; x++) {
      if ((l[x].mode & ATTR_IMAGE) && (slot = IMGSLOT(l[x].u)) < n)
        used[slot] = 1;
    }
  }
}

void
strhandle(void) {
  char *p = NULL, *dec;
  int j, narg, par;
  const struct {
    int idx;
    char *str;
  } osc_table[] = {{defaultfg, "foreground"},
                   {defaultbg, "background"},
                   {defaultcs, "cursor"}};

  term.esc &= ~(ESC_STR_END | ESC_STR);

  /* iTerm2 inline images: OSC 1337 ; File=[args]:base64 BEL */
  if (strescseq.type == ']' && strescseq.len > 10 &&
      !strncmp(strescseq.buf, "1337;File=", 10)) {
    strescseq.buf[strescseq.len] = '\0';
    timage(strescseq.buf + 10);
    return;
  }

  strparse();
  par = (narg = strescseq.narg) ? atoi(strescseq.args[0]) : 0;

  switch (strescseq.type) {
  case ']': /* OSC -- Operating System Command */
    switch (par) {
    case 0:
      if (narg > 1) {
        xsettitle(strescseq.args[1]);
        xseticontitle(strescseq.args[1]);
      }
      return;
    case 1:
      if (narg > 1)
        xseticontitle(strescseq.args[1]);
      return;
    case 2:
      if (narg > 1)
        xsettitle(strescseq.args[1]);
      return;
    case 52: /* manipulate selection data */
      if (narg > 2 && allowwindowops) {
        dec = base64dec(strescseq.args[2]);
        if (dec) {
          xsetsel(dec);
          xclipcopy();
        } else {
          fprintf(stderr, "erresc: invalid base64\n");
        }
      }
      return;
    case 10: /* set dynamic VT100 text foreground color */
    case 11: /* set dynamic VT100 text background color */
    case 12: /* set dynamic text cursor color */
      if (narg < 2)
        break;
      p = strescseq.args[1];
      if ((j = par - 10) < 0 || j >= LEN(osc_table))
        break; /* shouldn't be possible */

      if (!strcmp(p, "?")) {
        osc_color_response(par, osc_table[j].idx, 0);
      } else if (xsetcolorname(osc_table[j].idx, p)) {
        fprintf(stderr, "erresc: invalid %s color: %s\n", osc_table[j].str, p);
      } else {
        tfulldirt();
      }
      return;
    case 4: /* color set */
      if (narg < 3)
        break;
      p = strescseq.args[2];
      /* FALLTHROUGH */
    case 104: /* color reset */
      j = (narg > 1) ? atoi(strescseq.args[1]) : -1;

      if (p && !strcmp(p, "?")) {
        osc_color_response(j, 0, 1);
      } else if (xsetcolorname(j, p)) {
        if (par == 104 && narg <= 1) {
          xloadcols();
          return; /* color reset without parameter */
        }
        fprintf(stderr, "erresc: invalid color j=%d, p=%s\n", j,
                p ? p : "(null)");
      } else {
        /*
         * TODO if defaultbg color is changed, borders
         * are dirty
         */
        tfulldirt();
      }
      return;
    case 110: /* reset dynamic VT100 text foreground color */
    case 111: /* reset dynamic VT100 text background color */
    case 112: /* reset dynamic text cursor color */
      if (narg != 1)
        break;
      if ((j = par - 110) < 0 || j >= LEN(osc_table))
        break; /* shouldn't be possible */
      if (xsetcolorname(osc_table[j].idx, NULL)) {
        fprintf(stderr, "erresc: %s color not found\n", osc_table[j].str);
      } else {
        tfulldirt();
      }
      return;
    }
    break;
  case 'k': /* old title set compatibility */
    xsettitle(strescseq.args[0]);
    return;
  case 'P': /* DCS -- Device Control String */
  case '_': /* APC -- Application Program Command */
  case '^': /* PM -- Privacy Message */
    return;
  }

  fprintf(stderr, "erresc: unknown str ");
  strdump();
}

void
strparse(void) {
  int c;
  char *p = strescseq.buf;

  strescseq.narg = 0;
  strescseq.buf[strescseq.len] = '\0';

  if (*p == '\0')
    return;

  while (strescseq.narg < STR_ARG_SIZ) {
    strescseq.args[strescseq.narg++] = p;
    while ((c = *p) != ';' && c != '\0')
      ++p;
    if (c == '\0')
      return;
    *p++ = '\0';
  }
}

void
strdump(void) {
  size_t i;
  uint c;

  fprintf(stderr, "ESC%c", strescseq.type);
  for (i = 0; i < strescseq.len; i++) {
    c = strescseq.buf[i] & 0xff;
    if (c == '\0') {
      putc('\n', stderr);
      return;
    } else if (isprint(c)) {
      putc(c, stderr);
    } else if (c == '\n') {
      fprintf(stderr, "(\\n)");
    } else if (c == '\r') {
      fprintf(stderr, "(\\r)");
    } else if (c == 0x1b) {
      fprintf(stderr, "(\\e)");
    } else {
      fprintf(stderr, "(%02x)", c);
    }
  }
  fprintf(stderr, "ESC\\\n");
}

void
strreset(void) {
  strescseq = (STREscape){
    .buf = xrealloc(strescseq.buf, STR_BUF_SIZ),
    .siz = STR_BUF_SIZ,
  };
}

void
sendbreak(const Arg *arg) {
  if (tcsendbreak(cmdfd, 0))
    perror("Error sending break");
}

void
tprinter(char *s, size_t len) {
  if (iofd != -1 && xwrite(iofd, s, len) < 0) {
    perror("Error writing to output file");
    close(iofd);
    iofd = -1;
  }
}

void
toggleprinter(const Arg *arg) {
  term.mode ^= MODE_PRINT;
}

void
printscreen(const Arg *arg) {
  tdump();
}

void
printsel(const Arg *arg) {
  tdumpsel();
}

void
tdumpsel(void) {
  char *ptr;

  if ((ptr = getsel())) {
    tprinter(ptr, strlen(ptr));
    free(ptr);
  }
}

void
tdumpline(int n) {
  char buf[UTF_SIZ];
  const Glyph *bp, *end;

  bp = &term.line[n][0];
  end = &bp[MIN(tlinelen(n), term.col) - 1];
  if (bp != end || bp->u != ' ') {
    for (; bp <= end; ++bp)
      tprinter(buf, utf8encode(bp->u, buf));
  }
  tprinter("\n", 1);
}

void
tdump(void) {
  int i;

  for (i = 0; i < term.row; ++i)
    tdumpline(i);
}

void
tputtab(int n) {
  tputtabht(n, 0);
}

void
tputtabht(int n, int ht) {
  uint x = term.c.x, i;
  Line l = term.line[term.c.y];
  Glyph base = l[x];

  if (n > 0) {
    ht = ht && pastabletabs && l[x].u == ' ' &&
         !(l[x].mode & (ATTR_WIDE | ATTR_WDUMMY | ATTR_TABPAD));
    while (x < term.col && n--)
      for (++x; x < term.col && !term.tabs[x]; ++x) {
        if (l[x].u != ' ' || l[x].mode != base.mode || l[x].fg != base.fg ||
            l[x].bg != base.bg)
          ht = 0;
      }
    x = MIN(x, term.col - 1);
    /*
     * urxvt (pastableTabs) stores horizontal tabs as characters
     * inside the text buffer so they can be selected and pasted
     */
    if (ht && x > term.c.x) {
      base.mode &= ~(ATTR_WRAP);
      l[term.c.x] = base;
      l[term.c.x].u = '\t';
      l[term.c.x].mode |= ATTR_SET;
      for (i = term.c.x + 1; i < x; i++) {
        l[i] = base;
        l[i].u = ' ';
        l[i].mode |= ATTR_TABPAD;
      }
    }
  } else if (n < 0) {
    while (x > 0 && n++)
      for (--x; x > 0 && !term.tabs[x]; --x)
        /* nothing */;
  }
  term.c.x = LIMIT(x, 0, term.col - 1);
}

void
tdefutf8(char ascii) {
  if (ascii == 'G')
    term.mode |= MODE_UTF8;
  else if (ascii == '@')
    term.mode &= ~MODE_UTF8;
}

void
tdeftran(char ascii) {
  static char cs[] = "0B";
  static int vcs[] = {CS_GRAPHIC0, CS_USA};
  char *p;

  if ((p = strchr(cs, ascii)) == NULL) {
    fprintf(stderr, "esc unhandled charset: ESC ( %c\n", ascii);
  } else {
    term.trantbl[term.icharset] = vcs[p - cs];
  }
}

void
tdectest(char c) {
  int x, y;

  if (c == '8') { /* DEC screen alignment test. */
    for (x = 0; x < term.col; ++x) {
      for (y = 0; y < term.row; ++y)
        tsetchar('E', &term.c.attr, x, y);
    }
  }
}

void
tstrsequence(uchar c) {
  switch (c) {
  case 0x90: /* DCS -- Device Control String */
    c = 'P';
    break;
  case 0x9f: /* APC -- Application Program Command */
    c = '_';
    break;
  case 0x9e: /* PM -- Privacy Message */
    c = '^';
    break;
  case 0x9d: /* OSC -- Operating System Command */
    c = ']';
    break;
  }
  strreset();
  strescseq.type = c;
  term.esc |= ESC_STR;
}

void
tcontrolcode(uchar ascii) {
  switch (ascii) {
  case '\t': /* HT */
    tputtabht(1, 1);
    return;
  case '\b': /* BS */
    tmoveto(term.c.x - 1, term.c.y);
    return;
  case '\r': /* CR */
    tmoveto(0, term.c.y);
    return;
  case '\f': /* LF */
  case '\v': /* VT */
  case '\n': /* LF */
    /* go to first col if the mode is set */
    tnewline(IS_SET(MODE_CRLF));
    return;
  case '\a': /* BEL */
    if (term.esc & ESC_STR_END) {
      /* backwards compatibility to xterm */
      strhandle();
    } else {
      xbell();
    }
    break;
  case '\033': /* ESC */
    csireset();
    term.esc &= ~(ESC_CSI | ESC_ALTCHARSET | ESC_TEST);
    term.esc |= ESC_START;
    return;
  case '\016': /* SO (LS1 -- Locking shift 1) */
  case '\017': /* SI (LS0 -- Locking shift 0) */
    term.charset = 1 - (ascii - '\016');
    return;
  case '\032': /* SUB */
    tsetchar('?', &term.c.attr, term.c.x, term.c.y);
    /* FALLTHROUGH */
  case '\030': /* CAN */
    csireset();
    break;
  case '\005': /* ENQ (IGNORED) */
  case '\000': /* NUL (IGNORED) */
  case '\021': /* XON (IGNORED) */
  case '\023': /* XOFF (IGNORED) */
  case 0177:   /* DEL (IGNORED) */
    return;
  case 0x80: /* TODO: PAD */
  case 0x81: /* TODO: HOP */
  case 0x82: /* TODO: BPH */
  case 0x83: /* TODO: NBH */
  case 0x84: /* TODO: IND */
    break;
  case 0x85:     /* NEL -- Next line */
    tnewline(1); /* always go to first col */
    break;
  case 0x86: /* TODO: SSA */
  case 0x87: /* TODO: ESA */
    break;
  case 0x88: /* HTS -- Horizontal tab stop */
    term.tabs[term.c.x] = 1;
    break;
  case 0x89: /* TODO: HTJ */
  case 0x8a: /* TODO: VTS */
  case 0x8b: /* TODO: PLD */
  case 0x8c: /* TODO: PLU */
  case 0x8d: /* TODO: RI */
  case 0x8e: /* TODO: SS2 */
  case 0x8f: /* TODO: SS3 */
  case 0x91: /* TODO: PU1 */
  case 0x92: /* TODO: PU2 */
  case 0x93: /* TODO: STS */
  case 0x94: /* TODO: CCH */
  case 0x95: /* TODO: MW */
  case 0x96: /* TODO: SPA */
  case 0x97: /* TODO: EPA */
  case 0x98: /* TODO: SOS */
  case 0x99: /* TODO: SGCI */
    break;
  case 0x9a: /* DECID -- Identify Terminal */
    ttywrite(vtiden, strlen(vtiden), 0);
    break;
  case 0x9b: /* TODO: CSI */
  case 0x9c: /* TODO: ST */
    break;
  case 0x90: /* DCS -- Device Control String */
  case 0x9d: /* OSC -- Operating System Command */
  case 0x9e: /* PM -- Privacy Message */
  case 0x9f: /* APC -- Application Program Command */
    tstrsequence(ascii);
    return;
  }
  /* only CAN, SUB, \a and C1 chars interrupt a sequence */
  term.esc &= ~(ESC_STR_END | ESC_STR);
}

/*
 * returns 1 when the sequence is finished and it hasn't to read
 * more characters for this sequence, otherwise 0
 */
int
eschandle(uchar ascii) {
  switch (ascii) {
  case '[':
    term.esc |= ESC_CSI;
    return 0;
  case '#':
    term.esc |= ESC_TEST;
    return 0;
  case '%':
    term.esc |= ESC_UTF8;
    return 0;
  case 'P': /* DCS -- Device Control String */
  case '_': /* APC -- Application Program Command */
  case '^': /* PM -- Privacy Message */
  case ']': /* OSC -- Operating System Command */
  case 'k': /* old title set compatibility */
    tstrsequence(ascii);
    return 0;
  case 'n': /* LS2 -- Locking shift 2 */
  case 'o': /* LS3 -- Locking shift 3 */
    term.charset = 2 + (ascii - 'n');
    break;
  case '(': /* GZD4 -- set primary charset G0 */
  case ')': /* G1D4 -- set secondary charset G1 */
  case '*': /* G2D4 -- set tertiary charset G2 */
  case '+': /* G3D4 -- set quaternary charset G3 */
    term.icharset = ascii - '(';
    term.esc |= ESC_ALTCHARSET;
    return 0;
  case 'D': /* IND -- Linefeed */
    if (term.c.y == term.bot) {
      tscrollup(term.top, 1);
    } else {
      tmoveto(term.c.x, term.c.y + 1);
    }
    break;
  case 'E':      /* NEL -- Next line */
    tnewline(1); /* always go to first col */
    break;
  case 'H': /* HTS -- Horizontal tab stop */
    term.tabs[term.c.x] = 1;
    break;
  case 'M': /* RI -- Reverse index */
    if (term.c.y == term.top) {
      tscrolldown(term.top, 1);
    } else {
      tmoveto(term.c.x, term.c.y - 1);
    }
    break;
  case 'Z': /* DECID -- Identify Terminal */
    ttywrite(vtiden, strlen(vtiden), 0);
    break;
  case 'c': /* RIS -- Reset to initial state */
    treset();
    resettitle();
    xloadcols();
    xsetmode(0, MODE_HIDE);
    xsetmode(0, MODE_BRCKTPASTE);
    xsetmode(0, MODE_MOUSE | MODE_MOUSESGR | MODE_MOUSEURXVT | MODE_MOUSEUTF8 |
                  MODE_APPKEYPAD | MODE_APPCURSOR | MODE_FOCUS);
    xsetpointermotion(0);
    break;
  case '=': /* DECPAM -- Application keypad */
    xsetmode(1, MODE_APPKEYPAD);
    break;
  case '>': /* DECPNM -- Normal keypad */
    xsetmode(0, MODE_APPKEYPAD);
    break;
  case '7': /* DECSC -- Save Cursor */
    tcursor(CURSOR_SAVE);
    break;
  case '8': /* DECRC -- Restore Cursor */
    tcursor(CURSOR_LOAD);
    break;
  case '\\': /* ST -- String Terminator */
    if (term.esc & ESC_STR_END)
      strhandle();
    break;
  default:
    fprintf(stderr, "erresc: unknown sequence ESC 0x%02X '%c'\n", (uchar)ascii,
            isprint(ascii) ? ascii : '.');
    break;
  }
  return 1;
}

void
tputc(Rune u) {
  char c[UTF_SIZ];
  int control;
  int width, len;
  Glyph *gp;

  control = ISCONTROL(u);
  if (u < 127 || !IS_SET(MODE_UTF8)) {
    c[0] = u;
    width = len = 1;
  } else {
    len = utf8encode(u, c);
    if (!control && (width = wcwidth(u)) == -1)
      width = 1;
  }

  if (IS_SET(MODE_PRINT))
    tprinter(c, len);

  /*
   * STR sequence must be checked before anything else
   * because it uses all following characters until it
   * receives a ESC, a SUB, a ST or any other C1 control
   * character.
   */
  if (term.esc & ESC_STR) {
    if (u == '\a' || u == 030 || u == 032 || u == 033 || ISCONTROLC1(u)) {
      term.esc &= ~(ESC_START | ESC_STR);
      term.esc |= ESC_STR_END;
      goto check_control_code;
    }

    if (strescseq.len + len >= strescseq.siz) {
      /*
       * Here is a bug in terminals. If the user never sends
       * some code to stop the str or esc command, then st
       * will stop responding. But this is better than
       * silently failing with unknown characters. At least
       * then users will report back.
       *
       * In the case users ever get fixed, here is the code:
       */
      /*
       * term.esc = 0;
       * strhandle();
       */
      if (strescseq.siz > (SIZE_MAX - UTF_SIZ) / 2)
        return;
      strescseq.siz *= 2;
      strescseq.buf = xrealloc(strescseq.buf, strescseq.siz);
    }

    memmove(&strescseq.buf[strescseq.len], c, len);
    strescseq.len += len;
    return;
  }

check_control_code:
  /*
   * Actions of control codes must be performed as soon they arrive
   * because they can be embedded inside a control sequence, and
   * they must not cause conflicts with sequences.
   */
  if (control) {
    /* in UTF-8 mode ignore handling C1 control characters */
    if (IS_SET(MODE_UTF8) && ISCONTROLC1(u))
      return;
    tcontrolcode(u);
    /*
     * control codes are not shown ever
     */
    if (!term.esc)
      term.lastc = 0;
    return;
  } else if (term.esc & ESC_START) {
    if (term.esc & ESC_CSI) {
      csiescseq.buf[csiescseq.len++] = u;
      if (BETWEEN(u, 0x40, 0x7E) ||
          csiescseq.len >= sizeof(csiescseq.buf) - 1) {
        term.esc = 0;
        csiparse();
        csihandle();
      }
      return;
    } else if (term.esc & ESC_UTF8) {
      tdefutf8(u);
    } else if (term.esc & ESC_ALTCHARSET) {
      tdeftran(u);
    } else if (term.esc & ESC_TEST) {
      tdectest(u);
    } else {
      if (!eschandle(u))
        return;
      /* sequence already finished */
    }
    term.esc = 0;
    /*
     * All characters which form part of a sequence are not
     * printed
     */
    return;
  }
  tzeroscroll();
  if (selected(term.c.x, term.c.y))
    selclearspan();

  gp = &term.line[term.c.y][term.c.x];
  if (IS_SET(MODE_WRAP) && (term.c.state & CURSOR_WRAPNEXT)) {
    gp->mode |= ATTR_WRAP;
    tnewline(1);
    gp = &term.line[term.c.y][term.c.x];
  }

  if (IS_SET(MODE_INSERT) && term.c.x + width < term.col) {
    memmove(gp + width, gp, (term.col - term.c.x - width) * sizeof(Glyph));
    gp->mode &= ~ATTR_WIDE;
  }

  if (term.c.x + width > term.col) {
    if (IS_SET(MODE_WRAP)) {
      gp->mode |= ATTR_WRAP;
      tnewline(1);
    } else
      tmoveto(term.col - width, term.c.y);
    gp = &term.line[term.c.y][term.c.x];
  }

  tsetchar(u, &term.c.attr, term.c.x, term.c.y);
  term.lastc = u;

  if (width == 2) {
    gp->mode |= ATTR_WIDE;
    if (term.c.x + 1 < term.col) {
      if ((gp[1].mode & ATTR_WIDE) && term.c.x + 2 < term.col) {
        gp[2].u = ' ';
        gp[2].mode &= ~ATTR_WDUMMY;
      }
      gp[1].u = '\0';
      gp[1].mode = ATTR_WDUMMY;
    }
  }
  if (term.c.x + width < term.col) {
    tmoveto(term.c.x + width, term.c.y);
  } else {
    term.c.state |= CURSOR_WRAPNEXT;
  }
}

int
twrite(const char *buf, int buflen, int show_ctrl) {
  int charsize;
  Rune u;
  int n;

  for (n = 0; n < buflen; n += charsize) {
    if (IS_SET(MODE_UTF8)) {
      /* process a complete utf8 char */
      charsize = utf8decode(buf + n, &u, buflen - n);
      if (charsize == 0)
        break;
    } else {
      u = buf[n] & 0xFF;
      charsize = 1;
    }
    if (show_ctrl && ISCONTROL(u)) {
      if (u & 0x80) {
        u &= 0x7f;
        tputc('^');
        tputc('[');
      } else if (u != '\n' && u != '\r' && u != '\t') {
        u ^= 0x40;
        tputc('^');
      }
    }
    tputc(u);
  }
  return n;
}

static int
rawlinelen(Line l, int col) {
  int i = col;

  if (l[i - 1].mode & ATTR_WRAP)
    return i;
  while (i > 0 && !(l[i - 1].mode & (ATTR_SET | ATTR_WDUMMY | ATTR_TABPAD)))
    --i;
  return i;
}

static Line
newline(int col) {
  Line l = xmalloc(col * sizeof(Glyph));
  Glyph g = {.fg = defaultfg, .bg = defaultbg};

  tclearline(l, 0, col, g);
  return l;
}

/*
 * Resize the primary screen and the scrollback, re-wrapping all lines to
 * the new width (like urxvt). Unlike urxvt, the screen is not anchored at
 * the bottom: blank lines below the cursor are dropped, lines go into the
 * scrollback only to keep the cursor visible, and come back from it when
 * the window grows. The alternate screen is just cut or extended.
 */
static void
treflow(int col, int row) {
  int alt = IS_SET(MODE_ALTSCREEN);
  Line *prim = alt ? term.alt : term.line;
  Line *sec = alt ? term.line : term.alt;
  TCursor *pc = alt ? &savedc[0] : &term.c;
  int ocol = term.col, orow = term.row;
  int total = term.histsize + row;
  int nold, ocur, ncur = -1, last, top;
  int p, q, i, k, plines, llen, qlines, lofs, qcol, len, prow, pcol, end;
  Line *nb, *nsec, l;

#define OLDLINE(i)                                                             \
  ((i) < term.histn ? HLINE(term.histn - (i)) : prim[(i) - term.histn])

  /* drop the blank lines below the cursor */
  ocur = term.histn + LIMIT_RET(pc->y, 0, orow - 1);
  for (last = term.histn + orow - 1; last > ocur; last--) {
    if (rawlinelen(OLDLINE(last), ocol) > 0)
      break;
  }
  nold = last + 1;

  nb = xmalloc(total * sizeof(Line));
  memset(nb, 0, total * sizeof(Line));
  q = total;
  p = nold;

  /* re-wrap lines, from the bottom up */
  while (p > 0 && q > 0) {
    p--;
    plines = 1;
    llen = rawlinelen(OLDLINE(p), ocol);

    while (p > 0 && (OLDLINE(p - 1)[ocol - 1].mode & ATTR_WRAP)) {
      p--;
      plines++;
      llen += ocol;
    }

    qlines = MAX(0, (llen - 1) / col) + 1;

    /* drop partial lines completely */
    if (q < qlines)
      break;
    q -= qlines;

    /* the cursor goes into the corresponding row of its line */
    if (BETWEEN(ocur, p, p + plines - 1)) {
      lofs = (ocur - p) * ocol + MIN(pc->x, ocol - 1);
      ncur = q + MIN(lofs / col, qlines - 1);
      pc->x = lofs / col >= qlines ? col - 1 : lofs % col;
    }

    lofs = 0;
    for (k = 0; k < qlines; k++) {
      l = nb[q + k] = newline(col);
      qcol = 0;
      while (lofs < llen && qcol < col) {
        prow = p + lofs / ocol;
        pcol = lofs % ocol;
        len = MIN(MIN(ocol - pcol, col - qcol), llen - lofs);
        memcpy(&l[qcol], &OLDLINE(prow)[pcol], len * sizeof(Glyph));
        lofs += len;
        qcol += len;
      }
      if (k < qlines - 1)
        l[col - 1].mode |= ATTR_WRAP;
      else
        l[col - 1].mode &= ~ATTR_WRAP;
    }
  }

#undef OLDLINE

  /* the screen starts at top, the last line is visible */
  end = total; /* one past the last line */
  top = MAX(q, end - row);
  if (ncur < 0)
    ncur = end - 1;
  if (ncur < top)
    top = ncur;

  for (i = 0; i < term.histsize; i++) {
    free(term.hist[i]);
    term.hist[i] = NULL;
  }
  for (i = 0; i < orow; i++)
    free(prim[i]);
  free(prim);

  /* the scrollback: nb[q .. top - 1] */
  term.histn = top - q;
  for (i = 0; i < term.histn; i++)
    term.hist[i] = nb[q + i];
  term.histi = term.histn ? term.histn - 1 : 0;

  /* the new primary screen */
  prim = xmalloc(row * sizeof(Line));
  for (i = 0; i < row; i++) {
    k = top + i;
    prim[i] = k < total && nb[k] ? nb[k] : newline(col);
  }
  for (k = top + row; k < total; k++)
    free(nb[k]); /* can't happen, but be safe */
  free(nb);
  pc->y = ncur - top;

  /* the alternate screen is just cut or extended */
  nsec = xmalloc(row * sizeof(Line));
  for (i = 0; i < row; i++) {
    l = nsec[i] = newline(col);
    if (i < orow) {
      memcpy(l, sec[i], MIN(col, ocol) * sizeof(Glyph));
      l[col - 1].mode &= ~ATTR_WRAP;
    }
  }
  for (i = 0; i < orow; i++)
    free(sec[i]);
  free(sec);

  term.line = alt ? nsec : prim;
  term.alt = alt ? prim : nsec;
  if (alt) {
    LIMIT(term.c.x, 0, col - 1);
    LIMIT(term.c.y, 0, row - 1);
  }
}

void
tresize(int col, int row) {
  int i;
  int *bp;

  if (col < 1 || row < 1) {
    fprintf(stderr, "tresize: error resizing to %dx%d\n", col, row);
    return;
  }

  if (!term.line) {
    term.line = xmalloc(row * sizeof(Line));
    term.alt = xmalloc(row * sizeof(Line));
    for (i = 0; i < row; i++) {
      term.line[i] = newline(col);
      term.alt[i] = newline(col);
    }
  } else if (col == term.col && row == term.row) {
    return;
  } else {
    treflow(col, row);
  }

  term.dirty = xrealloc(term.dirty, row * sizeof(*term.dirty));
  term.tabs = xrealloc(term.tabs, col * sizeof(*term.tabs));

  /* urxvt resets the tab stops on resize */
  for (bp = term.tabs, i = 0; i < col; i++)
    bp[i] = i % tabspaces == 0;

  /* update terminal size */
  term.col = col;
  term.row = row;
  term.scr = 0;
  /* reset scrolling region */
  tsetscroll(0, row - 1);
  /* make use of the LIMIT in tmoveto */
  term.c.state &= ~CURSOR_WRAPNEXT;
  LIMIT(term.c.x, 0, col - 1);
  LIMIT(term.c.y, 0, row - 1);
  selclear();
  textreset();
  tfulldirt();
}

void
resettitle(void) {
  xsettitle(NULL);
}

void
drawregion(int x1, int y1, int x2, int y2) {
  static Line buf;
  static int bufsiz;
  int y;

  if (bufsiz < term.col) {
    bufsiz = term.col;
    buf = xrealloc(buf, bufsiz * sizeof(Glyph));
  }

  for (y = y1; y < y2; y++) {
    if (!term.dirty[y])
      continue;

    term.dirty[y] = 0;
    memcpy(buf, VLINE(y), term.col * sizeof(Glyph));
    extdecorate(buf, y);
    xdrawline(buf, x1, y, x2);
  }
}

void
draw(void) {
  static Line buf;
  static int bufsiz;
  int cx, cy, ocx = term.ocx, ocy = term.ocy, vis, cw;

  if (!xstartdraw())
    return;

  if (term.scr || extactive())
    tfulldirt();

  /* the old cursor position is redrawn without the cursor */
  if (BETWEEN(term.ocy, 0, term.row - 1))
    term.dirty[term.ocy] = 1;

  vis = extcursor(&cx, &cy);
  if (vis) {
    if (cx > 0 && (VLINE(cy)[cx].mode & ATTR_WDUMMY))
      cx--;
    /* like urxvt, the cursor covers a whole stored tab */
    while (cx > 0 && (VLINE(cy)[cx].mode & ATTR_TABPAD))
      cx--;
    for (cw = 1; cx + cw < term.col && (VLINE(cy)[cx + cw].mode & ATTR_TABPAD);
         cw++)
      ;
    xsetcursorcells(VLINE(cy)[cx].u == '\t' ? cw : 0);
    term.dirty[cy] = 1;
  }

  drawregion(0, 0, term.col, term.row);

  if (vis) {
    if (bufsiz < term.col) {
      bufsiz = term.col;
      buf = xrealloc(buf, bufsiz * sizeof(Glyph));
    }
    memcpy(buf, VLINE(cy), term.col * sizeof(Glyph));
    extdecorate(buf, cy);
    xdrawcursor(cx, cy, buf[cx], cx, cy, buf[cx]);
    term.ocx = cx;
    term.ocy = cy;
  } else {
    term.ocx = term.ocy = -1;
    xnocursor();
  }
  xfinishdraw();
  if (vis && (ocx != term.ocx || ocy != term.ocy))
    xximspot(term.ocx, term.ocy);
}

void
redraw(void) {
  tfulldirt();
  draw();
}

#include "ext.c"
