# Terminal output backends

DOSBox-X can render directly in a POSIX terminal when it is built with the
optional terminal backend. Two outputs are available:

- `output=kitty` uses the Kitty graphics and keyboard protocols. It preserves
  the guest framebuffer's full resolution, reports real key press/repeat/release
  events, and uses pixel-accurate mouse coordinates. This is the recommended
  mode in Kitty and compatible terminals.
- `output=terminal` is an ANSI fallback for terminals with true-color and
  Unicode support. It renders half blocks and synthesizes key releases for
  terminals without the Kitty keyboard protocol.

The feature is opt-in and requires an SDL2 build on a POSIX host:

```sh
./autogen.sh
./configure --enable-sdl2 --enable-terminal
make -j"$(getconf _NPROCESSORS_ONLN)"
```

Run the resulting binary in a real TTY. Keep diagnostics off stdout because
stdout carries the graphics protocol; redirecting stderr to a log also keeps
diagnostics out of the rendered screen:

```sh
./src/dosbox-x -set "sdl output=kitty" 2>dosbox-terminal.log
```

The convenience wrapper does the same thing. Set `DOSBOX_X_BINARY` when the
binary is not at `./src/dosbox-x`, and set `DOSBOX_TERMINAL_OUTPUT=terminal` for
the ANSI fallback:

```sh
DOSBOX_X_BINARY=/path/to/dosbox-x scripts/run-dosbox-terminal.sh
```

The output can also be changed at runtime from the DOSBox-X shell with
`CONFIG -set output=kitty` or `CONFIG -set output=terminal`. Switching away
from a terminal output restores the prior terminal modes before the next SDL
backend starts.

Kitty frames are transmitted inline, so `ssh -t host ...` works without a
shared filesystem. Builds with zlib compress frame payloads when compression
reduces their size. When running through tmux, enable graphics passthrough in
tmux as well:

```tmux
set -g allow-passthrough on
```

On a headless Linux host, terminal outputs select SDL's dummy video driver unless
`videodriver` or `SDL_VIDEODRIVER` is explicitly set. They therefore do not
require X11, Wayland, or SSH X forwarding on the machine running DOSBox-X.

`aspect=true` fits and centers the image using the terminal's reported cell and
pixel geometry; `aspect=false` fills the pane. Resizing the pane triggers a new
placement. Kitty mode normally sends one changed row band with `a=f,r=1` and
periodically sends a complete `a=T` frame to recover from a dropped update.

Input is delivered directly to the emulated keyboard and mouse. In Kitty mode,
the backend requests keyboard protocol flags `>15u` and SGR pixel mouse mode
1016. Press Ctrl+Alt+Q to leave DOSBox-X; Ctrl+C is passed to the guest. The
backend skips SDL quit-confirmation dialogs that cannot be displayed headlessly,
uses the alternate screen, and restores terminal modes on normal exit and on
handled termination signals.

This backend intentionally does not expose SDL fullscreen, mouse capture, the
graphical configuration tool, or host IME input while active. If a process is
killed with an unhandleable signal, run `reset` or `stty sane` to restore the
shell terminal. Set `DOSBOX_TERM_STATS=1` to write five-second frame and wire-rate
statistics to stderr.

The implementation follows the official
[Kitty graphics protocol](https://sw.kovidgoyal.net/kitty/graphics-protocol/),
[Kitty keyboard protocol](https://sw.kovidgoyal.net/kitty/keyboard-protocol/),
and [xterm SGR pixel mouse mode
1016](https://invisible-island.net/xterm/ctlseqs/ctlseqs.html).
