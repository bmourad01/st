/* See LICENSE for license details. */
#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/Xft/Xft.h>
#include <X11/Xlib.h>
#include <X11/cursorfont.h>
#include <X11/keysym.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <signal.h>
#include <strings.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

char *argv0;
#include "arg.h"
#include "image.h"
#include "st.h"
#include "win.h"

/* types used in config.h */
typedef struct {
  uint mod;
  KeySym keysym;
  void (*func)(const Arg *);
  const Arg arg;
} Shortcut;

typedef struct {
  uint mod;
  uint button;
  void (*func)(const Arg *);
  const Arg arg;
  uint release;
} MouseShortcut;

typedef struct {
  KeySym k;
  uint mask;
  char *s;
  /* three-valued logic variables: 0 indifferent, 1 on, -1 off */
  signed char appkey;    /* application keypad */
  signed char appcursor; /* application cursor */
} Key;

/* X modifiers */
#define XK_ANY_MOD UINT_MAX
#define XK_NO_MOD 0
#define XK_SWITCH_MOD (1 << 13 | 1 << 14)

#define KBUFSZ 512
#define MATCHERMETA (1 << 15) /* replaced by the real Meta mask */
#define LIMIT_RET(x, a, b) ((x) < (a) ? (a) : (x) > (b) ? (b) : (x))

/* urxvt perl extensions that have a C implementation here */
enum {
  EXT_SELECTION = 1 << 0,
  EXT_READLINE = 1 << 1,
  EXT_SEARCHABLE = 1 << 2,
  EXT_CONFIRMPASTE = 1 << 3,
  EXT_MATCHER = 1 << 4,
  EXT_RESIZEFONT = 1 << 5,
  EXT_KBDSELECT = 1 << 6,
  EXT_OPTIONPOPUP = 1 << 7,
  EXT_SELPOPUP = 1 << 8,
};

/* function definitions used in config.h */
static void clipcopy(const Arg *);
static void clippaste(const Arg *);
static void numlock(const Arg *);
static void selpaste(const Arg *);
static void ttysend(const Arg *);
static int extenabled(int);
static void resizefont(const char *);
void ttywriteuser(const char *, size_t);

/* config.h for applying patches and the configuration. */
#include "config.h"

/* XEMBED messages */
#define XEMBED_FOCUS_IN 4
#define XEMBED_FOCUS_OUT 5

/* macros */
#define IS_SET(flag) ((win.mode & (flag)) != 0)
#define TRUERED(x) (((x) & 0xff0000) >> 8)
#define TRUEGREEN(x) (((x) & 0xff00))
#define TRUEBLUE(x) (((x) & 0xff) << 8)

typedef XftDraw *Draw;
typedef XftColor Color;
typedef XftGlyphFontSpec GlyphFontSpec;

/* Purely graphic info */
typedef struct {
  int tw, th; /* tty width and height */
  int w, h;   /* window width and height */
  int ch;     /* char height */
  int cw;     /* char width  */
  int mode;   /* window state/mode flags */
  int cursor; /* cursor style */
} TermWindow;

typedef struct {
  Display *dpy;
  Colormap cmap;
  Window top; /* top level window, WINDOWID */
  Window win; /* the text window, a child of top (like urxvt's vt) */
  Drawable buf;
  GlyphFontSpec *specbuf; /* font spec buffer used for rendering */
  Atom xembed, wmdeletewin, netwmname, netwmiconname, netwmpid;
  struct {
    XIM xim;
    XIC xic;
    XPoint spot;
    XVaNestedList spotlist;
  } ime;
  Draw draw;
  Visual *vis;
  XSetWindowAttributes attrs;
  int scr;
  int isfixed;                            /* is fixed geometry? */
  int l, t;                               /* left and top offset */
  int gm;                                 /* geometry mask */
  int depth;                              /* bit depth */
  uint metamask, numlockmask, level3mask; /* rxvt_term::get_ourmods */
} XWindow;

typedef struct {
  Atom xtarget;
  char *primary, *clipboard;
  struct timespec tclick1;
  struct timespec tclick2;
} XSelection;

/* Font structure */
#define Font Font_
typedef struct {
  int height;
  int width;
  int ascent;
  int descent;
  int badslant;
  int badweight;
  short lbearing;
  short rbearing;
  XftFont *match;
  FcFontSet *set;
  FcPattern *pattern;
} Font;

/* Drawing Context */
typedef struct {
  Color *col;
  size_t collen;
  Font font, bfont, ifont, ibfont;
  GC gc;
} DC;

static inline ushort sixd_to_16bit(int);
static int glyphoffset(XftFont *, FT_UInt, float);
static void xdrawbuiltin(const Glyph *, int, int, int, Color *);
static void xdrawimages(const Glyph *, int, int, int);

/* how a cell is drawn, per cell of the run being drawn */
enum { CELL_FONT, CELL_SPACE, CELL_RECT, CELL_LINEDRAW, CELL_IMAGE };
static uchar *cellkind;
static int xmakeglyphfontspecs(XftGlyphFontSpec *, const Glyph *, int, int,
                               int);
static void xdrawglyphfontspecs(const XftGlyphFontSpec *, Glyph, int, int, int,
                                const Glyph *, int);
static void xdrawglyph(Glyph, int, int);
static void xclear(int, int, int, int);
static int xgeommasktogravity(int);
static int ximopen(Display *);
static void ximinstantiate(Display *, XPointer, XPointer);
static void ximdestroy(XIM, XPointer, XPointer);
static int xicdestroy(XIC, XPointer, XPointer);
static void xinit(int, int);
static void cresize(int, int);
static void xresize(int, int);
static void xhints(void);
static int xloadcolor(int, const char *, Color *);
static int xloadfont(Font *, FcPattern *);
static void xloadfonts(const char *);
static void xunloadfont(Font *);
static void xunloadfonts(void);
static void xsetenv(void);
static void xsetalpha(void);
static void xdamageall(void);
static void xdamage(int, int, int);
static void xdamageline(const Glyph *, int, int, int);
static int fulldamage = 1;
static int lastcx, lastcy = -1, lastcw; /* where the cursor was drawn */
static void xseturgency(int);

static void expose(XEvent *);
static void visibility(XEvent *);
static void unmap(XEvent *);
static void kpress(XEvent *);
static void krelease(XEvent *);
static void cmessage(XEvent *);
static void resize(XEvent *);
static void focus(XEvent *);
static void brelease(XEvent *);
static void bpress(XEvent *);
static void bmotion(XEvent *);
static void propnotify(XEvent *);
static void selnotify(XEvent *);
static void selclear_(XEvent *);
static void selrequest(XEvent *);
static void setsel(char *, Time);
static void mousereport(XEvent *);
static int match(uint, uint);

static void run(void);
static void usage(void);

static void (*handler[LASTEvent])(XEvent *) = {
  [KeyPress] = kpress,
  [KeyRelease] = krelease,
  [ClientMessage] = cmessage,
  [ConfigureNotify] = resize,
  [VisibilityNotify] = visibility,
  [UnmapNotify] = unmap,
  [Expose] = expose,
  [FocusIn] = focus,
  [FocusOut] = focus,
  [MotionNotify] = bmotion,
  [ButtonPress] = bpress,
  [ButtonRelease] = brelease,
  /*
   * Uncomment if you want the selection to disappear when you select something
   * different in another window.
   */
  [SelectionClear] = selclear_,
  [SelectionNotify] = selnotify,
  /*
   * PropertyNotify is only turned on when there is some INCR transfer happening
   * for the selection retrieval.
   */
  [PropertyNotify] = propnotify,
  [SelectionRequest] = selrequest,
};

/* Globals */
static DC dc;
static XWindow xw;
static XSelection xsel;
static TermWindow win;

/* Font Ring Cache */
enum { FRC_NORMAL, FRC_ITALIC, FRC_BOLD, FRC_ITALICBOLD };

typedef struct {
  XftFont *font;
  int flags;
  Rune unicodep;
} Fontcache;

/* Fontcache is an array now. A new font will be appended to the array. */
static Fontcache *frc = NULL;
static int frclen = 0;
static int frccap = 0;
static char *fontres = NULL;        /* the urxvt font resource */
static char *fontresdefault = NULL; /* for resize-font:reset */
static struct timespec fontovtimer; /* resize-font:show timeout */
static int timerfired;

static char *opt_class = NULL;
static char **opt_cmd = NULL;
static char *opt_embed = NULL;
static char *opt_font = NULL;
static char *opt_io = NULL;
static char *opt_line = NULL;
static char *opt_name = NULL;
static char *opt_title = NULL;
static char *opt_geometry = NULL;

void
clipcopy(const Arg *dummy) {
  Atom clipboard;

  /* urxvt: only if there is a selection, otherwise leave it alone */
  if (xsel.primary != NULL) {
    free(xsel.clipboard);
    xsel.clipboard = xstrdup(xsel.primary);
    clipboard = XInternAtom(xw.dpy, "CLIPBOARD", 0);
    XSetSelectionOwner(xw.dpy, clipboard, xw.top, CurrentTime);
  }
}

void
clippaste(const Arg *dummy) {
  Atom clipboard;

  clipboard = XInternAtom(xw.dpy, "CLIPBOARD", 0);
  XConvertSelection(xw.dpy, clipboard, xsel.xtarget, clipboard, xw.top,
                    CurrentTime);
}

void
selpaste(const Arg *dummy) {
  XConvertSelection(xw.dpy, XA_PRIMARY, xsel.xtarget, XA_PRIMARY, xw.top,
                    CurrentTime);
}

void
numlock(const Arg *dummy) {
  win.mode ^= MODE_NUMLOCK;
}

void
ttysend(const Arg *arg) {
  ttywrite(arg->s, strlen(arg->s), 1);
}

static struct timespec
tsadd(struct timespec t, double ms) {
  t.tv_sec += (long)(ms / 1000);
  t.tv_nsec += (long)((ms - 1000 * (long)(ms / 1000)) * 1E6);
  if (t.tv_nsec >= 1000000000L) {
    t.tv_sec++;
    t.tv_nsec -= 1000000000L;
  }
  return t;
}

static int
timeractive(struct timespec t) {
  return t.tv_sec || t.tv_nsec;
}

static int extensions;

int
extenabled(int ext) {
  return (extensions & ext) != 0;
}

/* st's own keyboard shortcuts from config.h */
static int
shortcut(KeySym ksym, uint state) {
  Shortcut *bp;

  for (bp = shortcuts; bp < shortcuts + LEN(shortcuts); bp++) {
    if (bp->func && ksym == bp->keysym && match(bp->mod, state)) {
      bp->func(&(bp->arg));
      return 1;
    }
  }
  return 0;
}

/* rxvt_term::get_ourmods */
static void
getourmods(void) {
  static const uint masks[] = {Mod1Mask, Mod2Mask, Mod3Mask, Mod4Mask,
                               Mod5Mask};
  XModifierKeymap *map;
  KeyCode *kc;
  KeySym sym;
  int i, j, k, realmeta = 0, realalt = 0, requested = 0;
  const char *cm;

  if (modifier && strlen(modifier) == 4 && !strncasecmp(modifier, "mod", 3) &&
      BETWEEN(modifier[3], '1', '5'))
    requested = modifier[3] - '0';

  map = XGetModifierMapping(xw.dpy);
  kc = map->modifiermap;
  for (i = 1; i < 6; i++) {
    k = (i + 2) * map->max_keypermod; /* skip shift/lock/control */
    for (j = map->max_keypermod; j--; k++) {
      if (kc[k] == 0)
        break;
      sym = XkbKeycodeToKeysym(xw.dpy, kc[k], 0, 0);
      switch (sym) {
      case XK_Num_Lock:
        xw.numlockmask = masks[i - 1];
        continue;
      case XK_ISO_Level3_Shift:
        xw.level3mask = masks[i - 1];
        continue;
      case XK_Meta_L:
      case XK_Meta_R:
        cm = "meta";
        realmeta = i;
        break;
      case XK_Alt_L:
      case XK_Alt_R:
        cm = "alt";
        realalt = i;
        break;
      case XK_Super_L:
      case XK_Super_R:
        cm = "super";
        break;
      case XK_Hyper_L:
      case XK_Hyper_R:
        cm = "hyper";
        break;
      default:
        continue;
      }
      if (modifier && !strncasecmp(modifier, cm, strlen(cm)))
        requested = i;
    }
  }
  XFreeModifiermap(map);

  i = requested ? requested : realmeta ? realmeta : realalt ? realalt : 0;
  xw.metamask = i ? masks[i - 1] : Mod1Mask;
}

/* ------------------------------------------------------------------ */
/* mouse, ported from rxvt-unicode (command.C)                          */
/* ------------------------------------------------------------------ */

static struct {
  int clicks;
  uint button;
  Time time;
  uint state;
} mev = {0, AnyButton, 0, 0};
static int bypasskeystate;
static uint buttons; /* bit field of pressed buttons */

static struct {
  int active;
  int lines;
  int x, y, state;
  struct timespec next;
} selscroll;

static struct {
  int speed;
  struct timespec next;
} slipwheel;

static int
evcolx(int x) {
  x -= borderpx;
  return x < 0 ? -1 : x / win.cw; /* Pixel2Col */
}

static int
evrowy(int y) {
  y -= borderpx;
  return y < 0 ? -1 : y / win.ch; /* Pixel2Row */
}

/*
 * Mouse reporting as in upstream st: motion is reported with the buttons
 * that are actually held (or as "no button"). urxvt reports motion with the
 * last pressed button, which after a wheel event makes applications using
 * any-event tracking (1003) scroll whenever the mouse moves.
 */
void
mousereport(XEvent *e) {
  int len, btn, code;
  int x = LIMIT_RET(evcolx(e->xbutton.x), 0, tiscols() - 1);
  int y = LIMIT_RET(evrowy(e->xbutton.y), 0, tisrows() - 1);
  int state = e->xbutton.state;
  char buf[64];
  static int ox, oy;

  if (e->type == MotionNotify) {
    if (x == ox && y == oy)
      return;
    if (!IS_SET(MODE_MOUSEMOTION) && !IS_SET(MODE_MOUSEMANY))
      return;
    /* MODE_MOUSEMOTION: no reporting if no button is pressed */
    if (IS_SET(MODE_MOUSEMOTION) && buttons == 0)
      return;
    /* Set btn to lowest-numbered pressed button, or 12 if no
     * buttons are pressed. */
    for (btn = 1; btn <= 11 && !(buttons & (1 << (btn - 1))); btn++)
      ;
    code = 32;
  } else {
    btn = e->xbutton.button;
    /* Only buttons 1 through 11 can be encoded */
    if (btn < 1 || btn > 11)
      return;
    if (e->type == ButtonRelease) {
      /* MODE_MOUSEX10: no button release reporting */
      if (IS_SET(MODE_MOUSEX10))
        return;
      /* Don't send release events for the scroll wheel */
      if (btn >= 4 && btn <= 7)
        return;
    }
    code = 0;
  }

  ox = x;
  oy = y;

  /* Encode btn into code. If no button is pressed for a motion event in
   * MODE_MOUSEMANY, then encode it as a release. */
  if ((!IS_SET(MODE_MOUSESGR) && e->type == ButtonRelease) || btn == 12)
    code += 3;
  else if (btn >= 8)
    code += 128 + btn - 8;
  else if (btn >= 4)
    code += 64 + btn - 4;
  else
    code += btn - 1;

  if (!IS_SET(MODE_MOUSEX10)) {
    code += ((state & ShiftMask) ? 4 : 0) +
            ((state & Mod1Mask) ? 8 : 0) /* meta key: alt */
            + ((state & ControlMask) ? 16 : 0);
  }

  if (IS_SET(MODE_MOUSESGR)) {
    len = snprintf(buf, sizeof(buf), "\033[<%d;%d;%d%c", code, x + 1, y + 1,
                   e->type == ButtonRelease ? 'm' : 'M');
  } else if (IS_SET(MODE_MOUSEURXVT)) {
    len = snprintf(buf, sizeof(buf), "\033[%d;%d;%dM", 32 + code, x + 1, y + 1);
  } else if (IS_SET(MODE_MOUSEUTF8)) {
    len = snprintf(buf, sizeof(buf), "\033[M");
    len += utf8encode(32 + code, buf + len);
    len += utf8encode(32 + x + 1, buf + len);
    len += utf8encode(32 + y + 1, buf + len);
  } else if (x < 223 && y < 223) {
    len = snprintf(buf, sizeof(buf), "\033[M%c%c%c", 32 + code, 32 + x + 1,
                   32 + y + 1);
  } else {
    return;
  }

  ttywrite(buf, len, 0);
}

static int
inwindow(int x, int y) {
  return BETWEEN(x, 0, win.w - 1) && BETWEEN(y, 0, win.h - 1);
}

static int
mousecol_(XEvent *e) {
  return LIMIT_RET(evcolx(e->xbutton.x), 0, tiscols());
}

static int
mouserow_(XEvent *e) {
  return LIMIT_RET(evrowy(e->xbutton.y), 0, tisrows() - 1);
}

void
bpress(XEvent *e) {
  XButtonEvent *ev = &e->xbutton;
  int reportmode = 0, clickintime, col, row, rect;
  uint mods = ShiftMask | ControlMask | xw.metamask | xw.level3mask;

  /* like st, Shift bypasses the mouse reporting */
  bypasskeystate = ev->state & ShiftMask;
  if (!bypasskeystate)
    reportmode = IS_SET(MODE_MOUSE);

  col = LIMIT_RET(evcolx(ev->x), 0, tiscols() - 1);
  row = mouserow_(e);

  /* HOOK_BUTTON_PRESS: matcher, readline */
  if (matcherpress(ev->button, ev->state, col, row))
    return;
  if (ev->button == Button1 && (ev->state & mods) == ShiftMask &&
      readlineclick(col, row))
    return;

  if (BETWEEN(ev->button, 1, 11))
    buttons |= 1 << (ev->button - 1);

  clickintime = ev->time - mev.time < multiclicktime;

  if (reportmode) {
    mousereport(e);
  } else {
    if (ev->button != mev.button)
      mev.clicks = 0;

    switch (ev->button) {
    case Button1:
      /* allow meta + click to select rectangular areas */
      rect = !!(ev->state & xw.metamask);

      /* allow shift+left click to extend selection */
      if ((ev->state & ShiftMask) && !IS_SET(MODE_MOUSE)) {
        selsetrect(rect);
        if (mev.button == Button1 && clickintime)
          selrotate(mousecol_(e), row);
        else
          selextend(mousecol_(e), row, 1);
      } else {
        if (mev.button == Button1 && clickintime)
          mev.clicks++;
        else
          mev.clicks = 1;
        mev.clicks = selclick(mev.clicks, col, row, rect);
      }
      mev.button = Button1;
      break;
    case Button3:
      if (mev.button == Button3 && clickintime)
        selrotate(mousecol_(e), row);
      else
        selextend(mousecol_(e), row, 1);
      mev.button = Button3;
      break;
    }
  }

  mev.time = ev->time;
}

void
brelease(XEvent *e) {
  XButtonEvent *ev = &e->xbutton;
  int reportmode = 0, lines, row;
  struct timespec now;

  if (BETWEEN(ev->button, 1, 11))
    buttons &= ~(1 << (ev->button - 1));

  if (!bypasskeystate)
    reportmode = IS_SET(MODE_MOUSE);

  selscroll.active = 0;

  row = mouserow_(e);

  /* HOOK_BUTTON_RELEASE: matcher */
  if (matcherrelease(ev->button, ev->state,
                     LIMIT_RET(evcolx(ev->x), 0, tiscols() - 1), row))
    return;

  if (reportmode) {
    mousereport(e);
    return;
  }

  /*
   * dumb hack to compensate for the failure of click-and-drag
   * when overriding mouse reporting
   */
  if (IS_SET(MODE_MOUSE) && bypasskeystate && ev->button == Button1 &&
      mev.clicks <= 1)
    selextend(mousecol_(e), row, 0);

  switch (ev->button) {
  case Button1:
  case Button3:
    if (selmakeready())
      setsel(getsel(), ev->time);
    break;
  case Button2:
    if (inwindow(ev->x, ev->y)) {
      if (ev->state & xw.metamask)
        clippaste(NULL);
      else
        selpaste(NULL);
    }
    break;
  case Button4:
  case Button5:
    if (ev->state & ShiftMask)
      lines = 1;
    else if (mousewheelscrollpage)
      lines = tisrows() - 1;
    else
      lines = 5;
    lines = ev->button == Button4 ? lines : -lines;

    if (secondarywheel && tisaltscreen()) {
      /* secondaryWheel: cursor keys on the alternate screen */
      lines = abs(lines);
      while (lines--)
        ttywrite(ev->button == Button4
                   ? (IS_SET(MODE_APPCURSOR) ? "\033OA" : "\033[A")
                   : (IS_SET(MODE_APPCURSOR) ? "\033OB" : "\033[B"),
                 3, 0);
    } else if (ev->state & ControlMask) {
      /* MOUSE_SLIP_WHEELING */
      slipwheel.speed += ev->button == Button4 ? 1 : -1;
      LIMIT(slipwheel.speed, -tisrows(), tisrows());
      if (!timeractive(slipwheel.next)) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        slipwheel.next = tsadd(now, 50);
      }
    } else {
      kscroll(lines);
    }
    break;
  }
}

void
bmotion(XEvent *e) {
  XButtonEvent *ev = &e->xbutton;
  Window r, c;
  int rx, ry, dist, row;
  uint state;
  struct timespec now;

  if (IS_SET(MODE_MOUSE) && !(ev->state & ShiftMask)) {
    mousereport(e);
    return;
  }

  if (matcherpending())
    return;

  if (!(ev->state & (Button1Mask | Button3Mask)))
    return;

  while (XCheckTypedWindowEvent(xw.dpy, xw.top, MotionNotify, e))
    ;
  XQueryPointer(xw.dpy, xw.top, &r, &c, &rx, &ry, &ev->x, &ev->y, &state);
  ev->state = state;

  row = LIMIT_RET(evrowy(ev->y), 0, tisrows() - 1);
  selextend(mousecol_(e), row, ev->state & Button3Mask ? 2 : 0);

  /* SELECTION_SCROLLING */
  if (ev->y < borderpx || evrowy(ev->y) > tisrows() - 1) {
    if (!selscroll.active) {
      clock_gettime(CLOCK_MONOTONIC, &now);
      selscroll.next = tsadd(now, 330);
      selscroll.active = 1;
    }
    selscroll.x = ev->x;
    selscroll.y = ev->y;
    selscroll.state = (ev->state & Button3Mask) ? 2 : 0;

    if (ev->y < borderpx)
      dist = borderpx - ev->y;
    else
      dist = ev->y - (borderpx + win.th);
    selscroll.lines = MIN(dist / win.ch / 3 + 1, 8);
    if (ev->y >= borderpx)
      selscroll.lines = -selscroll.lines;
  } else {
    selscroll.active = 0;
  }
}

/* the timers of the urxvt event loop, returns the ms until the next one */
static double
runtimers(struct timespec now) {
  double timeout = -1, t;
  int row;

  if (selscroll.active) {
    if ((t = TIMEDIFF(selscroll.next, now)) <= 0) {
      timerfired = 1;
      if (kscroll(selscroll.lines)) {
        row = LIMIT_RET(evrowy(selscroll.y), 0, tisrows() - 1);
        selextend(LIMIT_RET(evcolx(selscroll.x), 0, tiscols()), row,
                  selscroll.state);
        selscroll.next = tsadd(now, 50);
        t = 50;
      } else {
        selscroll.active = 0;
        t = -1;
      }
    }
    if (t >= 0 && (timeout < 0 || t < timeout))
      timeout = t;
  }

  if (timeractive(slipwheel.next)) {
    if ((t = TIMEDIFF(slipwheel.next, now)) <= 0) {
      timerfired = 1;
      kscroll(slipwheel.speed);
      if (tscrolloffset() == thistlen() || tscrolloffset() == 0 ||
          slipwheel.speed == 0) {
        slipwheel.speed = 0;
        slipwheel.next = (struct timespec){0};
        t = -1;
      } else {
        slipwheel.next = tsadd(now, 50);
        t = 50;
      }
    }
    if (t >= 0 && (timeout < 0 || t < timeout))
      timeout = t;
  }

  if (timeractive(fontovtimer)) {
    if ((t = TIMEDIFF(fontovtimer, now)) <= 0) {
      timerfired = 1;
      fontoverlay(NULL, NULL, 0);
      fontovtimer = (struct timespec){0};
      t = -1;
    }
    if (t >= 0 && (timeout < 0 || t < timeout))
      timeout = t;
  }

  return timeout;
}

void
krelease(XEvent *ev) {
  XKeyEvent *e = &ev->xkey;
  KeySym keysym = XLookupKeysym(e, e->state & ShiftMask ? 1 : 0);

  /* MOUSE_SLIP_WHEELING */
  if (!(e->state & ControlMask)) {
    slipwheel.next = (struct timespec){0};
  } else if (keysym == XK_Control_L || keysym == XK_Control_R) {
    slipwheel.speed = 0;
  }
}

void
propnotify(XEvent *e) {
  XPropertyEvent *xpev;
  Atom clipboard = XInternAtom(xw.dpy, "CLIPBOARD", 0);

  xpev = &e->xproperty;
  if (xpev->state == PropertyNewValue &&
      (xpev->atom == XA_PRIMARY || xpev->atom == clipboard)) {
    selnotify(e);
  }
}

/* rxvt_term::paste: the tt_paste hook (confirm-paste), then tt_paste */
static void
paste(const char *data, size_t len) {
  if (confirmpaste(data, len))
    return;
  ttypaste(data, len);
}

void
selnotify(XEvent *e) {
  static char *buf;
  static size_t buflen;
  static int incr;
  ulong nitems, ofs, rem;
  int format;
  uchar *data;
  Atom type, incratom, property = None;
  size_t n;

  incratom = XInternAtom(xw.dpy, "INCR", 0);

  ofs = 0;
  if (e->type == SelectionNotify)
    property = e->xselection.property;
  else if (e->type == PropertyNotify)
    property = e->xproperty.atom;

  if (property == None)
    return;

  do {
    if (XGetWindowProperty(xw.dpy, xw.top, property, ofs, BUFSIZ / 4, False,
                           AnyPropertyType, &type, &format, &nitems, &rem,
                           &data)) {
      fprintf(stderr, "Clipboard allocation failed\n");
      return;
    }

    if (e->type == PropertyNotify && nitems == 0 && rem == 0) {
      /*
       * If there is some PropertyNotify with no data, then
       * this is the signal of the selection owner that all
       * data has been transferred. We won't need to receive
       * PropertyNotify events anymore.
       */
      MODBIT(xw.attrs.event_mask, 0, PropertyChangeMask);
      XChangeWindowAttributes(xw.dpy, xw.top, CWEventMask, &xw.attrs);
      incr = 0;
    }

    if (type == incratom) {
      /*
       * Activate the PropertyNotify events so we receive
       * when the selection owner does send us the next
       * chunk of data.
       */
      MODBIT(xw.attrs.event_mask, 1, PropertyChangeMask);
      XChangeWindowAttributes(xw.dpy, xw.top, CWEventMask, &xw.attrs);
      incr = 1;

      /*
       * Deleting the property is the transfer start signal.
       */
      XDeleteProperty(xw.dpy, xw.top, (int)property);
      XFree(data);
      continue;
    }

    /* collect the whole paste, the extensions want to see it */
    n = nitems * format / 8;
    buf = xrealloc(buf, buflen + n + 1);
    memcpy(buf + buflen, data, n);
    buflen += n;
    XFree(data);
    /* number of 32-bit chunks returned */
    ofs += nitems * format / 32;
  } while (rem > 0);

  /*
   * Deleting the property again tells the selection owner to send the
   * next data chunk in the property.
   */
  XDeleteProperty(xw.dpy, xw.top, (int)property);

  if (!incr) {
    if (buflen)
      paste(buf, buflen);
    free(buf);
    buf = NULL;
    buflen = 0;
  }
}

void
xclipcopy(void) {
  clipcopy(NULL);
}

void
xsetclipboard(char *str) {
  Atom clipboard;

  free(xsel.clipboard);
  xsel.clipboard = str;
  clipboard = XInternAtom(xw.dpy, "CLIPBOARD", 0);
  XSetSelectionOwner(xw.dpy, clipboard, xw.top, CurrentTime);
}

void
xpasteprimary(void) {
  selpaste(NULL);
}

int
xgetmode(void) {
  return win.mode;
}

void
selclear_(XEvent *e) {
  /* rxvt_term::selection_clear: somebody else owns the selection now */
  if (e->xselectionclear.selection == XA_PRIMARY) {
    free(xsel.primary);
    xsel.primary = NULL;
    selhide();
  } else {
    free(xsel.clipboard);
    xsel.clipboard = NULL;
  }
}

void
selrequest(XEvent *e) {
  XSelectionRequestEvent *xsre;
  XSelectionEvent xev;
  Atom xa_targets, string, clipboard;
  char *seltext;

  xsre = (XSelectionRequestEvent *)e;
  xev.type = SelectionNotify;
  xev.requestor = xsre->requestor;
  xev.selection = xsre->selection;
  xev.target = xsre->target;
  xev.time = xsre->time;
  if (xsre->property == None)
    xsre->property = xsre->target;

  /* reject */
  xev.property = None;

  xa_targets = XInternAtom(xw.dpy, "TARGETS", 0);
  if (xsre->target == xa_targets) {
    /* respond with the supported type */
    string = xsel.xtarget;
    XChangeProperty(xsre->display, xsre->requestor, xsre->property, XA_ATOM, 32,
                    PropModeReplace, (uchar *)&string, 1);
    xev.property = xsre->property;
  } else if (xsre->target == xsel.xtarget || xsre->target == XA_STRING) {
    /*
     * xith XA_STRING non ascii characters may be incorrect in the
     * requestor. It is not our problem, use utf8.
     */
    clipboard = XInternAtom(xw.dpy, "CLIPBOARD", 0);
    if (xsre->selection == XA_PRIMARY) {
      seltext = xsel.primary;
    } else if (xsre->selection == clipboard) {
      seltext = xsel.clipboard;
    } else {
      fprintf(stderr, "Unhandled clipboard selection 0x%lx\n", xsre->selection);
      return;
    }
    if (seltext != NULL) {
      XChangeProperty(xsre->display, xsre->requestor, xsre->property,
                      xsre->target, 8, PropModeReplace, (uchar *)seltext,
                      strlen(seltext));
      xev.property = xsre->property;
    }
  }

  /* all done, send a notification to the listener */
  if (!XSendEvent(xsre->display, xsre->requestor, 1, 0, (XEvent *)&xev))
    fprintf(stderr, "Error sending SelectionNotify event\n");
}

void
setsel(char *str, Time t) {
  if (!str)
    return;

  free(xsel.primary);
  xsel.primary = str;

  XSetSelectionOwner(xw.dpy, XA_PRIMARY, xw.top, t);
  if (XGetSelectionOwner(xw.dpy, XA_PRIMARY) != xw.top) {
    free(xsel.primary);
    xsel.primary = NULL;
    selhide();
  }
}

void
xsetsel(char *str) {
  setsel(str, CurrentTime);
}

void
cresize(int width, int height) {
  int col, row;

  if (width != 0)
    win.w = width;
  if (height != 0)
    win.h = height;

  col = (win.w - 2 * borderpx) / win.cw;
  row = (win.h - 2 * borderpx) / win.ch;
  col = MAX(1, col);
  row = MAX(1, row);

  tresize(col, row);
  xresize(col, row);
  ttyresize(win.tw, win.th);
}

void
xresize(int col, int row) {
  win.tw = col * win.cw;
  win.th = row * win.ch;

  XFreePixmap(xw.dpy, xw.buf);
  XResizeWindow(xw.dpy, xw.win, win.w, win.h);
  xdamageall();
  xw.buf = XCreatePixmap(xw.dpy, xw.win, win.w, win.h, xw.depth);
  XftDrawChange(xw.draw, xw.buf);
  xclear(0, 0, win.w, win.h);

  /* resize to new width */
  xw.specbuf = xrealloc(xw.specbuf, col * sizeof(GlyphFontSpec));
  cellkind = xrealloc(cellkind, col + 2);
}

ushort
sixd_to_16bit(int x) {
  return x == 0 ? 0 : 0x3737 + 0x2828 * x;
}

int
xloadcolor(int i, const char *name, Color *ncolor) {
  XRenderColor color = {.alpha = 0xffff};

  if (!name) {
    if (BETWEEN(i, 16, 255)) {  /* 256 color */
      if (i < 6 * 6 * 6 + 16) { /* same colors as xterm */
        color.red = sixd_to_16bit(((i - 16) / 36) % 6);
        color.green = sixd_to_16bit(((i - 16) / 6) % 6);
        color.blue = sixd_to_16bit(((i - 16) / 1) % 6);
      } else { /* greyscale */
        color.red = 0x0808 + 0x0a0a * (i - (6 * 6 * 6 + 16));
        color.green = color.blue = color.red;
      }
      return XftColorAllocValue(xw.dpy, xw.vis, xw.cmap, &color, ncolor);
    } else
      name = colorname[i];
  }

  return XftColorAllocName(xw.dpy, xw.vis, xw.cmap, name, ncolor);
}

void
xloadcols(void) {
  int i;
  static int loaded;
  Color *cp;

  if (loaded) {
    for (cp = dc.col; cp < &dc.col[dc.collen]; ++cp)
      XftColorFree(xw.dpy, xw.vis, xw.cmap, cp);
  } else {
    dc.collen = MAX(LEN(colorname), 256);
    dc.col = xmalloc(dc.collen * sizeof(Color));
  }

  for (i = 0; i < dc.collen; i++)
    if (!xloadcolor(i, NULL, &dc.col[i])) {
      if (colorname[i])
        die("could not allocate color '%s'\n", colorname[i]);
      else
        die("could not allocate color %d\n", i);
    }
  xsetalpha();
  loaded = 1;
  xdamageall();
}

/* the [alpha] of the urxvt background colour, premultiplied */
static void
xsetalpha(void) {
  Color *c = &dc.col[defaultbg];
  XRenderColor rc;
  double a;

  if (xw.depth != 32 || bgalpha >= 1.0)
    return;
  a = bgalpha < 0 ? 0 : bgalpha;
  rc.red = c->color.red * a;
  rc.green = c->color.green * a;
  rc.blue = c->color.blue * a;
  rc.alpha = 0xffff * a;
  XftColorFree(xw.dpy, xw.vis, xw.cmap, c);
  XftColorAllocValue(xw.dpy, xw.vis, xw.cmap, &rc, c);
  c->pixel = (c->pixel & 0x00FFFFFF) | ((ulong)(uchar)(0xff * a) << 24);
}

int
xgetcolor(int x, unsigned char *r, unsigned char *g, unsigned char *b) {
  if (!BETWEEN(x, 0, dc.collen - 1))
    return 1;

  *r = dc.col[x].color.red >> 8;
  *g = dc.col[x].color.green >> 8;
  *b = dc.col[x].color.blue >> 8;

  return 0;
}

int
xsetcolorname(int x, const char *name) {
  Color ncolor;

  if (!BETWEEN(x, 0, dc.collen - 1))
    return 1;

  if (!xloadcolor(x, name, &ncolor))
    return 1;

  XftColorFree(xw.dpy, xw.vis, xw.cmap, &dc.col[x]);
  dc.col[x] = ncolor;
  if (x == defaultbg)
    xsetalpha();

  xdamageall();
  return 0;
}

/*
 * Absolute coordinates.
 */
void
xclear(int x1, int y1, int x2, int y2) {
  XftDrawRect(xw.draw, &dc.col[IS_SET(MODE_REVERSE) ? defaultfg : defaultbg],
              x1, y1, x2 - x1, y2 - y1);
}

void
xhints(void) {
  XClassHint class = {opt_name ? opt_name : "st", opt_class ? opt_class : "St"};
  XWMHints wm = {.flags = InputHint, .input = 1};
  XSizeHints *sizeh;

  sizeh = XAllocSizeHints();

  sizeh->flags = PSize | PResizeInc | PBaseSize | PMinSize;
  sizeh->height = win.h;
  sizeh->width = win.w;
  sizeh->height_inc = win.ch;
  sizeh->width_inc = win.cw;
  sizeh->base_height = 2 * borderpx;
  sizeh->base_width = 2 * borderpx;
  sizeh->min_height = win.ch + 2 * borderpx;
  sizeh->min_width = win.cw + 2 * borderpx;
  if (xw.isfixed) {
    sizeh->flags |= PMaxSize;
    sizeh->min_width = sizeh->max_width = win.w;
    sizeh->min_height = sizeh->max_height = win.h;
  }
  if (xw.gm & (XValue | YValue)) {
    sizeh->flags |= USPosition | PWinGravity;
    sizeh->x = xw.l;
    sizeh->y = xw.t;
    sizeh->win_gravity = xgeommasktogravity(xw.gm);
  }

  XSetWMProperties(xw.dpy, xw.top, NULL, NULL, NULL, 0, sizeh, &wm, &class);
  XFree(sizeh);
}

int
xgeommasktogravity(int mask) {
  switch (mask & (XNegative | YNegative)) {
  case 0:
    return NorthWestGravity;
  case XNegative:
    return NorthEastGravity;
  case YNegative:
    return SouthWestGravity;
  }

  return SouthEastGravity;
}

/* characters urxvt measures to find the cell size (rxvtfont.C) */
static const FcChar32 extenttestchars[] = {
  '0',    '1',    '8',    'a',    'd',    'x',    'm',
  'y',    'g',    'W',    'X',    '\'',   '_',    0x00cd,
  0x00d5, 0x0114, 0x0177, 0x0643, 0x304c, 0x672c, 0x1f600,
};

/*
 * Font metrics like rxvt_font_xft::load: returns the cell width and the
 * height including the ink of the test characters.
 */
static void
xftmetrics(XftFont *f, int *width, int *height, int *glheight) {
  XGlyphInfo g;
  int i, w, wcw;

  /*
   * Void Linux builds urxvt with font-width-fix.patch and
   * line-spacing-fix.patch: the advance width is used and the
   * line height comes from Xft.
   */
  *width = 0;
  *height = *glheight = MAX(f->ascent + f->descent, f->height);

  for (i = 0; i < LEN(extenttestchars); i++) {
    if (!XftCharExists(xw.dpy, f, extenttestchars[i]))
      continue;
    XftTextExtents32(xw.dpy, f, &extenttestchars[i], 1, &g);
    w = g.xOff;
    wcw = wcwidth(extenttestchars[i]);
    if (wcw > 1)
      w = w / wcw;
    *width = MAX(*width, w);
    *height = MAX(*height, g.height);
    *glheight = MAX(*glheight, g.height - g.y);
  }
  if (!*width)
    *width = f->max_advance_width;
}

/*
 * Open a font, shrinking it until it fits into the cell height like urxvt
 * does for all fonts but the first one.
 */
static XftFont *
xftopenfit(FcPattern *match, int cellh) {
  FcPattern *p;
  XftFont *f;
  int ftheight = 0, width, height, glheight;
  FT_Face face;
  int scalable;

  for (;;) {
    p = FcPatternDuplicate(match);
    if (!(f = XftFontOpenPattern(xw.dpy, p))) {
      FcPatternDestroy(p);
      break;
    }
    scalable = 1;
    if ((face = XftLockFace(f))) {
      scalable = face->face_flags & FT_FACE_FLAG_SCALABLE;
      XftUnlockFace(f);
    }
    xftmetrics(f, &width, &height, &glheight);
    if (cellh <= 0 || (height <= cellh && glheight <= cellh) || height <= 2 ||
        !scalable)
      break;

    if (ftheight) {
      /* take smaller steps near the end */
      if (height > cellh + 1)
        ftheight++;
      if (height > cellh + 2)
        ftheight++;
      if (height > cellh + 3)
        ftheight++;
      ftheight -= height - cellh;
    } else {
      ftheight = cellh - 1;
    }
    if (ftheight < 1) {
      break;
    }
    XftFontClose(xw.dpy, f);
    FcPatternDel(match, FC_PIXEL_SIZE);
    FcPatternDel(match, FC_SIZE);
    FcPatternAddInteger(match, FC_PIXEL_SIZE, ftheight);
  }
  FcPatternDestroy(match);
  return f;
}

int
xloadfont(Font *f, FcPattern *pattern) {
  FcPattern *configured;
  FcPattern *match;
  FcResult result;
  FcValue v;
  int wantattr, haveattr, width, height, glheight;

  /*
   * Manually configure instead of calling XftMatchFont
   * so that we can use the configured pattern for
   * "missing glyph" lookups.
   */
  configured = FcPatternDuplicate(pattern);
  if (!configured)
    return 1;

  if (FcPatternGet(configured, FC_MINSPACE, 0, &v) != FcResultMatch)
    FcPatternAddBool(configured, FC_MINSPACE, 1);

  FcConfigSubstitute(NULL, configured, FcMatchPattern);
  XftDefaultSubstitute(xw.dpy, xw.scr, configured);

  match = FcFontMatch(NULL, configured, &result);
  if (!match) {
    FcPatternDestroy(configured);
    return 1;
  }

  if (!(f->match = XftFontOpenPattern(xw.dpy, match))) {
    FcPatternDestroy(configured);
    FcPatternDestroy(match);
    return 1;
  }

  if ((XftPatternGetInteger(pattern, "slant", 0, &wantattr) ==
       XftResultMatch)) {
    /*
     * Check if xft was unable to find a font with the appropriate
     * slant but gave us one anyway. Try to mitigate.
     */
    if ((XftPatternGetInteger(f->match->pattern, "slant", 0, &haveattr) !=
         XftResultMatch) ||
        haveattr < wantattr) {
      f->badslant = 1;
    }
  }

  if ((XftPatternGetInteger(pattern, "weight", 0, &wantattr) ==
       XftResultMatch)) {
    if ((XftPatternGetInteger(f->match->pattern, "weight", 0, &haveattr) !=
         XftResultMatch) ||
        haveattr != wantattr) {
      f->badweight = 1;
    }
  }

  f->set = NULL;
  f->pattern = configured;

  f->ascent = f->match->ascent;
  f->descent = f->match->descent;
  f->lbearing = 0;
  f->rbearing = f->match->max_advance_width;

  xftmetrics(f->match, &width, &height, &glheight);
  f->height = height;
  f->width = width;

  return 0;
}

/* split "xft:A:pixelsize=11, xft:B:size=11" into fontconfig names */
static int
parsefontlist(const char *res, char ***list) {
  char *s = xstrdup(res), *tok, *p, *save = NULL;
  int n = 0;

  *list = NULL;
  for (tok = strtok_r(s, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
    while (*tok == ' ' || *tok == '\t')
      tok++;
    for (p = tok + strlen(tok); p > tok && (p[-1] == ' ' || p[-1] == '\t');)
      *--p = '\0';
    if (!strncmp(tok, "xft:", 4))
      tok += 4;
    if (!*tok)
      continue;
    *list = xrealloc(*list, (n + 1) * sizeof(char *));
    (*list)[n++] = xstrdup(tok);
  }
  free(s);
  return n;
}

static FcPattern *
fontpattern(const char *name) {
  if (name[0] == '-')
    return XftXlfdParse(name, False, False);
  return FcNameParse((const FcChar8 *)name);
}

/* the other fonts of the urxvt font list are tried before fontconfig */
static void
xloadsparefonts(char **list, int n) {
  static const struct {
    int flags, weight, slant;
  } styles[] = {
    {FRC_NORMAL, -1, -1},
    {FRC_ITALIC, -1, FC_SLANT_ITALIC},
    {FRC_BOLD, FC_WEIGHT_BOLD, -1},
    {FRC_ITALICBOLD, FC_WEIGHT_BOLD, FC_SLANT_ITALIC},
  };
  FcPattern *pattern, *match;
  FcResult result;
  FcValue v;
  XftFont *f;
  int i, s;

  for (i = 0; i < n; i++) {
    for (s = 0; s < LEN(styles); s++) {
      if (!(pattern = fontpattern(list[i])))
        continue;
      if (FcPatternGet(pattern, FC_PIXEL_SIZE, 0, &v) != FcResultMatch &&
          FcPatternGet(pattern, FC_SIZE, 0, &v) != FcResultMatch)
        FcPatternAddDouble(pattern, FC_PIXEL_SIZE, win.ch);
      if (styles[s].weight >= 0) {
        FcPatternDel(pattern, FC_WEIGHT);
        FcPatternAddInteger(pattern, FC_WEIGHT, styles[s].weight);
      }
      if (styles[s].slant >= 0) {
        FcPatternDel(pattern, FC_SLANT);
        FcPatternAddInteger(pattern, FC_SLANT, styles[s].slant);
      }
      if (FcPatternGet(pattern, FC_MINSPACE, 0, &v) != FcResultMatch)
        FcPatternAddBool(pattern, FC_MINSPACE, 1);
      FcConfigSubstitute(NULL, pattern, FcMatchPattern);
      XftDefaultSubstitute(xw.dpy, xw.scr, pattern);
      match = FcFontMatch(NULL, pattern, &result);
      FcPatternDestroy(pattern);
      if (!match || !(f = xftopenfit(match, win.ch)))
        continue;

      if (frclen >= frccap) {
        frccap += 16;
        frc = xrealloc(frc, frccap * sizeof(Fontcache));
      }
      frc[frclen].font = f;
      frc[frclen].flags = styles[s].flags;
      frc[frclen].unicodep = 0;
      frclen++;
    }
  }
}

void
xloadfonts(const char *fontres) {
  FcPattern *pattern;
  char **list;
  int n, i;

  if ((n = parsefontlist(fontres, &list)) == 0)
    die("can't open font %s\n", fontres);

  if (!(pattern = fontpattern(list[0])))
    die("can't open font %s\n", list[0]);

  if (FcPatternGet(pattern, FC_PIXEL_SIZE, 0, &(FcValue){0}) != FcResultMatch &&
      FcPatternGet(pattern, FC_SIZE, 0, &(FcValue){0}) != FcResultMatch)
    FcPatternAddDouble(pattern, FC_PIXEL_SIZE, 12);

  if (xloadfont(&dc.font, pattern))
    die("can't open font %s\n", list[0]);

  /* Setting character width and height (letterSpace, lineSpace). */
  win.cw = MAX(dc.font.width + letterspace, 1);
  win.ch = dc.font.height + linespace;

  FcPatternDel(pattern, FC_SLANT);
  FcPatternAddInteger(pattern, FC_SLANT, FC_SLANT_ITALIC);
  if (xloadfont(&dc.ifont, pattern))
    die("can't open font %s\n", list[0]);

  FcPatternDel(pattern, FC_WEIGHT);
  FcPatternAddInteger(pattern, FC_WEIGHT, FC_WEIGHT_BOLD);
  if (xloadfont(&dc.ibfont, pattern))
    die("can't open font %s\n", list[0]);

  FcPatternDel(pattern, FC_SLANT);
  FcPatternAddInteger(pattern, FC_SLANT, FC_SLANT_ROMAN);
  if (xloadfont(&dc.bfont, pattern))
    die("can't open font %s\n", list[0]);

  FcPatternDestroy(pattern);

  xloadsparefonts(list + 1, n - 1);

  for (i = 0; i < n; i++)
    free(list[i]);
  free(list);
}

void
xunloadfont(Font *f) {
  XftFontClose(xw.dpy, f->match);
  FcPatternDestroy(f->pattern);
  if (f->set)
    FcFontSetDestroy(f->set);
}

void
xunloadfonts(void) {
  /* Free the loaded fonts in the font cache.  */
  while (frclen > 0)
    XftFontClose(xw.dpy, frc[--frclen].font);

  xunloadfont(&dc.font);
  xunloadfont(&dc.bfont);
  xunloadfont(&dc.ifont);
  xunloadfont(&dc.ibfont);
}

/* OSC 710 / resize-font: set a new font, keeping the rows and columns */
static void
setfontres(const char *res) {
  int x, y, x1, y1, dx, dy, oldw = win.w, oldh = win.h;
  uint bw, d, w1, h1;
  Window r, child;

  if (res != fontres) {
    free(fontres);
    fontres = xstrdup(res);
  }
  xunloadfonts();
  xloadfonts(fontres);

  win.w = 2 * borderpx + tiscols() * win.cw;
  win.h = 2 * borderpx + tisrows() * win.ch;
  xhints();

  /* SMART_RESIZE: keep the window edge that is nearer the screen edge */
  XTranslateCoordinates(xw.dpy, xw.top, DefaultRootWindow(xw.dpy), 0, 0, &x, &y,
                        &child);
  XGetGeometry(xw.dpy, xw.top, &r, &x1, &y1, &w1, &h1, &bw, &d);
  x1 = (DisplayWidth(xw.dpy, xw.scr) - oldw) / 2;
  y1 = (DisplayHeight(xw.dpy, xw.scr) - oldh) / 2;
  dx = oldw - win.w;
  dy = oldh - win.h;
  if (x < x1)
    dx = 0;
  else if (x == x1)
    dx /= 2;
  if (y < y1)
    dy = 0;
  else if (y == y1)
    dy /= 2;
  XMoveResizeWindow(xw.dpy, xw.top, x + dx, y + dy, win.w, win.h);

  cresize(win.w, win.h);
  redraw();
}

/* the resize-font extension */
static char *
fontchangesize(const char *res, int delta) {
  char *out = xmalloc(strlen(res) + 64), *o = out;
  const char *p = res;
  long v;
  char *end;

  /* s/(?<=size=)(\d+)/$1+$delta/ge */
  while (*p) {
    if (p - res >= 5 && !strncmp(p - 5, "size=", 5) && isdigit((uchar)*p) &&
        (o - out) < strlen(res) + 48) {
      v = strtol(p, &end, 10);
      o += sprintf(o, "%ld", MAX(v + delta, 1));
      p = end;
      continue;
    }
    *o++ = *p++;
  }
  *o = '\0';
  return out;
}

void
resizefont(const char *arg) {
  static const char *names[] = {
    "font:",
    "boldFont:",
    "italicFont:",
    "boldItalicFont:",
  };
  const char *values[4] = {fontres, "", "", ""};
  struct timespec now;
  char *s;

  if (!strcmp(arg, "bigger") || !strcmp(arg, "smaller")) {
    s = fontchangesize(fontres, !strcmp(arg, "bigger") ? fontstep : -fontstep);
    setfontres(s);
    free(s);
  } else if (!strcmp(arg, "reset")) {
    setfontres(fontresdefault);
  } else if (!strcmp(arg, "show")) {
    fontoverlay(names, values, LEN(names));
    clock_gettime(CLOCK_MONOTONIC, &now);
    fontovtimer = tsadd(now, 1000);
  }
}

int
ximopen(Display *dpy) {
  XIMCallback imdestroy = {.client_data = NULL, .callback = ximdestroy};
  XICCallback icdestroy = {.client_data = NULL, .callback = xicdestroy};

  xw.ime.xim = XOpenIM(xw.dpy, NULL, NULL, NULL);
  if (xw.ime.xim == NULL)
    return 0;

  if (XSetIMValues(xw.ime.xim, XNDestroyCallback, &imdestroy, NULL))
    fprintf(stderr, "XSetIMValues: "
                    "Could not set XNDestroyCallback.\n");

  xw.ime.spotlist = XVaCreateNestedList(0, XNSpotLocation, &xw.ime.spot, NULL);

  if (xw.ime.xic == NULL) {
    xw.ime.xic =
      XCreateIC(xw.ime.xim, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                XNClientWindow, xw.top, XNDestroyCallback, &icdestroy, NULL);
  }
  if (xw.ime.xic == NULL)
    fprintf(stderr, "XCreateIC: Could not create input context.\n");

  return 1;
}

void
ximinstantiate(Display *dpy, XPointer client, XPointer call) {
  if (ximopen(dpy))
    XUnregisterIMInstantiateCallback(xw.dpy, NULL, NULL, NULL, ximinstantiate,
                                     NULL);
}

void
ximdestroy(XIM xim, XPointer client, XPointer call) {
  xw.ime.xim = NULL;
  XRegisterIMInstantiateCallback(xw.dpy, NULL, NULL, NULL, ximinstantiate,
                                 NULL);
  XFree(xw.ime.spotlist);
}

int
xicdestroy(XIC xim, XPointer client, XPointer call) {
  xw.ime.xic = NULL;
  return 1;
}

void
xinit(int cols, int rows) {
  XGCValues gcvalues;
  Cursor cursor;
  Window parent, root;
  pid_t thispid = getpid();
  XColor xmousefg, xmousebg;
  XVisualInfo vis;
  XSetWindowAttributes wattrs;

  xw.scr = XDefaultScreen(xw.dpy);
  root = XRootWindow(xw.dpy, xw.scr);
  if (!(opt_embed && (parent = strtol(opt_embed, NULL, 0))))
    parent = root;

  /* depth 32 gives a visual with an alpha channel */
  if (depth > 0 && XMatchVisualInfo(xw.dpy, xw.scr, depth, TrueColor, &vis)) {
    xw.vis = vis.visual;
    xw.depth = vis.depth;
  } else {
    xw.vis = XDefaultVisual(xw.dpy, xw.scr);
    xw.depth = XDefaultDepth(xw.dpy, xw.scr);
  }
  getourmods();
  matchermask = ShiftMask | ControlMask | xw.metamask | xw.level3mask;
  if (matcherstate & MATCHERMETA)
    matcherstate = (matcherstate & ~MATCHERMETA) | xw.metamask;

  /* font */
  if (!FcInit())
    die("could not init fontconfig.\n");

  fontres = xstrdup(opt_font ? opt_font : font);
  fontresdefault = xstrdup(fontres);
  xloadfonts(fontres);

  /* colors */
  if (xw.vis == XDefaultVisual(xw.dpy, xw.scr))
    xw.cmap = XDefaultColormap(xw.dpy, xw.scr);
  else
    xw.cmap = XCreateColormap(xw.dpy, root, xw.vis, AllocNone);
  xloadcols();

  /* adjust fixed window geometry */
  win.w = 2 * borderpx + cols * win.cw;
  win.h = 2 * borderpx + rows * win.ch;
  if (xw.gm & XNegative)
    xw.l += DisplayWidth(xw.dpy, xw.scr) - win.w - 2;
  if (xw.gm & YNegative)
    xw.t += DisplayHeight(xw.dpy, xw.scr) - win.h - 2;

  /* Events */
  xw.attrs.background_pixel = dc.col[defaultbg].pixel;
  xw.attrs.border_pixel = dc.col[defaultbg].pixel;
  xw.attrs.bit_gravity = NorthWestGravity;
  xw.attrs.event_mask = FocusChangeMask | KeyPressMask | KeyReleaseMask |
                        ExposureMask | VisibilityChangeMask |
                        StructureNotifyMask | ButtonMotionMask |
                        ButtonPressMask | ButtonReleaseMask;
  xw.attrs.colormap = xw.cmap;

  xw.top = XCreateWindow(
    xw.dpy, root, xw.l, xw.t, win.w, win.h, 0, xw.depth, InputOutput, xw.vis,
    CWBackPixel | CWBorderPixel | CWBitGravity | CWEventMask | CWColormap,
    &xw.attrs);
  if (parent != root)
    XReparentWindow(xw.dpy, xw.top, parent, xw.l, xw.t);

  /*
   * Like urxvt, the text is drawn into a child window. Programs drawing
   * images into the terminal (w3mimgdisplay, used by w3m and ranger) use
   * the child of WINDOWID with the depth of its parent.
   */
  wattrs = xw.attrs;
  wattrs.event_mask = ExposureMask;
  xw.win = XCreateWindow(
    xw.dpy, xw.top, 0, 0, win.w, win.h, 0, xw.depth, InputOutput, xw.vis,
    CWBackPixel | CWBorderPixel | CWBitGravity | CWEventMask | CWColormap,
    &wattrs);

  memset(&gcvalues, 0, sizeof(gcvalues));
  gcvalues.graphics_exposures = False;
  dc.gc = XCreateGC(xw.dpy, xw.win, GCGraphicsExposures, &gcvalues);
  fcntl(XConnectionNumber(xw.dpy), F_SETFD, FD_CLOEXEC);
  xw.buf = XCreatePixmap(xw.dpy, xw.win, win.w, win.h, xw.depth);
  XSetForeground(xw.dpy, dc.gc, dc.col[defaultbg].pixel);
  XFillRectangle(xw.dpy, xw.buf, dc.gc, 0, 0, win.w, win.h);

  /* font spec buffer */
  xw.specbuf = xmalloc(cols * sizeof(GlyphFontSpec));
  cellkind = xmalloc(cols + 2);

  /* Xft rendering context */
  xw.draw = XftDrawCreate(xw.dpy, xw.buf, xw.vis, xw.cmap);

  /* input methods */
  if (!ximopen(xw.dpy)) {
    XRegisterIMInstantiateCallback(xw.dpy, NULL, NULL, NULL, ximinstantiate,
                                   NULL);
  }

  /* white cursor, black outline */
  cursor = XCreateFontCursor(xw.dpy, mouseshape);
  XDefineCursor(xw.dpy, xw.win, cursor);

  if (XParseColor(xw.dpy, xw.cmap, colorname[mousefg], &xmousefg) == 0) {
    xmousefg.red = 0xffff;
    xmousefg.green = 0xffff;
    xmousefg.blue = 0xffff;
  }

  if (XParseColor(xw.dpy, xw.cmap, colorname[mousebg], &xmousebg) == 0) {
    xmousebg.red = 0x0000;
    xmousebg.green = 0x0000;
    xmousebg.blue = 0x0000;
  }

  XRecolorCursor(xw.dpy, cursor, &xmousefg, &xmousebg);

  xw.xembed = XInternAtom(xw.dpy, "_XEMBED", False);
  xw.wmdeletewin = XInternAtom(xw.dpy, "WM_DELETE_WINDOW", False);
  xw.netwmname = XInternAtom(xw.dpy, "_NET_WM_NAME", False);
  xw.netwmiconname = XInternAtom(xw.dpy, "_NET_WM_ICON_NAME", False);
  XSetWMProtocols(xw.dpy, xw.top, &xw.wmdeletewin, 1);

  xw.netwmpid = XInternAtom(xw.dpy, "_NET_WM_PID", False);
  XChangeProperty(xw.dpy, xw.top, xw.netwmpid, XA_CARDINAL, 32, PropModeReplace,
                  (uchar *)&thispid, 1);

  win.mode = MODE_NUMLOCK;
  resettitle();
  xhints();
  XMapWindow(xw.dpy, xw.win);
  XMapWindow(xw.dpy, xw.top);
  XSync(xw.dpy, False);

  clock_gettime(CLOCK_MONOTONIC, &xsel.tclick1);
  clock_gettime(CLOCK_MONOTONIC, &xsel.tclick2);
  xsel.primary = NULL;
  xsel.clipboard = NULL;
  xsel.xtarget = XInternAtom(xw.dpy, "UTF8_STRING", 0);
  if (xsel.xtarget == None)
    xsel.xtarget = XA_STRING;
}

int
xmakeglyphfontspecs(XftGlyphFontSpec *specs, const Glyph *glyphs, int len,
                    int x, int y) {
  float winx = borderpx + x * win.cw, winy = borderpx + y * win.ch, xp;
  ushort mode, prevmode = USHRT_MAX;
  Font *font = &dc.font;
  int frcflags = FRC_NORMAL;
  float runewidth = win.cw;
  Rune rune;
  FT_UInt glyphidx;
  FcResult fcres;
  FcPattern *fcpattern, *fontpattern;
  FcFontSet *fcsets[] = {NULL};
  FcCharSet *fccharset;
  int i, f, numspecs = 0;

  for (i = 0, xp = winx; i < len; ++i) {
    /* Fetch rune and mode for current glyph. */
    rune = glyphs[i].u;
    mode = glyphs[i].mode;

    /* Skip dummy wide-character spacing. */
    if (mode & ATTR_WDUMMY)
      continue;
    mode &= ~(ATTR_SET | ATTR_TABPAD | ATTR_WRAP);

    /* Determine font for glyph if different from previous glyph. */
    if (prevmode != mode) {
      prevmode = mode;
      font = &dc.font;
      frcflags = FRC_NORMAL;
      runewidth = win.cw * ((mode & ATTR_WIDE) ? 2.0f : 1.0f);
      if ((mode & ATTR_ITALIC) && (mode & ATTR_BOLD)) {
        font = &dc.ibfont;
        frcflags = FRC_ITALICBOLD;
      } else if (mode & ATTR_ITALIC) {
        font = &dc.ifont;
        frcflags = FRC_ITALIC;
      } else if (mode & ATTR_BOLD) {
        font = &dc.bfont;
        frcflags = FRC_BOLD;
      }
    }

    /*
     * urxvt's built-in font comes first: control characters and
     * the box drawing range are drawn by us, spaces not at all.
     */
    cellkind[i] = CELL_FONT;
    if (glyphs[i].mode & ATTR_IMAGE) {
      cellkind[i] = CELL_IMAGE;
      xp += runewidth;
      continue;
    }
    if (rune == ' ' || rune == '\t' || rune == 0) {
      cellkind[i] = CELL_SPACE;
      xp += runewidth;
      continue;
    }
    if (rune <= 0x1f || BETWEEN(rune, 0x80, 0x9f)) {
      cellkind[i] = CELL_RECT;
      xp += runewidth;
      continue;
    }
    if (BETWEEN(rune, 0x2500, 0x259f)) {
      cellkind[i] = CELL_LINEDRAW;
      xp += runewidth;
      continue;
    }

    /* Lookup character index with default font. */
    glyphidx = XftCharIndex(xw.dpy, font->match, rune);
    if (glyphidx) {
      specs[numspecs].font = font->match;
      specs[numspecs].glyph = glyphidx;
      specs[numspecs].x =
        (short)(xp + glyphoffset(font->match, glyphidx, runewidth));
      specs[numspecs].y = (short)(winy + font->match->ascent);
      xp += runewidth;
      numspecs++;
      continue;
    }

    /* Fallback on font cache, search the font cache for match. */
    for (f = 0; f < frclen; f++) {
      glyphidx = XftCharIndex(xw.dpy, frc[f].font, rune);
      /* Everything correct. */
      if (glyphidx && frc[f].flags == frcflags)
        break;
      /* We got a default font for a not found glyph. */
      if (!glyphidx && frc[f].flags == frcflags && frc[f].unicodep == rune) {
        break;
      }
    }

    /* Nothing was found. Use fontconfig to find matching font. */
    if (f >= frclen) {
      if (!font->set)
        font->set = FcFontSort(0, font->pattern, 1, 0, &fcres);
      fcsets[0] = font->set;

      /*
       * Nothing was found in the cache. Now use
       * some dozen of Fontconfig calls to get the
       * font for one single character.
       *
       * Xft and fontconfig are design failures.
       */
      fcpattern = FcPatternDuplicate(font->pattern);
      fccharset = FcCharSetCreate();

      FcCharSetAddChar(fccharset, rune);
      FcPatternAddCharSet(fcpattern, FC_CHARSET, fccharset);
      FcPatternAddBool(fcpattern, FC_SCALABLE, 1);

      FcConfigSubstitute(0, fcpattern, FcMatchPattern);
      FcDefaultSubstitute(fcpattern);

      fontpattern = FcFontSetMatch(0, fcsets, 1, fcpattern, &fcres);

      /* Allocate memory for the new cache entry. */
      if (frclen >= frccap) {
        frccap += 16;
        frc = xrealloc(frc, frccap * sizeof(Fontcache));
      }

      frc[frclen].font = xftopenfit(fontpattern, win.ch);
      if (!frc[frclen].font)
        die("XftFontOpenPattern failed seeking fallback font: %s\n",
            strerror(errno));
      frc[frclen].flags = frcflags;
      frc[frclen].unicodep = rune;

      glyphidx = XftCharIndex(xw.dpy, frc[frclen].font, rune);

      f = frclen;
      frclen++;

      FcPatternDestroy(fcpattern);
      FcCharSetDestroy(fccharset);
    }

    if (!glyphidx) {
      /* no font has it: urxvt draws a rectangle */
      cellkind[i] = CELL_RECT;
      xp += runewidth;
      continue;
    }

    specs[numspecs].font = frc[f].font;
    specs[numspecs].glyph = glyphidx;
    specs[numspecs].x =
      (short)(xp + glyphoffset(frc[f].font, glyphidx, runewidth));
    specs[numspecs].y = (short)(winy + frc[f].font->ascent);
    xp += runewidth;
    numspecs++;
  }

  return numspecs;
}

/* "the xft font cell might differ from the terminal font cell" */
static int
glyphoffset(XftFont *f, FT_UInt glyph, float cwidth) {
  XGlyphInfo g;

  XftGlyphExtents(xw.dpy, f, &glyph, 1, &g);
  return g.xOff ? ((int)cwidth - g.xOff) >> 1 : 0;
}

/* ------------------------------------------------------------------ */
/* inline images                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
  int used;
  int w, h; /* size in pixels */
  Pixmap pm;
  Picture pic;
} Image;

static Image *images; /* slot 0 is unused */
static int nimages;

void
xcellsize(int *w, int *h) {
  *w = win.cw;
  *h = win.ch;
}

static void
xfreeimage(int slot) {
  if (!images[slot].used)
    return;
  XRenderFreePicture(xw.dpy, images[slot].pic);
  XFreePixmap(xw.dpy, images[slot].pm);
  images[slot].used = 0;
}

/* a free slot, images no cell shows anymore are freed */
static int
ximageslot(void) {
  uchar *used;
  int i, live = 0;

  for (i = 1; i < nimages; i++)
    live += images[i].used;
  if (live >= 32) {
    used = xmalloc(nimages);
    memset(used, 0, nimages);
    timagesused(used, nimages);
    for (i = 1; i < nimages; i++) {
      if (images[i].used && !used[i])
        xfreeimage(i);
    }
    free(used);
  }
  for (i = 1; i < nimages; i++) {
    if (!images[i].used)
      return i;
  }
  if (nimages >= 0xffff)
    return -1;
  if (!nimages)
    nimages = 1;
  images = xrealloc(images, (nimages + 1) * sizeof(Image));
  memset(&images[nimages], 0, sizeof(Image));
  return nimages++;
}

/*
 * Decode and upload an image. *w and *h are the wanted size in pixels (-1:
 * automatic), they return the size used. maxw limits automatic sizes.
 */
int
xloadimage(const uchar *data, size_t len, int *w, int *h, int keep, int maxw) {
  uint8_t *src, *dst;
  int iw, ih, tw, th, slot;
  double s;
  XImage *xi;
  GC gc;
  XRenderPictFormat *fmt;

  if (!(src = imgdecode(data, len, &iw, &ih)) || iw <= 0 || ih <= 0) {
    free(src);
    return -1;
  }

  if (*w < 0 && *h < 0) {
    tw = iw, th = ih;
    if (tw > maxw && maxw > 0) {
      th = (int)((double)ih * maxw / iw + 0.5);
      tw = maxw;
    }
  } else if (*h < 0) {
    tw = *w;
    th = (int)((double)ih * tw / iw + 0.5);
  } else if (*w < 0) {
    th = *h;
    tw = (int)((double)iw * th / ih + 0.5);
  } else if (keep) {
    s = MIN((double)*w / iw, (double)*h / ih);
    tw = (int)(iw * s + 0.5);
    th = (int)(ih * s + 0.5);
  } else {
    tw = *w, th = *h;
  }
  tw = LIMIT_RET(tw, 1, 255 * win.cw);
  th = LIMIT_RET(th, 1, 255 * win.ch);

  dst = imgscale(src, iw, ih, tw, th);
  free(src);
  if (!dst || (slot = ximageslot()) < 0) {
    free(dst);
    return -1;
  }

  fmt = XRenderFindStandardFormat(xw.dpy, PictStandardARGB32);
  images[slot].pm = XCreatePixmap(xw.dpy, xw.win, tw, th, 32);
  gc = XCreateGC(xw.dpy, images[slot].pm, 0, NULL);
  xi = XCreateImage(xw.dpy, fmt && xw.depth == 32 ? xw.vis : NULL, 32, ZPixmap,
                    0, (char *)dst, tw, th, 32, tw * 4);
  XPutImage(xw.dpy, images[slot].pm, gc, xi, 0, 0, 0, 0, tw, th);
  XDestroyImage(xi); /* frees dst */
  XFreeGC(xw.dpy, gc);
  images[slot].pic =
    XRenderCreatePicture(xw.dpy, images[slot].pm, fmt, 0, NULL);
  images[slot].w = tw;
  images[slot].h = th;
  images[slot].used = 1;

  *w = tw;
  *h = th;
  return slot;
}

/* the tiles of images in a run of cells */
static void
xdrawimages(const Glyph *glyphs, int len, int x, int y) {
  int i, slot, sx, sy, w, h;
  Picture dst = XftDrawPicture(xw.draw);

  for (i = 0; i < len; i++) {
    if (cellkind[i] != CELL_IMAGE || (glyphs[i].mode & ATTR_WDUMMY))
      continue;
    slot = IMGSLOT(glyphs[i].u);
    if (slot <= 0 || slot >= nimages || !images[slot].used)
      continue;
    sx = IMGCOL(glyphs[i].u) * win.cw;
    sy = IMGROW(glyphs[i].u) * win.ch;
    w = MIN(win.cw, images[slot].w - sx);
    h = MIN(win.ch, images[slot].h - sy);
    if (w <= 0 || h <= 0)
      continue;
    XRenderComposite(xw.dpy, PictOpOver, images[slot].pic, None, dst, sx, sy, 0,
                     0, borderpx + (x + i) * win.cw, borderpx + y * win.ch, w,
                     h);
  }
}

/* rxvt_font_default::draw: box drawing and unknown characters */
static void
xdrawbuiltin(const Glyph *glyphs, int len, int x, int y, Color *fg) {
#include "linedraw.h"
  int i, W, H, xs, ys, op, a, b, x1, y1, x2, y2, k;
  int x_[16], y_[16];
  uint32_t *ca, *cb, command;
  ulong pixel = fg->pixel;
  XGCValues gcv;
  Pixmap stip;
  static char bm[] = {0, 0, 3, 1, 1, 2, 1, 0};

  if (xw.depth == 32)
    pixel |= 0xff000000UL;
  XSetForeground(xw.dpy, dc.gc, pixel);

  for (i = 0; i < len; i++) {
    if (glyphs[i].mode & ATTR_WDUMMY)
      continue;
    W = win.cw * ((glyphs[i].mode & ATTR_WIDE) ? 2 : 1);
    H = win.ch;
    xs = borderpx + (x + i) * win.cw;
    ys = borderpx + y * win.ch;

    if (cellkind[i] == CELL_RECT) {
      XDrawRectangle(xw.dpy, xw.buf, dc.gc, xs + 2, ys + 2, W - 4, H - 4);
      continue;
    }
    if (cellkind[i] != CELL_LINEDRAW)
      continue;

    ca = linedraw_command + (linedraw_offs[glyphs[i].u - 0x2500] >> 4);
    cb = ca + (linedraw_offs[glyphs[i].u - 0x2500] & 15);

    for (k = 0; k <= 8; k++) {
      x_[k] = xs + ((W - 1) * k + (k * 7 / 8)) / 8;
      y_[k] = ys + ((H - 1) * k + (k * 7 / 8)) / 8;
    }
    x_[10] = xs + (W - 1) / 2;
    x_[9] = x_[10] - 1;
    x_[11] = x_[10] + 1;
    y_[10] = ys + (H - 1) / 2;
    y_[9] = y_[10] - 1;
    y_[11] = y_[10] + 1;

    gcv.cap_style = CapButt;
    gcv.line_width = 0;
    XChangeGC(xw.dpy, dc.gc, GCLineWidth | GCCapStyle, &gcv);

    while (ca < cb) {
      command = *ca++;
      op = (command >> 24) & 255;
      a = (command >> 20) & 15;
      b = (command >> 16) & 15;
      x1 = x_[(command >> 12) & 15];
      y1 = y_[(command >> 8) & 15];
      x2 = x_[(command >> 4) & 15];
      y2 = y_[(command >> 0) & 15];

      switch (op) {
      case 0: /* line */
        XDrawLine(xw.dpy, xw.buf, dc.gc, x1, y1, x2, y2);
        break;
      case 1: /* rectangle, possibly stippled */
        if (a) {
          stip = XCreateBitmapFromData(xw.dpy, xw.buf, bm + a * 2, 2, 2);
          gcv.fill_style = FillStippled;
          gcv.stipple = stip;
          gcv.ts_x_origin = xs;
          gcv.ts_y_origin = ys;
          XChangeGC(xw.dpy, dc.gc,
                    GCFillStyle | GCStipple | GCTileStipXOrigin |
                      GCTileStipYOrigin,
                    &gcv);
        }
        XFillRectangle(xw.dpy, xw.buf, dc.gc, x1, y1, x2 - x1 + 1, y2 - y1 + 1);
        if (a) {
          XFreePixmap(xw.dpy, stip);
          gcv.fill_style = FillSolid;
          XChangeGC(xw.dpy, dc.gc, GCFillStyle, &gcv);
        }
        break;
      case 2: /* arc */
        XDrawArc(xw.dpy, xw.buf, dc.gc, x1 - W / 2, y1 - H / 2, W - 1, H - 1,
                 (a - 1) * 90 * 64, (b - 1) * 90 * 64);
        break;
      }
    }
  }
}

void
xdrawglyphfontspecs(const XftGlyphFontSpec *specs, Glyph base, int len, int x,
                    int y, const Glyph *cells, int ncells) {
  int charlen = ncells;
  int winx = borderpx + x * win.cw, winy = borderpx + y * win.ch,
      width = charlen * win.cw;
  Color *fg, *bg, *temp, revfg, revbg, truefg, truebg;
  XRenderColor colfg, colbg;
  XRectangle r;

  /* Fallback on color display for attributes not supported by the font */
  if (base.mode & ATTR_ITALIC && base.mode & ATTR_BOLD) {
    if (dc.ibfont.badslant || dc.ibfont.badweight)
      base.fg = defaultattr;
  } else if ((base.mode & ATTR_ITALIC && dc.ifont.badslant) ||
             (base.mode & ATTR_BOLD && dc.bfont.badweight)) {
    base.fg = defaultattr;
  }

  if (IS_TRUECOL(base.fg)) {
    colfg.alpha = 0xffff;
    colfg.red = TRUERED(base.fg);
    colfg.green = TRUEGREEN(base.fg);
    colfg.blue = TRUEBLUE(base.fg);
    XftColorAllocValue(xw.dpy, xw.vis, xw.cmap, &colfg, &truefg);
    fg = &truefg;
  } else {
    fg = &dc.col[base.fg];
  }

  if (IS_TRUECOL(base.bg)) {
    colbg.alpha = 0xffff;
    colbg.green = TRUEGREEN(base.bg);
    colbg.red = TRUERED(base.bg);
    colbg.blue = TRUEBLUE(base.bg);
    XftColorAllocValue(xw.dpy, xw.vis, xw.cmap, &colbg, &truebg);
    bg = &truebg;
  } else {
    bg = &dc.col[base.bg];
  }

  /* Change basic system colors [0-7] to bright system colors [8-15] */
  if ((base.mode & ATTR_BOLD_FAINT) == ATTR_BOLD && BETWEEN(base.fg, 0, 7))
    fg = &dc.col[base.fg + 8];

  if (IS_SET(MODE_REVERSE)) {
    if (fg == &dc.col[defaultfg]) {
      fg = &dc.col[defaultbg];
    } else {
      colfg.red = ~fg->color.red;
      colfg.green = ~fg->color.green;
      colfg.blue = ~fg->color.blue;
      colfg.alpha = fg->color.alpha;
      XftColorAllocValue(xw.dpy, xw.vis, xw.cmap, &colfg, &revfg);
      fg = &revfg;
    }

    if (bg == &dc.col[defaultbg]) {
      bg = &dc.col[defaultfg];
    } else {
      colbg.red = ~bg->color.red;
      colbg.green = ~bg->color.green;
      colbg.blue = ~bg->color.blue;
      colbg.alpha = bg->color.alpha;
      XftColorAllocValue(xw.dpy, xw.vis, xw.cmap, &colbg, &revbg);
      bg = &revbg;
    }
  }

  if ((base.mode & ATTR_BOLD_FAINT) == ATTR_FAINT) {
    colfg.red = fg->color.red / 2;
    colfg.green = fg->color.green / 2;
    colfg.blue = fg->color.blue / 2;
    colfg.alpha = fg->color.alpha;
    XftColorAllocValue(xw.dpy, xw.vis, xw.cmap, &colfg, &revfg);
    fg = &revfg;
  }

  if (base.mode & ATTR_REVERSE) {
    temp = fg;
    fg = bg;
    bg = temp;
  }

  if (base.mode & ATTR_BLINK && win.mode & MODE_BLINK)
    fg = bg;

  if (base.mode & ATTR_INVISIBLE)
    fg = bg;

  /* Intelligent cleaning up of the borders. */
  if (x == 0) {
    xclear(0, (y == 0) ? 0 : winy, borderpx,
           winy + win.ch + ((winy + win.ch >= borderpx + win.th) ? win.h : 0));
  }
  if (winx + width >= borderpx + win.tw) {
    xclear(winx + width, (y == 0) ? 0 : winy, win.w,
           ((winy + win.ch >= borderpx + win.th) ? win.h : (winy + win.ch)));
  }
  if (y == 0)
    xclear(winx, 0, winx + width, borderpx);
  if (winy + win.ch >= borderpx + win.th)
    xclear(winx, winy + win.ch, winx + width, win.h);

  /* Clean up the region we want to draw to. */
  XftDrawRect(xw.draw, bg, winx, winy, width, win.ch);

  /* Set the clip region because Xft is sometimes dirty. */
  r.x = 0;
  r.y = 0;
  r.height = win.ch;
  r.width = width;
  XftDrawSetClipRectangles(xw.draw, winx, winy, &r, 1);

  /* Render the glyphs. */
  XftDrawGlyphFontSpec(xw.draw, fg, specs, len);
  XSetClipRectangles(xw.dpy, dc.gc, winx, winy, &r, 1, Unsorted);
  xdrawbuiltin(cells, ncells, x, y, fg);
  xdrawimages(cells, ncells, x, y);
  XSetClipMask(xw.dpy, dc.gc, None);

  /* Render underline and strikethrough. */
  if (base.mode & ATTR_UNDERLINE) {
    XftDrawRect(xw.draw, fg, winx, winy + dc.font.ascent + 1, width, 1);
  }

  if (base.mode & ATTR_STRUCK) {
    XftDrawRect(xw.draw, fg, winx, winy + 2 * dc.font.ascent / 3, width, 1);
  }

  /* Reset clip to none. */
  XftDrawSetClip(xw.draw, 0);
}

void
xdrawglyph(Glyph g, int x, int y) {
  int numspecs;
  XftGlyphFontSpec spec;

  numspecs = xmakeglyphfontspecs(&spec, &g, 1, x, y);
  xdrawglyphfontspecs(&spec, g, numspecs, x, y, &g,
                      (g.mode & ATTR_WIDE) ? 2 : 1);
}

static int cursorcells; /* cells covered by the cursor (tabs) */

void
xsetcursorcells(int n) {
  cursorcells = n;
}

void
xdrawcursor(int cx, int cy, Glyph g, int ox, int oy, Glyph og) {
  Color drawcol;
  int width;
  XRectangle r;

  /* remove the old cursor, the cursor cells are always copied */
  if (lastcy >= 0)
    xdamage(MAX(lastcx - 1, 0), lastcy, lastcx + lastcw + 1);
  xdamage(MAX(ox - 1, 0), oy, ox + 2);
  xdamage(MAX(cx - 1, 0), cy, cx + MAX(cursorcells, 2) + 1);
  lastcx = cx;
  lastcy = cy;
  lastcw = MAX(cursorcells, 2);
  xdrawglyph(og, ox, oy);

  if (IS_SET(MODE_HIDE))
    return;

  /* ccol1: cursorColor, ccol2: cursorColor2 (default: background) */
  drawcol = dc.col[defaultcs];
  width = win.cw * (cursorcells ? cursorcells : (g.mode & ATTR_WIDE) ? 2 : 1);
  g.mode &= ~(ATTR_SET | ATTR_TABPAD | ATTR_WRAP);

  /* draw the new one */
  if (IS_SET(MODE_FOCUSED)) {
    switch (win.cursor) {
    case 7:         /* st extension */
      g.u = 0x2603; /* snowman (U+2603) */
                    /* FALLTHROUGH */
    case 0:         /* Blinking Block */
    case 1:         /* Blinking Block (Default) */
    case 2:         /* Steady Block */
      /* rend ^= RS_RVid; fg = ccol1; bg = ccol2 */
      g.mode ^= ATTR_REVERSE;
      g.mode &= ~(ATTR_BLINK | ATTR_INVISIBLE);
      g.fg = defaultcs;
      g.bg = cursorcolor2;
      if (cursorcells > 1) {
        /* a tab: one "character" spanning the cells */
        r = (XRectangle){0, 0, width, win.ch};
        XftDrawRect(xw.draw, &dc.col[(g.mode & ATTR_REVERSE) ? g.fg : g.bg],
                    borderpx + cx * win.cw, borderpx + cy * win.ch, width,
                    win.ch);
        (void)r;
        break;
      }
      xdrawglyph(g, cx, cy);
      break;
    case 3: /* Blinking Underline */
    case 4: /* Steady Underline */
      XftDrawRect(xw.draw, &drawcol, borderpx + cx * win.cw,
                  borderpx + (cy + 1) * win.ch - cursorthickness, win.cw,
                  cursorthickness);
      break;
    case 5: /* Blinking bar */
    case 6: /* Steady bar */
      XftDrawRect(xw.draw, &drawcol, borderpx + cx * win.cw,
                  borderpx + cy * win.ch, cursorthickness, win.ch);
      break;
    }
  } else {
    /* XDrawRectangle (x, y, w - 1, h - 1) */
    XftDrawRect(xw.draw, &drawcol, borderpx + cx * win.cw,
                borderpx + cy * win.ch, width, 1);
    XftDrawRect(xw.draw, &drawcol, borderpx + cx * win.cw,
                borderpx + cy * win.ch, 1, win.ch);
    XftDrawRect(xw.draw, &drawcol, borderpx + cx * win.cw + width - 1,
                borderpx + cy * win.ch, 1, win.ch);
    XftDrawRect(xw.draw, &drawcol, borderpx + cx * win.cw,
                borderpx + (cy + 1) * win.ch - 1, width, 1);
  }
}

void
xsetenv(void) {
  char buf[sizeof(long) * 8 + 1];

  snprintf(buf, sizeof(buf), "%lu", xw.top);
  setenv("WINDOWID", buf, 1);
}

void
xseticontitle(char *p) {
  XTextProperty prop;
  DEFAULT(p, opt_title);

  if (p[0] == '\0')
    p = opt_title;

  if (Xutf8TextListToTextProperty(xw.dpy, &p, 1, XUTF8StringStyle, &prop) !=
      Success)
    return;
  XSetWMIconName(xw.dpy, xw.top, &prop);
  XSetTextProperty(xw.dpy, xw.top, &prop, xw.netwmiconname);
  XFree(prop.value);
}

void
xsettitle(char *p) {
  XTextProperty prop;
  DEFAULT(p, opt_title);

  if (p[0] == '\0')
    p = opt_title;

  if (Xutf8TextListToTextProperty(xw.dpy, &p, 1, XUTF8StringStyle, &prop) !=
      Success)
    return;
  XSetWMName(xw.dpy, xw.top, &prop);
  XSetTextProperty(xw.dpy, xw.top, &prop, xw.netwmname);
  XFree(prop.value);
}

int
xstartdraw(void) {
  return IS_SET(MODE_VISIBLE);
}

void
xdrawline(Line line, int x1, int y1, int x2) {
  xdamageline(line, x1, y1, x2);
  int x, ox, numspecs;
  Glyph base, new;
  XftGlyphFontSpec *specs = xw.specbuf;

  for (x = x1; x < x2; x = ox) {
    /* a run of cells with the same attributes */
    base = line[x];
    base.mode &= ~(ATTR_SET | ATTR_TABPAD | ATTR_WRAP);
    for (ox = x + 1; ox < x2; ox++) {
      new = line[ox];
      if (new.mode & ATTR_WDUMMY)
        continue;
      new.mode &= ~(ATTR_SET | ATTR_TABPAD | ATTR_WRAP);
      if (ATTRCMP(base, new))
        break;
    }
    if (base.mode & ATTR_WDUMMY) {
      /* orphaned padding of a wide character */
      base.mode &= ~ATTR_WDUMMY;
      base.u = ' ';
    }
    numspecs = xmakeglyphfontspecs(specs, &line[x], ox - x, x, y1);
    xdrawglyphfontspecs(specs, base, numspecs, x, y1, &line[x], ox - x);
  }
}

/*
 * Like urxvt, only the cells that changed are copied to the window: images
 * other programs (w3mimgdisplay, used by w3m and ranger) draw into the
 * window stay until the text below them changes.
 */
typedef struct {
  int x, y, w, h;
} Rect;

static Rect *dmg;
static int ndmg, dmgcap;
static Glyph *onscreen; /* what is shown, rows * cols */
static int oncols, onrows;

static void
xdamage(int x0, int y, int x1) {
  int cols = win.cw ? win.tw / win.cw : 0, rows = win.ch ? win.th / win.ch : 0;
  Rect r;

  if (x1 <= x0 || y < 0 || y >= rows)
    return;
  r.x = x0 == 0 ? 0 : borderpx + x0 * win.cw;
  r.w = (x1 >= cols ? win.w : borderpx + x1 * win.cw) - r.x;
  r.y = y == 0 ? 0 : borderpx + y * win.ch;
  r.h = (y == rows - 1 ? win.h : borderpx + (y + 1) * win.ch) - r.y;
  if (ndmg == dmgcap) {
    dmgcap = dmgcap ? dmgcap * 2 : 64;
    dmg = xrealloc(dmg, dmgcap * sizeof(Rect));
  }
  dmg[ndmg++] = r;
}

/* compare a drawn line with what is shown, damage the differences */
static void
xdamageline(const Glyph *line, int x1, int y, int x2) {
  int cols = win.cw ? win.tw / win.cw : 0, rows = win.ch ? win.th / win.ch : 0;
  int x, x0 = -1, diff;
  Glyph *o;

  if (cols != oncols || rows != onrows) {
    free(onscreen);
    oncols = cols;
    onrows = rows;
    onscreen = xmalloc(MAX(cols * rows, 1) * sizeof(Glyph));
    memset(onscreen, 0xff, MAX(cols * rows, 1) * sizeof(Glyph));
    fulldamage = 1;
  }
  if (y < 0 || y >= rows)
    return;

  for (x = x1; x <= x2 && x <= cols; x++) {
    diff = 0;
    if (x < x2 && x < cols) {
      o = &onscreen[y * cols + x];
      diff = o->u != line[x].u || o->mode != line[x].mode ||
             o->fg != line[x].fg || o->bg != line[x].bg ||
             (line[x].mode & ATTR_BLINK);
      *o = line[x];
    }
    if (diff && x0 < 0) {
      x0 = x;
    } else if (!diff && x0 >= 0) {
      xdamage(x0, y, x);
      x0 = -1;
    }
  }
}

/* the window contents are unknown: copy everything on the next draw */
static void
xdamageall(void) {
  fulldamage = 1;
  if (onscreen)
    memset(onscreen, 0xff, MAX(oncols * onrows, 1) * sizeof(Glyph));
}

/* the cursor isn't drawn: the cells where it was must be copied */
void
xnocursor(void) {
  if (lastcy >= 0)
    xdamage(MAX(lastcx - 1, 0), lastcy, lastcx + lastcw + 1);
  lastcy = -1;
}

void
xfinishdraw(void) {
  int i;

  if (fulldamage) {
    XCopyArea(xw.dpy, xw.buf, xw.win, dc.gc, 0, 0, win.w, win.h, 0, 0);
  } else {
    for (i = 0; i < ndmg; i++)
      XCopyArea(xw.dpy, xw.buf, xw.win, dc.gc, dmg[i].x, dmg[i].y, dmg[i].w,
                dmg[i].h, dmg[i].x, dmg[i].y);
  }
  fulldamage = 0;
  ndmg = 0;
  XSetForeground(xw.dpy, dc.gc,
                 dc.col[IS_SET(MODE_REVERSE) ? defaultfg : defaultbg].pixel);
}

void
xximspot(int x, int y) {
  if (xw.ime.xic == NULL)
    return;

  xw.ime.spot.x = borderpx + x * win.cw;
  xw.ime.spot.y = borderpx + (y + 1) * win.ch;

  XSetICValues(xw.ime.xic, XNPreeditAttributes, xw.ime.spotlist, NULL);
}

void
expose(XEvent *ev) {
  xdamageall();
  redraw();
}

void
visibility(XEvent *ev) {
  XVisibilityEvent *e = &ev->xvisibility;

  MODBIT(win.mode, e->state != VisibilityFullyObscured, MODE_VISIBLE);
}

void
unmap(XEvent *ev) {
  win.mode &= ~MODE_VISIBLE;
}

void
xsetpointermotion(int set) {
  MODBIT(xw.attrs.event_mask, set, PointerMotionMask);
  XChangeWindowAttributes(xw.dpy, xw.top, CWEventMask, &xw.attrs);
}

void
xsetmode(int set, unsigned int flags) {
  int mode = win.mode;
  MODBIT(win.mode, set, flags);
  if ((win.mode & MODE_REVERSE) != (mode & MODE_REVERSE)) {
    xdamageall();
    redraw();
  }
}

int
xsetcursor(int cursor) {
  if (!BETWEEN(cursor, 0, 7)) /* 7: st extension */
    return 1;
  win.cursor = cursor;
  return 0;
}

void
xseturgency(int add) {
  XWMHints *h;

  if (!(h = XGetWMHints(xw.dpy, xw.top)))
    return;

  MODBIT(h->flags, add, XUrgencyHint);
  XSetWMHints(xw.dpy, xw.top, h);
  XFree(h);
}

void
xbell(void) {
  /* rxvt_term::scr_bell */
  if (urgentonbell && !IS_SET(MODE_FOCUSED))
    xseturgency(1);
  if (visualbell) {
    xsetmode(!IS_SET(MODE_REVERSE), MODE_REVERSE);
    XFlush(xw.dpy);
    nanosleep(&(struct timespec){0, 20000000}, NULL);
    xsetmode(!IS_SET(MODE_REVERSE), MODE_REVERSE);
  } else {
    XBell(xw.dpy, bellvolume);
  }
}

void
focus(XEvent *ev) {
  XFocusChangeEvent *e = &ev->xfocus;

  if (e->mode == NotifyGrab)
    return;

  if (ev->type == FocusIn) {
    if (xw.ime.xic)
      XSetICFocus(xw.ime.xic);
    win.mode |= MODE_FOCUSED;
    xseturgency(0);
    if (IS_SET(MODE_FOCUS))
      ttywrite("\033[I", 3, 0);
  } else {
    if (xw.ime.xic)
      XUnsetICFocus(xw.ime.xic);
    win.mode &= ~MODE_FOCUSED;
    if (IS_SET(MODE_FOCUS))
      ttywrite("\033[O", 3, 0);
  }
}

int
match(uint mask, uint state) {
  return mask == XK_ANY_MOD || mask == (state & ~ignoremod);
}

/* ------------------------------------------------------------------ */
/* key bindings in urxvt keysym syntax                                 */
/* ------------------------------------------------------------------ */

#define UK_META 0x0100
#define UK_NUMLOCK 0x0200
#define UK_APPKEYPAD 0x0400
#define UK_LEVEL3 0x0800
#define UK_XMODS                                                               \
  (ShiftMask | LockMask | ControlMask | Mod1Mask | Mod2Mask | Mod3Mask |       \
   Mod4Mask | Mod5Mask)

typedef struct {
  KeySym sym;
  uint state;
  char *action;
} UKey;

static UKey *ukeys;
static int nukeys;

static int
popcount(uint x) {
  int n = 0;

  for (; x; x &= x - 1)
    n++;
  return n;
}

/* rxvt_term::parse_keysym */
static long
ukparse(const char *str, uint *state) {
  static const struct {
    const char *name;
    uint value;
  } voc[] = {
    {"ISOLevel3", UK_LEVEL3}, {"AppKeypad", UK_APPKEYPAD},
    {"Control", ControlMask}, {"NumLock", UK_NUMLOCK},
    {"Shift", ShiftMask},     {"Meta", UK_META},
    {"Lock", LockMask},       {"Mod1", Mod1Mask},
    {"Mod2", Mod2Mask},       {"Mod3", Mod3Mask},
    {"Mod4", Mod4Mask},       {"Mod5", Mod5Mask},
    {"I", UK_LEVEL3},         {"K", UK_APPKEYPAD},
    {"C", ControlMask},       {"N", UK_NUMLOCK},
    {"S", ShiftMask},         {"M", UK_META},
    {"A", UK_META},           {"L", LockMask},
    {"1", Mod1Mask},          {"2", Mod2Mask},
    {"3", Mod3Mask},          {"4", Mod4Mask},
    {"5", Mod5Mask},
  };
  const char *key = strrchr(str, '-');
  char *end;
  KeySym sym;
  int i;

  *state = 0;
  key = key ? key + 1 : str;
  if (*key == '\0')
    return -1;

  while (str < key) {
    for (i = 0; i < LEN(voc); i++) {
      if (!strncmp(str, voc[i].name, strlen(voc[i].name))) {
        *state |= voc[i].value;
        str += strlen(voc[i].name);
        break;
      }
    }
    if (i >= LEN(voc))
      return -1;
    if (*str == '-')
      ++str;
  }

  if ((sym = XStringToKeysym(str)) == NoSymbol) {
    sym = strtol(str, &end, 16);
    if (*end)
      return -1;
  }
  return sym;
}

static UKey *
ukfind(KeySym sym, uint state) {
  int i;

  for (i = 0; i < nukeys; i++) {
    if (ukeys[i].sym == sym && ukeys[i].state == state)
      return &ukeys[i];
  }
  return NULL;
}

/* rxvt_term::bind_action */
static int
ukbind(const char *spec, const char *action) {
  long sym;
  uint state;
  UKey *k;

  if (!*action || (sym = ukparse(spec, &state)) == -1)
    return -1;
  if (!(k = ukfind(sym, state))) {
    ukeys = xrealloc(ukeys, ++nukeys * sizeof(UKey));
    k = &ukeys[nukeys - 1];
    k->sym = sym;
    k->state = state;
  } else {
    free(k->action);
  }
  k->action = xstrdup(action);
  return 1;
}

static int
ukbound(const char *spec) {
  long sym;
  uint state;

  return (sym = ukparse(spec, &state)) != -1 && ukfind(sym, state);
}

static void
selrot13(void) {
  char *p;

  if (!xsel.primary)
    return;
  for (p = xsel.primary; *p; p++) {
    if (BETWEEN(*p, 'a', 'z'))
      *p = 'a' + (*p - 'a' + 13) % 26;
    else if (BETWEEN(*p, 'A', 'Z'))
      *p = 'A' + (*p - 'A' + 13) % 26;
  }
}

/* HOOK_ACTION / HOOK_USER_COMMAND */
static void
ukaction(const char *ext, const char *arg) {
  Arg a = {0};

  if (!strcmp(ext, "keyboard-select") && extenabled(EXT_KBDSELECT)) {
    if (!strcmp(arg, "activate") || !strcmp(arg, "search")) {
      a.i = !strcmp(arg, "search");
      kbdselect(&a);
    }
  } else if (!strcmp(ext, "searchable-scrollback") &&
             extenabled(EXT_SEARCHABLE)) {
    if (!strcmp(arg, "start"))
      searchstart(&a);
  } else if (!strcmp(ext, "resize-font") && extenabled(EXT_RESIZEFONT)) {
    resizefont(arg);
  } else if (!strcmp(ext, "selection") && extenabled(EXT_SELECTION)) {
    if (!strcmp(arg, "rot13"))
      selrot13();
  } else if (!strcmp(ext, "matcher") && extenabled(EXT_MATCHER)) {
    matcheraction(arg);
  }
}

/* keyboard_manager::dispatch, returns 1 if the key was handled */
static int
ukdispatch(KeySym sym, uint xstate, const char *kbuf, int len) {
  uint state = xstate & UK_XMODS;
  UKey *k, *best = NULL;
  char *colon, ext[64];
  int i;

  if (state & xw.metamask)
    state |= UK_META;
  if (state & xw.numlockmask)
    state |= UK_NUMLOCK;
  if (state & xw.level3mask)
    state |= UK_LEVEL3;
  if (!!IS_SET(MODE_APPKEYPAD) != !!(state & ShiftMask))
    state |= UK_APPKEYPAD;

  /* match only the specified bits, the more bits, the higher priority */
  for (i = 0; i < nukeys; i++) {
    k = &ukeys[i];
    if (k->sym != sym || (k->state & state) != k->state)
      continue;
    if (!best || popcount(k->state) > popcount(best->state))
      best = k;
  }
  if (!best)
    return 0;

  if (!strncmp(best->action, "builtin-string:", 15)) {
    ttywriteuser(kbuf, len);
    return 1;
  }
  if (!strncmp(best->action, "builtin:", 8))
    return 0;

  if ((colon = strchr(best->action, ':'))) {
    if (!strncmp(best->action, "command:", 8)) {
      twriteinput(colon + 1, strlen(colon + 1));
    } else if (!strncmp(best->action, "string:", 7)) {
      ttywriteuser(colon + 1, strlen(colon + 1));
    } else if (!strncmp(best->action, "perl:", 5)) {
      /* user command "ext:arg" */
      snprintf(ext, sizeof(ext), "%s", colon + 1);
      if ((colon = strchr(ext, ':'))) {
        *colon = '\0';
        ukaction(ext, strchr(best->action + 5, ':') + 1);
      }
    } else {
      snprintf(ext, sizeof(ext), "%.*s", (int)(colon - best->action),
               best->action);
      ukaction(ext, colon + 1);
    }
  } else {
    ttywriteuser(best->action, strlen(best->action));
  }
  return 1;
}

/* tt_write_user_input */
void
ttywriteuser(const char *s, size_t n) {
  if (scrollttykeypress)
    kscrollto(0);
  ttywrite(s, n, 1);
}

char *
kmap(KeySym k, uint state) {
  Key *kp;
  int i;

  /* Check for mapped keys out of X11 function keys. */
  for (i = 0; i < LEN(mappedkeys); i++) {
    if (mappedkeys[i] == k)
      break;
  }
  if (i == LEN(mappedkeys)) {
    if ((k & 0xFFFF) < 0xFD00)
      return NULL;
  }

  for (kp = key; kp < key + LEN(key); kp++) {
    if (kp->k != k)
      continue;

    if (!match(kp->mask, state))
      continue;

    if (IS_SET(MODE_APPKEYPAD) ? kp->appkey < 0 : kp->appkey > 0)
      continue;
    if (IS_SET(MODE_NUMLOCK) && kp->appkey == 2)
      continue;

    if (IS_SET(MODE_APPCURSOR) ? kp->appcursor < 0 : kp->appcursor > 0)
      continue;

    return kp->s;
  }

  return NULL;
}

void
kpress(XEvent *ev) {
  XKeyEvent *e = &ev->xkey;
  KeySym ksym = NoSymbol;
  char buf[KBUFSZ], *customkey;
  int len, shft, ctrl, meta, lnsppg;
  Rune c;
  Status status;

  if (IS_SET(MODE_KBDLOCK))
    return;

  shft = e->state & ShiftMask;
  ctrl = e->state & ControlMask;
  meta = e->state & xw.metamask;

  if (xw.ime.xic) {
    len = XmbLookupString(xw.ime.xic, e, buf, sizeof buf, &ksym, &status);
    if (status == XBufferOverflow)
      return;
  } else {
    len = XLookupString(e, buf, sizeof buf, &ksym, NULL);
  }
  if (len < 0)
    len = 0;

  /* the string the key produces: st's key table, else the text */
  if ((customkey = kmap(ksym, e->state))) {
    len = MIN(strlen(customkey), sizeof(buf) - 1);
    memcpy(buf, customkey, len);
  } else if (len == 1 && e->state & Mod1Mask) {
    if (IS_SET(MODE_8BIT)) {
      if (*buf < 0177) {
        c = *buf | 0x80;
        len = utf8encode(c, buf);
      }
    } else {
      buf[1] = buf[0];
      buf[0] = '\033';
      len = 2;
    }
  }

  /* the key_press hooks of the extensions (keyboard-select etc.) */
  if (extkeypress(ksym, e->state, buf, len))
    return;

  if (ksym != NoSymbol) {
    /* keysym bindings (extension actions) */
    if (ukdispatch(ksym, e->state, buf, len))
      return;

    /* urxvt: Shift-Prior/Next scroll back */
    if (savelines && shft && !ctrl && !meta) {
      lnsppg = MAX(tisrows() - 1, 1);
      if (ksym == XK_Prior) {
        kscroll(lnsppg);
        return;
      } else if (ksym == XK_Next) {
        kscroll(-lnsppg);
        return;
      }
    }

    /* urxvt: Shift-Insert pastes the PRIMARY selection */
    if (shft && !ctrl && !meta && ksym == XK_Insert) {
      selpaste(NULL);
      return;
    }

    /* urxvt: Ctrl-Meta-c/v copy/paste the CLIPBOARD */
    if (ctrl && meta && (ksym == XK_c || ksym == XK_v)) {
      if (ksym == XK_v)
        clippaste(NULL);
      else
        clipcopy(NULL);
      return;
    }

    /* st's own shortcuts (config.h) */
    if (shortcut(ksym, e->state))
      return;
  }

  if (len <= 0)
    return;
  ttywriteuser(buf, len);
}

void
cmessage(XEvent *e) {
  /*
   * See xembed specs
   *  http://standards.freedesktop.org/xembed-spec/xembed-spec-latest.html
   */
  if (e->xclient.message_type == xw.xembed && e->xclient.format == 32) {
    if (e->xclient.data.l[1] == XEMBED_FOCUS_IN) {
      win.mode |= MODE_FOCUSED;
      xseturgency(0);
    } else if (e->xclient.data.l[1] == XEMBED_FOCUS_OUT) {
      win.mode &= ~MODE_FOCUSED;
    }
  } else if (e->xclient.data.l[0] == xw.wmdeletewin) {
    ttyhangup();
    exit(0);
  }
}

void
resize(XEvent *e) {
  if (e->xconfigure.width == win.w && e->xconfigure.height == win.h)
    return;

  cresize(e->xconfigure.width, e->xconfigure.height);
}

void
run(void) {
  XEvent ev;
  int w = win.w, h = win.h;
  fd_set rfd;
  int xfd = XConnectionNumber(xw.dpy), ttyfd, xev, drawing;
  struct timespec seltv, *tv, now, lastblink, trigger;
  double timeout, tt;

  /* Waiting for window mapping */
  do {
    XNextEvent(xw.dpy, &ev);
    /*
     * This XFilterEvent call is required because of XOpenIM. It
     * does filter out the key event and some client message for
     * the input method too.
     */
    if (XFilterEvent(&ev, None))
      continue;
    if (ev.type == ConfigureNotify) {
      w = ev.xconfigure.width;
      h = ev.xconfigure.height;
    }
  } while (ev.type != MapNotify);

  ttyfd = ttynew(opt_line, shell, opt_io, opt_cmd);
  cresize(w, h);

  for (timeout = -1, drawing = 0, lastblink = (struct timespec){0};;) {
    FD_ZERO(&rfd);
    /* the extensions suspend reading from the tty */
    if (!ttysuspended)
      FD_SET(ttyfd, &rfd);
    FD_SET(xfd, &rfd);

    if (XPending(xw.dpy))
      timeout = 0; /* existing events might not set xfd */

    seltv.tv_sec = timeout / 1E3;
    seltv.tv_nsec = 1E6 * (timeout - 1E3 * seltv.tv_sec);
    tv = timeout >= 0 ? &seltv : NULL;

    if (pselect(MAX(xfd, ttyfd) + 1, &rfd, NULL, NULL, tv, NULL) < 0) {
      if (errno == EINTR)
        continue;
      die("select failed: %s\n", strerror(errno));
    }
    clock_gettime(CLOCK_MONOTONIC, &now);

    if (FD_ISSET(ttyfd, &rfd))
      ttyread();

    xev = 0;
    while (XPending(xw.dpy)) {
      xev = 1;
      XNextEvent(xw.dpy, &ev);
      if (XFilterEvent(&ev, None))
        continue;
      if (handler[ev.type])
        (handler[ev.type])(&ev);
    }

    /*
     * To reduce flicker and tearing, when new content or event
     * triggers drawing, we first wait a bit to ensure we got
     * everything, and if nothing new arrives - we draw.
     * We start with trying to wait minlatency ms. If more content
     * arrives sooner, we retry with shorter and shorter periods,
     * and eventually draw even without idle after maxlatency ms.
     * Typically this results in low latency while interacting,
     * maximum latency intervals during `cat huge.txt`, and perfect
     * sync with periodic updates from animations/key-repeats/etc.
     */
    timerfired = 0;
    tt = runtimers(now);

    if (FD_ISSET(ttyfd, &rfd) || xev || timerfired) {
      if (!drawing) {
        trigger = now;
        drawing = 1;
      }
      timeout = (maxlatency - TIMEDIFF(now, trigger)) / maxlatency * minlatency;
      if (timeout > 0) {
        if (tt >= 0 && tt < timeout)
          timeout = tt;
        continue; /* we have time, try to find idle */
      }
    }

    /* idle detected or maxlatency exhausted -> draw */
    timeout = -1;
    if (blinktimeout && tattrset(ATTR_BLINK)) {
      timeout = blinktimeout - TIMEDIFF(now, lastblink);
      if (timeout <= 0) {
        if (-timeout > blinktimeout) /* start visible */
          win.mode |= MODE_BLINK;
        win.mode ^= MODE_BLINK;
        tsetdirtattr(ATTR_BLINK);
        lastblink = now;
        timeout = blinktimeout;
      }
    }

    draw();
    XFlush(xw.dpy);
    drawing = 0;
    if (tt >= 0 && (timeout < 0 || tt < timeout))
      timeout = tt;
  }
}

void
usage(void) {
  die("usage: %s [-aiv] [-c class] [-f font] [-g geometry]"
      " [-n name] [-o file]\n"
      "          [-T title] [-t title] [-w windowid]"
      " [[-e] command [args ...]]\n"
      "       %s [-aiv] [-c class] [-f font] [-g geometry]"
      " [-n name] [-o file]\n"
      "          [-T title] [-t title] [-w windowid] -l line"
      " [stty_args ...]\n",
      argv0, argv0);
}

/* ------------------------------------------------------------------ */
/* configuration                                                        */
/* ------------------------------------------------------------------ */

/* derived from the perl extension list */
int selectionext, matcherenabled, confirmpasteext, readlineext;
int matcherbutton = 2;
uint matchermask, matcherstate;

/* -g geometry */
static void
parsegeometry(const char *s) {
  int x, y;
  uint w, h;

  xw.gm = XParseGeometry(s, &x, &y, &w, &h);
  if (xw.gm & XValue)
    xw.l = x;
  if (xw.gm & YValue)
    xw.t = y;
  if ((xw.gm & WidthValue) && (int)w > 0)
    cols = w;
  if ((xw.gm & HeightValue) && (int)h > 0)
    rows = h;
}

/* the urxvt perl extension list (config.h: perlext) */
static void
parseperlext(const char *list) {
  static const struct {
    const char *name;
    int ext;
  } exts[] = {
    {"selection", EXT_SELECTION},
    {"readline", EXT_READLINE},
    {"searchable-scrollback", EXT_SEARCHABLE},
    {"confirm-paste", EXT_CONFIRMPASTE},
    {"matcher", EXT_MATCHER},
    {"resize-font", EXT_RESIZEFONT},
    {"keyboard-select", EXT_KBDSELECT},
    {"option-popup", EXT_OPTIONPOPUP},
    {"selection-popup", EXT_SELPOPUP},
  };
  char *s, *tok, *save = NULL, *p;
  int i, j, del;

  if (!list)
    return;
  s = xstrdup(list);
  for (tok = strtok_r(s, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
    while (*tok == ' ')
      tok++;
    if (!strcmp(tok, "default")) {
      extensions |= EXT_SELECTION | EXT_OPTIONPOPUP | EXT_SELPOPUP |
                    EXT_READLINE | EXT_SEARCHABLE | EXT_CONFIRMPASTE;
      /* extensions referenced by keysym actions */
      for (j = 0; j < nukeys; j++) {
        p = ukeys[j].action;
        if (!strncmp(p, "string:", 7) || !strncmp(p, "command:", 8) ||
            !strncmp(p, "builtin", 7) || !strncmp(p, "perl:", 5))
          continue;
        for (i = 0; i < LEN(exts); i++) {
          if (!strncmp(p, exts[i].name, strlen(exts[i].name)) &&
              p[strlen(exts[i].name)] == ':')
            extensions |= exts[i].ext;
        }
      }
      continue;
    }
    del = *tok == '-' || *tok == '/';
    if (del)
      tok++;
    if ((p = strchr(tok, '<'))) /* arguments: matcher<1> */
      *p = '\0';
    for (i = 0; i < LEN(exts); i++) {
      if (strcmp(tok, exts[i].name))
        continue;
      if (del)
        extensions &= ~exts[i].ext;
      else
        extensions |= exts[i].ext;
      if (!del && p && exts[i].ext == EXT_MATCHER)
        matcherbuttonres = xstrdup(p + 1);
    }
  }
  free(s);
}

/* key bindings and extensions from config.h */
static void
xinitconfig(void) {
  static const char *rf[][2] = {
    {"smaller", "C-minus"},
    {"bigger", "C-plus"},
    {"reset", "C-equal"},
    {"show", "C-question"},
  };
  char act[64], *v;
  int i;

  for (i = 0; i < LEN(keysyms); i++)
    ukbind(keysyms[i][0], keysyms[i][1]);

  parseperlext(perlext);

  /* default bindings of the extensions */
  if (extenabled(EXT_SEARCHABLE) && !ukbound("M-s"))
    ukbind("M-s", "searchable-scrollback:start");
  if (extenabled(EXT_RESIZEFONT)) {
    for (i = 0; i < LEN(rf); i++) {
      snprintf(act, sizeof(act), "resize-font:%s", rf[i][0]);
      if (!ukbound(rf[i][1]))
        ukbind(rf[i][1], act);
    }
  }

  selectionext = extenabled(EXT_SELECTION);
  readlineext = extenabled(EXT_READLINE);
  confirmpasteext = extenabled(EXT_CONFIRMPASTE);
  matcherenabled = extenabled(EXT_MATCHER);

  /* matcher button: [CSM]*<number> */
  matcherbutton = 2;
  matcherstate = 0;
  for (v = matcherbuttonres; v && *v; v++) {
    if (isdigit((uchar)*v))
      matcherbutton = *v - '0';
    else if (*v == 'C')
      matcherstate |= ControlMask;
    else if (*v == 'S')
      matcherstate |= ShiftMask;
    else if (*v == 'M')
      matcherstate |= MATCHERMETA;
  }
}

/* COLORFGBG like urxvt (vim uses it to guess the background) */
static void
xsetenvurxvt(void) {
  char buf[64], fstr[16] = "default", bstr[16] = "default";
  int i;

  for (i = 0; i < 16; i++) {
    if (dc.col[defaultfg].pixel == dc.col[i].pixel) {
      snprintf(fstr, sizeof(fstr), "%d", i);
      break;
    }
  }
  for (i = 0; i < 16; i++) {
    if (dc.col[defaultbg].pixel == dc.col[i].pixel) {
      snprintf(bstr, sizeof(bstr), "default;%d", i);
      break;
    }
  }
  snprintf(buf, sizeof(buf), "%s;%s", fstr, bstr);
  setenv("COLORFGBG", buf, 1);
  setenv("COLORTERM", "truecolor", 1);
  /* inline images (OSC 1337) for pi, which can't detect st by itself */
  setenv("PI_IMAGE_PROTOCOL", "iterm2", 1);
}

int
main(int argc, char *argv[]) {
  xw.l = xw.t = 0;
  xw.isfixed = False;
  xsetcursor(cursorshape);

  ARGBEGIN {
  case 'a':
    allowaltscreen = 0;
    break;
  case 'c':
    opt_class = EARGF(usage());
    break;
  case 'e':
    if (argc > 0)
      --argc, ++argv;
    goto run;
  case 'f':
    opt_font = EARGF(usage());
    break;
  case 'g':
    opt_geometry = EARGF(usage());
    break;
  case 'i':
    xw.isfixed = 1;
    break;
  case 'o':
    opt_io = EARGF(usage());
    break;
  case 'l':
    opt_line = EARGF(usage());
    break;
  case 'n':
    opt_name = EARGF(usage());
    break;
  case 't':
  case 'T':
    opt_title = EARGF(usage());
    break;
  case 'w':
    opt_embed = EARGF(usage());
    break;
  case 'v':
    die("%s " VERSION "\n", argv0);
    break;
  default:
    usage();
  }
  ARGEND;

run:
  if (argc > 0) /* eat all remaining arguments */
    opt_cmd = argv;

  if (!opt_title)
    opt_title = (opt_line || !opt_cmd) ? "st" : opt_cmd[0];

  setlocale(LC_CTYPE, "");
  XSetLocaleModifiers("");

  if (!(xw.dpy = XOpenDisplay(NULL)))
    die("can't open display\n");
  xinitconfig();
  if (opt_geometry)
    parsegeometry(opt_geometry);

  cols = MAX(cols, 1);
  rows = MAX(rows, 1);
  tnew(cols, rows);
  xinit(cols, rows);
  xsetenv();
  xsetenvurxvt();
  selinit();
  run();

  return 0;
}
