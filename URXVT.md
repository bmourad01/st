# st as an rxvt-unicode replacement

This branch is upstream st (git master after 0.9.3) changed to look and
behave like the rxvt-unicode setup in `~/.Xresources`, without copying the
things that were only workarounds for urxvt quirks.

## Configuration

`config.def.h` holds the defaults (they mirror `~/.Xresources`). At startup
st reads the X resource database like urxvt does, so `URxvt.*` resources
apply. `st.*` resources override the `URxvt.*` ones for st only.

Supported resources: `font` (urxvt font list, e.g.
`xft:Consolas:pixelsize=11, xft:symbola:size=11`), `letterSpace`,
`lineSpace`, `internalBorder`, `geometry`, `saveLines`, `depth`,
`background` (with `[alpha]`), `foreground`, `cursorColor`,
`cursorColor2`, `color0`..`color15`, `secondaryScreen`, `secondaryScroll`,
`secondaryWheel`, `scrollTtyOutput`, `scrollTtyKeypress`,
`scrollWithBuffer`, `mouseWheelScrollPage`, `pastableTabs`, `cutchars`,
`multiClickTime`, `modifier`, `urgentOnBell`, `visualBell`,
`cursorUnderline`, `perl-ext-common`, `perl-ext`, `url-launcher`,
`matcher.button`, `matcher.launcher`, `keyboard-select.clipboard`,
`resize-font.step`, `searchable-scrollback` and `keysym.*`.

## What is like urxvt

* Cell size and font metrics like Void's urxvt build (which carries
  `font-width-fix.patch` and `line-spacing-fix.patch`), fallback fonts of
  the font list are shrunk to the cell height, glyphs are centred in the
  cell, box drawing (U+2500..U+259F) is drawn by st like urxvt does.
* 32 bit visual with the background alpha, urxvt's cursor rendering,
  overlays (black on yellow).
* Scrollback of `saveLines` lines, lines are saved when scrolled off the
  top (also with a scroll region), output jumps to the bottom
  (scrollTtyOutput), Shift-PageUp/PageDown scroll a page, the wheel scrolls
  5 lines, Shift-wheel 1 line, Ctrl-wheel is urxvt's "slip wheel".
* Lines are re-wrapped when the window is resized.
* Selection is a port of urxvt's: double click uses the patterns of the
  `selection` extension (each further click selects a larger match),
  triple click lines, button 3 extends, Shift-button 1 extends, Meta-drag
  selects a rectangle, button 2 pastes PRIMARY (Meta-button 2 CLIPBOARD),
  Ctrl-Meta-c/v copy/paste CLIPBOARD, Shift-Insert pastes PRIMARY, tabs are
  kept in the selection (pastableTabs). Selection scrolls when dragging
  outside the window.
* Extensions (C implementations of the perl ones):
  `matcher` (URLs underlined, launched with button 1),
  `keyboard-select` (M-Escape), `searchable-scrollback` (M-s),
  `resize-font` (C-minus, C-plus, C-equal, C-question),
  `confirm-paste`, `readline` (Shift-click moves the cursor) and
  `selection`.
* Keysym bindings use urxvt's syntax and matching (modifiers of a binding
  only need to be a subset of the pressed ones).
* Mouse modes 1005 and 1015, 1010/1011 (the encodings only).

## What is deliberately different

* `TERM=st-256color` and st's (xterm style) key sequences instead of
  urxvt's. The `URxvt.keysym.Control-Left` etc. string remaps only existed
  to make urxvt send xterm-like sequences (`.zshrc` handles the rest), so
  only `URxvt.keysym.*` bindings to extension actions are used.
  `st.keysym.*` resources are used as they are.
* On resize, st doesn't anchor the screen at the bottom (urxvt pushes the
  prompt down when the window grows, which is what `geometry: 80x-2` worked
  around). Blank lines below the cursor are dropped instead, and the
  scrollback comes back when the window grows.
* `secondaryWheel` (not supported by the installed urxvt) works: on the
  alternate screen the wheel sends cursor keys instead of showing the
  scrollback of the primary screen.
* Faint, strike-through and invisible text work (urxvt ignores them).
* Fonts missing a glyph fall back to fontconfig, not urxvt's fallback
  list of core X fonts.
* No ISO 14755 mode (the "KEYCAP PICTURE INSERT MODE" overlay on
  Ctrl+Shift), no option-popup/selection-popup menus, no daemon mode
  (urxvtd/urxvtc), no matcher:list/matcher:select.
* Dragging that starts on a URL doesn't select text.
* Mouse reporting is st's: motion is reported with the buttons actually
  held. urxvt keeps reporting the last pressed button, so after a wheel
  event every mouse move is sent as "wheel + motion" to applications using
  any-event tracking (1003), which makes e.g. pi's TUI scroll when the
  mouse moves. Like in st, only Shift bypasses mouse reporting (urxvt also
  uses Meta).

`linedraw.h` is taken from rxvt-unicode (GPL-3.0-or-later).
