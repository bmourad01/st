# st as an rxvt-unicode replacement

This branch is upstream st (git master after 0.9.3) changed to look and
behave like the rxvt-unicode setup in `~/.Xresources`, without copying the
things that were only workarounds for urxvt quirks.

## Configuration

Like any st: edit `config.h` (created from `config.def.h`) and recompile.
X resources are not read; `config.def.h` holds the values of the old
`~/.Xresources` (font list, colours, background opacity, scrollback size,
extensions, URL launcher, key bindings in urxvt keysym syntax, ...).
The urxvt specific workarounds of `~/.Xresources` (termName, the swapped
Ctrl/Alt-arrow keysyms, geometry 80x-2) are not needed.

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
  `readline` (Shift-click moves the cursor) and `selection`.
  `confirm-paste` exists but is off by default: answering its prompt with
  "y" pastes a sanitized version (newlines and tabs replaced by spaces),
  and shells already use bracketed paste.
* Key bindings in `config.h` use urxvt's keysym syntax and matching
  (modifiers of a binding only need to be a subset of the pressed ones).
* Images drawn into the terminal window by `w3mimgdisplay` (w3m,
  ranger's `preview_images_method w3m`) work: like urxvt, the text is drawn
  into a child window of `$WINDOWID`, and only the cells that changed are
  copied to the window, so images stay until the text below them changes.
* Inline images with iTerm2's protocol (`OSC 1337;File=...;inline=1:...`),
  PNG, JPEG and WebP. The image is stored in the cells it covers, so it
  scrolls, goes into the scrollback and is erased like text. st answers the
  size reports `CSI 14/16/18 t` and exports `PI_IMAGE_PROTOCOL=iterm2`, so
  pi shows images. Needs libpng, libjpeg and libwebp.
* Mouse modes 1005 and 1015, 1010/1011 (the encodings only).

## What is deliberately different

* `TERM=st-256color` and st's (xterm style) key sequences instead of
  urxvt's, so Ctrl/Alt-arrows need no remapping.
* On resize, st doesn't anchor the screen at the bottom (urxvt pushes the
  prompt down when the window grows, which is what `geometry: 80x-2` worked
  around). Blank lines below the cursor are dropped instead, and the
  scrollback comes back when the window grows.
* `secondaryWheel` (not supported by the installed urxvt) works: on the
  alternate screen the wheel sends cursor keys instead of showing the
  scrollback of the primary screen.
* Faint and strike-through text work (urxvt ignores them). Concealed text
  (SGR 8) is ignored like in urxvt: e.g. gotop sends it when it means
  reverse video.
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
