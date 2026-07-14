#include "config.h"

#if C_TERMINAL

#include <sys/ioctl.h>
#include <sys/time.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <signal.h>
#include <string>
#include <vector>

#if C_LIBZ
#include <zlib.h>
#endif

#include "dosbox.h"
#include "keyboard.h"
#include "logging.h"
#include "menudef.h"
#include "mouse.h"
#include "render.h"
#include "sdlmain.h"
#include <output/output_tools_xbrz.h>

#if !defined(C_SDL2)
#error "terminal output requires SDL2"
#endif

extern bool user_cursor_locked;
extern MOUSE_EMULATION user_cursor_emulation;

namespace {

constexpr uint32_t LegacyKeyHoldMs = 150;
constexpr uint32_t LegacyEscapeTimeoutMs = 30;
constexpr size_t KittyChunkSize = 4096;
constexpr uint32_t KittyFullRefreshMs = 5000;

struct TerminalGeometry {
    int cols = 80;
    int rows = 24;
    int pixel_width = 0;
    int pixel_height = 0;
};

struct Placement {
    int cols = 80;
    int rows = 24;
    int col = 0;
    int row = 0;
};

struct HeldKey {
    KBD_KEYS key = KBD_NONE;
    uint32_t release_at = 0;
};

static struct termios saved_termios = {};
static bool raw_mode_enabled = false;
static bool terminal_active = false;
static bool kitty_output = false;
static bool in_tmux = false;
static bool atexit_registered = false;
static bool signal_handlers_installed = false;
static bool quit_event_queued = false;
static bool saved_user_cursor_locked = false;
static MOUSE_EMULATION saved_user_cursor_emulation = MOUSE_EMULATION_NEVER;
static bool saved_sdl_mouse_locked = false;
static bool mouse_state_saved = false;

static struct sigaction saved_sigint = {};
static struct sigaction saved_sigterm = {};
static struct sigaction saved_sigquit = {};
static struct sigaction saved_sighup = {};
static struct sigaction saved_sigwinch = {};
static volatile sig_atomic_t quit_requested = 0;
static volatile sig_atomic_t resize_requested = 0;

static struct timeval start_time = {};
static TerminalGeometry terminal_geometry = {};
static Placement placement = {};
static bool layout_dirty = true;

static std::vector<HeldKey> held_keys = {};
static bool direct_keys[KBD_LAST] = {};
static std::string input_buffer = {};
static uint32_t escape_sequence_since = 0;

static double last_mouse_x = -1.0;
static double last_mouse_y = -1.0;

static std::vector<uint32_t> ansi_previous = {};
static int ansi_previous_cols = 0;
static int ansi_previous_rows = 0;
static bool ansi_previous_valid = false;

static std::vector<uint8_t> kitty_previous = {};
static std::vector<uint8_t> kitty_current = {};
static int kitty_previous_width = 0;
static int kitty_previous_height = 0;
static bool kitty_placed = false;
static uint32_t kitty_last_full = 0;
static unsigned int kitty_image_id = 0;

struct FrameStatistics {
    int enabled = -1;
    uint32_t frames_seen = 0;
    uint32_t idle_frames = 0;
    uint32_t last_report = 0;
    unsigned long long total_bytes = 0;
};

static FrameStatistics frame_statistics = {};
static uint32_t last_geometry_poll = 0;

static uint32_t get_ticks_ms()
{
    struct timeval now = {};
    gettimeofday(&now, nullptr);
    return static_cast<uint32_t>((now.tv_sec - start_time.tv_sec) * 1000 +
                                 (now.tv_usec - start_time.tv_usec) / 1000);
}

static bool write_all(const char *data, size_t size)
{
    while (size > 0) {
        const ssize_t written = write(STDOUT_FILENO, data, size);
        if (written < 0) {
            if (errno == EINTR) {
                if (quit_requested)
                    return false;
                continue;
            }
            return false;
        }
        if (written == 0)
            return false;
        data += written;
        size -= static_cast<size_t>(written);
    }
    return true;
}

static bool write_all(const std::string &data)
{
    return data.empty() || write_all(data.data(), data.size());
}

static void append_kitty_apc(std::string &out,
                             const std::string &control,
                             const std::string &payload = std::string())
{
    if (in_tmux) {
        out += "\033Ptmux;\033\033_G";
        out += control;
        if (!payload.empty()) {
            out += ';';
            out += payload;
        }
        out += "\033\033\\\033\\";
    } else {
        out += "\033_G";
        out += control;
        if (!payload.empty()) {
            out += ';';
            out += payload;
        }
        out += "\033\\";
    }
}

static void delete_kitty_image()
{
    if (!kitty_image_id)
        return;

    char control[96] = {};
    snprintf(control, sizeof(control),
             "a=d,d=I,i=%u,q=2", kitty_image_id);
    std::string sequence = {};
    append_kitty_apc(sequence, control);
    write_all(sequence);
}

static void quit_signal_handler(int)
{
    quit_requested = 1;
}

static void resize_signal_handler(int)
{
    resize_requested = 1;
}

static void install_signal_handlers()
{
    if (signal_handlers_installed)
        return;

    struct sigaction quit_action = {};
    sigemptyset(&quit_action.sa_mask);
    quit_action.sa_handler = quit_signal_handler;

    struct sigaction resize_action = {};
    sigemptyset(&resize_action.sa_mask);
    resize_action.sa_handler = resize_signal_handler;

    sigaction(SIGINT, &quit_action, &saved_sigint);
    sigaction(SIGTERM, &quit_action, &saved_sigterm);
    sigaction(SIGQUIT, &quit_action, &saved_sigquit);
    sigaction(SIGHUP, &quit_action, &saved_sighup);
    sigaction(SIGWINCH, &resize_action, &saved_sigwinch);
    signal_handlers_installed = true;
}

static void restore_signal_handlers()
{
    if (!signal_handlers_installed)
        return;
    sigaction(SIGINT, &saved_sigint, nullptr);
    sigaction(SIGTERM, &saved_sigterm, nullptr);
    sigaction(SIGQUIT, &saved_sigquit, nullptr);
    sigaction(SIGHUP, &saved_sighup, nullptr);
    sigaction(SIGWINCH, &saved_sigwinch, nullptr);
    signal_handlers_installed = false;
}

static bool refresh_terminal_geometry()
{
    struct winsize ws = {};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0 &&
        ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) != 0)
        return false;

    TerminalGeometry next = terminal_geometry;
    if (ws.ws_col > 0)
        next.cols = ws.ws_col;
    if (ws.ws_row > 0)
        next.rows = ws.ws_row;
    next.pixel_width = ws.ws_xpixel;
    next.pixel_height = ws.ws_ypixel;

    next.cols = std::max(1, next.cols);
    next.rows = std::max(1, next.rows);

    const bool changed = next.cols != terminal_geometry.cols ||
                         next.rows != terminal_geometry.rows ||
                         next.pixel_width != terminal_geometry.pixel_width ||
                         next.pixel_height != terminal_geometry.pixel_height;
    terminal_geometry = next;
    if (changed)
        layout_dirty = true;
    return changed;
}

static Placement calculate_placement()
{
    Placement result = {};
    result.cols = terminal_geometry.cols;
    result.rows = terminal_geometry.rows;

    if (render.aspect == ASPECT_FALSE || sdl.srcAspect.xToY <= 0.0)
        return result;

    double cell_width = 1.0;
    double cell_height = 2.0;
    if (kitty_output) {
        cell_width = terminal_geometry.pixel_width > 0
                             ? static_cast<double>(terminal_geometry.pixel_width) /
                                       terminal_geometry.cols
                             : 8.0;
        cell_height = terminal_geometry.pixel_height > 0
                              ? static_cast<double>(terminal_geometry.pixel_height) /
                                        terminal_geometry.rows
                              : 16.0;
    }

    const double pane_width = terminal_geometry.cols * cell_width;
    const double pane_height = terminal_geometry.rows * cell_height;
    const double desired_aspect = sdl.srcAspect.xToY;

    double image_width = pane_width;
    double image_height = image_width / desired_aspect;
    if (image_height > pane_height) {
        image_height = pane_height;
        image_width = image_height * desired_aspect;
    }

    result.cols = std::max(1, std::min(terminal_geometry.cols,
                                      static_cast<int>(std::lround(image_width /
                                                                   cell_width))));
    result.rows = std::max(1, std::min(terminal_geometry.rows,
                                      static_cast<int>(std::lround(image_height /
                                                                   cell_height))));
    result.col = (terminal_geometry.cols - result.cols) / 2;
    result.row = (terminal_geometry.rows - result.rows) / 2;
    return result;
}

static bool same_placement(const Placement &a, const Placement &b)
{
    return a.cols == b.cols && a.rows == b.rows &&
           a.col == b.col && a.row == b.row;
}

static void reset_render_history()
{
    ansi_previous.clear();
    ansi_previous_cols = 0;
    ansi_previous_rows = 0;
    ansi_previous_valid = false;
    kitty_previous.clear();
    kitty_current.clear();
    kitty_previous_width = 0;
    kitty_previous_height = 0;
    kitty_placed = false;
    kitty_last_full = 0;
}

static void update_layout()
{
    if (!layout_dirty)
        return;

    const Placement next = calculate_placement();
    const bool changed = !same_placement(next, placement);
    placement = next;
    layout_dirty = false;

    if (!changed && (kitty_placed || !ansi_previous.empty()))
        return;

    if (kitty_output)
        delete_kitty_image();
    write_all("\033[2J\033[H", 7);
    reset_render_history();
}

static unsigned int make_kitty_image_id()
{
    uint32_t hash = 2166136261u;

    const char *identifiers[] = {
        getenv("KITTY_WINDOW_ID"),
        getenv("TMUX_PANE"),
        getenv("SSH_CONNECTION"),
    };
    for (const char *value : identifiers) {
        if (!value || !*value)
            continue;
        while (*value) {
            hash ^= static_cast<unsigned char>(*value++);
            hash *= 16777619u;
        }
        hash ^= 0xffu;
        hash *= 16777619u;
    }

    const uint64_t process_identity =
            (static_cast<uint64_t>(static_cast<uint32_t>(getpid())) << 32) ^
            static_cast<uint64_t>(start_time.tv_sec) ^
            (static_cast<uint64_t>(start_time.tv_usec) << 12);
    for (unsigned int shift = 0; shift < 64; shift += 8) {
        hash ^= static_cast<uint8_t>(process_identity >> shift);
        hash *= 16777619u;
    }
    return hash ? hash : 1u;
}

static void restore_terminal()
{
    if (!terminal_active && !raw_mode_enabled)
        return;

    std::string sequence = {};
    if (kitty_output)
        sequence += "\033[<u";
    sequence += "\033[?1000l\033[?1002l\033[?1003l\033[?1006l\033[?1016l";
    sequence += "\033[?2004l\033[?7h\033[0m";
    if (kitty_output)
    {
        char control[96] = {};
        snprintf(control, sizeof(control),
                 "a=d,d=I,i=%u,q=2", kitty_image_id);
        append_kitty_apc(sequence, control);
    }
    sequence += "\033[?25h\033[?1049l";
    write_all(sequence);

    if (raw_mode_enabled) {
        tcsetattr(STDIN_FILENO, TCSADRAIN, &saved_termios);
        raw_mode_enabled = false;
    }
    restore_signal_handlers();
    terminal_active = false;
}

static void restore_mouse_state()
{
    if (!mouse_state_saved)
        return;
    user_cursor_locked = saved_user_cursor_locked;
    user_cursor_emulation = saved_user_cursor_emulation;
    sdl.mouse.locked = saved_sdl_mouse_locked;
    mouse_state_saved = false;
}

static void terminal_atexit()
{
    restore_terminal();
}

static bool enter_terminal()
{
    if (terminal_active)
        return true;
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        LOG_MSG("TERMINAL: input and output must both be attached to a TTY");
        return false;
    }
    if (tcgetattr(STDIN_FILENO, &saved_termios) != 0) {
        LOG_MSG("TERMINAL: tcgetattr failed: %s", strerror(errno));
        return false;
    }

    gettimeofday(&start_time, nullptr);
    refresh_terminal_geometry();
    const char *tmux_environment = getenv("TMUX");
    in_tmux = tmux_environment && *tmux_environment;
    kitty_image_id = make_kitty_image_id();

    struct termios raw = saved_termios;
    raw.c_iflag &= static_cast<tcflag_t>(~(BRKINT | ICRNL | IGNBRK | IGNCR |
                                           INLCR | INPCK | ISTRIP | IXON |
                                           PARMRK));
    raw.c_oflag &= static_cast<tcflag_t>(~OPOST);
    raw.c_cflag &= static_cast<tcflag_t>(~(CSIZE | PARENB));
    raw.c_cflag |= CS8;
    raw.c_lflag &= static_cast<tcflag_t>(~(ECHO | ECHONL | ICANON | IEXTEN |
                                           ISIG));
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) {
        LOG_MSG("TERMINAL: tcsetattr failed: %s", strerror(errno));
        return false;
    }
    raw_mode_enabled = true;
    install_signal_handlers();

    saved_user_cursor_locked = user_cursor_locked;
    saved_user_cursor_emulation = user_cursor_emulation;
    saved_sdl_mouse_locked = sdl.mouse.locked;
    mouse_state_saved = true;
    user_cursor_locked = true;
    user_cursor_emulation = MOUSE_EMULATION_ALWAYS;
    sdl.mouse.locked = true;

    std::string sequence = "\033[?1049h\033[2J\033[H\033[?25l\033[?7l";
    if (kitty_output)
        sequence += "\033[>15u";
    sequence += "\033[?1003h\033[?1006h";
    if (kitty_output)
        sequence += "\033[?1016h";
    sequence += "\033[?2004h";

    LOG_MSG("TERMINAL: %s output, terminal %dx%d%s",
            kitty_output ? "Kitty graphics" : "ANSI half-block",
            terminal_geometry.cols,
            terminal_geometry.rows,
            in_tmux ? " through tmux passthrough" : "");
    if (!write_all(sequence)) {
        LOG_MSG("TERMINAL: failed to initialize terminal output: %s",
                strerror(errno));
        restore_terminal();
        restore_mouse_state();
        return false;
    }
    terminal_active = true;
    layout_dirty = true;
    frame_statistics = {};
    last_geometry_poll = 0;
    return true;
}

static void release_all_keys()
{
    for (const auto &held : held_keys)
        KEYBOARD_AddKey(held.key, false);
    held_keys.clear();

    for (int i = 1; i < KBD_LAST; ++i) {
        if (direct_keys[i]) {
            KEYBOARD_AddKey(static_cast<KBD_KEYS>(i), false);
            direct_keys[i] = false;
        }
    }
}

static void queue_quit_event()
{
    if (quit_event_queued)
        return;
    release_all_keys();
    SDL_Event event = {};
    event.type = SDL_QUIT;
    quit_event_queued = SDL_PushEvent(&event) == 1;
}

static void press_legacy_key(const KBD_KEYS key)
{
    if (key == KBD_NONE)
        return;
    const uint32_t release_at = get_ticks_ms() + LegacyKeyHoldMs;
    for (auto &held : held_keys) {
        if (held.key == key) {
            // Repeated make codes are how a physical keyboard reports
            // typematic input. Emit one here as well so rapid input and
            // bracketed paste do not collapse repeated characters.
            KEYBOARD_AddKey(key, true);
            held.release_at = release_at;
            return;
        }
    }
    KEYBOARD_AddKey(key, true);
    held_keys.push_back({key, release_at});
}

static void update_legacy_keys()
{
    const uint32_t now = get_ticks_ms();
    for (size_t i = 0; i < held_keys.size();) {
        if (static_cast<int32_t>(now - held_keys[i].release_at) >= 0) {
            KEYBOARD_AddKey(held_keys[i].key, false);
            held_keys[i] = held_keys.back();
            held_keys.pop_back();
        } else {
            ++i;
        }
    }
}

static KBD_KEYS ascii_key(const unsigned int code, bool &needs_shift)
{
    static const KBD_KEYS letter_keys[26] = {
        KBD_a, KBD_b, KBD_c, KBD_d, KBD_e, KBD_f, KBD_g,
        KBD_h, KBD_i, KBD_j, KBD_k, KBD_l, KBD_m, KBD_n,
        KBD_o, KBD_p, KBD_q, KBD_r, KBD_s, KBD_t, KBD_u,
        KBD_v, KBD_w, KBD_x, KBD_y, KBD_z,
    };
    needs_shift = false;
    if (code >= 'a' && code <= 'z')
        return letter_keys[code - 'a'];
    if (code >= 'A' && code <= 'Z') {
        needs_shift = true;
        return letter_keys[code - 'A'];
    }
    if (code >= '1' && code <= '9')
        return static_cast<KBD_KEYS>(KBD_1 + (code - '1'));
    if (code == '0')
        return KBD_0;

    switch (code) {
    case 27: return KBD_esc;
    case 9: return KBD_tab;
    case 8:
    case 127: return KBD_backspace;
    case 10:
    case 13: return KBD_enter;
    case ' ': return KBD_space;
    case '`': return KBD_grave;
    case '~': needs_shift = true; return KBD_grave;
    case '-': return KBD_minus;
    case '_': needs_shift = true; return KBD_minus;
    case '=': return KBD_equals;
    case '+': needs_shift = true; return KBD_equals;
    case '[': return KBD_leftbracket;
    case '{': needs_shift = true; return KBD_leftbracket;
    case ']': return KBD_rightbracket;
    case '}': needs_shift = true; return KBD_rightbracket;
    case '\\': return KBD_backslash;
    case '|': needs_shift = true; return KBD_backslash;
    case ';': return KBD_semicolon;
    case ':': needs_shift = true; return KBD_semicolon;
    case '\'': return KBD_quote;
    case '"': needs_shift = true; return KBD_quote;
    case ',': return KBD_comma;
    case '<': needs_shift = true; return KBD_comma;
    case '.': return KBD_period;
    case '>': needs_shift = true; return KBD_period;
    case '/': return KBD_slash;
    case '?': needs_shift = true; return KBD_slash;
    case '!': needs_shift = true; return KBD_1;
    case '@': needs_shift = true; return KBD_2;
    case '#': needs_shift = true; return KBD_3;
    case '$': needs_shift = true; return KBD_4;
    case '%': needs_shift = true; return KBD_5;
    case '^': needs_shift = true; return KBD_6;
    case '&': needs_shift = true; return KBD_7;
    case '*': needs_shift = true; return KBD_8;
    case '(': needs_shift = true; return KBD_9;
    case ')': needs_shift = true; return KBD_0;
    default: return KBD_NONE;
    }
}

static void send_legacy_key(const KBD_KEYS key, const unsigned int modifiers)
{
    if (key == KBD_NONE)
        return;
    if (modifiers & 1u) KEYBOARD_AddKey(KBD_leftshift, true);
    if (modifiers & 2u) KEYBOARD_AddKey(KBD_leftalt, true);
    if (modifiers & 4u) KEYBOARD_AddKey(KBD_leftctrl, true);
    if (modifiers & 8u) KEYBOARD_AddKey(KBD_lwindows, true);
    press_legacy_key(key);
    if (modifiers & 8u) KEYBOARD_AddKey(KBD_lwindows, false);
    if (modifiers & 4u) KEYBOARD_AddKey(KBD_leftctrl, false);
    if (modifiers & 2u) KEYBOARD_AddKey(KBD_leftalt, false);
    if (modifiers & 1u) KEYBOARD_AddKey(KBD_leftshift, false);
}

static void handle_legacy_byte(const unsigned char byte, unsigned int modifiers = 0)
{
    KBD_KEYS key = KBD_NONE;
    bool needs_shift = false;

    if (byte == 0) {
        key = KBD_space;
        modifiers |= 4u;
    } else if (byte >= 1 && byte <= 26 && byte != 8 && byte != 9 &&
        byte != 10 && byte != 13) {
        key = ascii_key(static_cast<unsigned int>('a' + byte - 1), needs_shift);
        modifiers |= 4u;
    } else if (byte == 28) {
        key = KBD_backslash;
        modifiers |= 4u;
    } else if (byte == 29) {
        key = KBD_rightbracket;
        modifiers |= 4u;
    } else if (byte == 30) {
        key = KBD_6;
        modifiers |= 4u;
    } else if (byte == 31) {
        key = KBD_minus;
        modifiers |= 5u;
    } else {
        key = ascii_key(byte, needs_shift);
        if (needs_shift)
            modifiers |= 1u;
    }

    if (key == KBD_q && (modifiers & (2u | 4u)) == (2u | 4u)) {
        queue_quit_event();
        return;
    }
    send_legacy_key(key, modifiers);
}

static KBD_KEYS kitty_functional_key(const unsigned int code)
{
    switch (code) {
    case 57344: return KBD_esc;
    case 57345: return KBD_enter;
    case 57346: return KBD_tab;
    case 57347: return KBD_backspace;
    case 57348: return KBD_insert;
    case 57349: return KBD_delete;
    case 57350: return KBD_left;
    case 57351: return KBD_right;
    case 57352: return KBD_up;
    case 57353: return KBD_down;
    case 57354: return KBD_pageup;
    case 57355: return KBD_pagedown;
    case 57356: return KBD_home;
    case 57357: return KBD_end;
    case 57358: return KBD_capslock;
    case 57359: return KBD_scrolllock;
    case 57360: return KBD_numlock;
    case 57361: return KBD_printscreen;
    case 57362: return KBD_pause;
    case 57363: return KBD_rwinmenu;
    case 57399: return KBD_kp0;
    case 57400: return KBD_kp1;
    case 57401: return KBD_kp2;
    case 57402: return KBD_kp3;
    case 57403: return KBD_kp4;
    case 57404: return KBD_kp5;
    case 57405: return KBD_kp6;
    case 57406: return KBD_kp7;
    case 57407: return KBD_kp8;
    case 57408: return KBD_kp9;
    case 57409: return KBD_kpperiod;
    case 57410: return KBD_kpdivide;
    case 57411: return KBD_kpmultiply;
    case 57412: return KBD_kpminus;
    case 57413: return KBD_kpplus;
    case 57414: return KBD_kpenter;
    case 57415: return KBD_kpequals;
    case 57416: return KBD_kpcomma;
    case 57417: return KBD_kp4;
    case 57418: return KBD_kp6;
    case 57419: return KBD_kp8;
    case 57420: return KBD_kp2;
    case 57421: return KBD_kp9;
    case 57422: return KBD_kp3;
    case 57423: return KBD_kp7;
    case 57424: return KBD_kp1;
    case 57425: return KBD_kp0;
    case 57426: return KBD_kpperiod;
    case 57427: return KBD_kp5;
    case 57441: return KBD_leftshift;
    case 57442: return KBD_leftctrl;
    case 57443: return KBD_leftalt;
    case 57444: return KBD_lwindows;
    case 57447: return KBD_rightshift;
    case 57448: return KBD_rightctrl;
    case 57449: return KBD_rightalt;
    case 57450: return KBD_rwindows;
    default: break;
    }
    if (code >= 57364 && code <= 57375)
        return static_cast<KBD_KEYS>(KBD_f1 + (code - 57364));
    if (code >= 57376 && code <= 57387)
        return static_cast<KBD_KEYS>(KBD_f13 + (code - 57376));
    return KBD_NONE;
}

static KBD_KEYS kitty_key(const unsigned int code)
{
    const KBD_KEYS functional = kitty_functional_key(code);
    if (functional != KBD_NONE)
        return functional;
    bool ignored_shift = false;
    return ascii_key(code, ignored_shift);
}

static void send_direct_key(const KBD_KEYS key, const int event_type)
{
    if (key <= KBD_NONE || key >= KBD_LAST)
        return;
    if (event_type == 3) {
        if (direct_keys[key])
            KEYBOARD_AddKey(key, false);
        direct_keys[key] = false;
    } else {
        KEYBOARD_AddKey(key, true);
        direct_keys[key] = true;
    }
}

static long parse_number(const std::string &field, const long fallback = 0)
{
    if (field.empty())
        return fallback;
    char *end = nullptr;
    errno = 0;
    const long value = strtol(field.c_str(), &end, 10);
    return errno == 0 && end != field.c_str() && *end == '\0'
                   ? value
                   : fallback;
}

static std::vector<std::string> split(const std::string &text, const char separator)
{
    std::vector<std::string> result = {};
    size_t begin = 0;
    do {
        const size_t end = text.find(separator, begin);
        result.push_back(text.substr(begin, end == std::string::npos
                                                   ? std::string::npos
                                                   : end - begin));
        if (end == std::string::npos)
            break;
        begin = end + 1;
    } while (true);
    return result;
}

static void decode_modifiers(const std::vector<std::string> &parts,
                             unsigned int &modifiers,
                             int &event_type)
{
    modifiers = 0;
    event_type = 1;
    if (parts.size() < 2)
        return;
    const auto mod_parts = split(parts[1], ':');
    const long encoded = parse_number(mod_parts[0], 1);
    modifiers = encoded > 0 ? static_cast<unsigned int>(encoded - 1) : 0;
    if (mod_parts.size() > 1)
        event_type = static_cast<int>(parse_number(mod_parts[1], 1));
}

static void handle_mouse_event(const int encoded_button,
                               const int terminal_x,
                               const int terminal_y,
                               const bool pressed)
{
    // Kitty uses bit 8 for a synthetic "mouse left the window" event. Its
    // coordinates are explicitly undefined and must not move the guest mouse.
    if (encoded_button & 128) {
        last_mouse_x = last_mouse_y = -1.0;
        return;
    }
    if (sdl.clip.w <= 0 || sdl.clip.h <= 0 ||
        placement.cols <= 0 || placement.rows <= 0)
        return;

    double local_x = 0.0;
    double local_y = 0.0;
    double box_width = placement.cols;
    double box_height = placement.rows;

    if (kitty_output) {
        const double cell_width = terminal_geometry.pixel_width > 0
                                          ? static_cast<double>(terminal_geometry.pixel_width) /
                                                    terminal_geometry.cols
                                          : 8.0;
        const double cell_height = terminal_geometry.pixel_height > 0
                                           ? static_cast<double>(terminal_geometry.pixel_height) /
                                                     terminal_geometry.rows
                                           : 16.0;
        local_x = terminal_x - 1.0 - placement.col * cell_width;
        local_y = terminal_y - 1.0 - placement.row * cell_height;
        box_width *= cell_width;
        box_height *= cell_height;
    } else {
        local_x = terminal_x - 1 - placement.col;
        local_y = terminal_y - 1 - placement.row;
    }

    local_x = std::max(0.0, std::min(box_width - 1.0, local_x));
    local_y = std::max(0.0, std::min(box_height - 1.0, local_y));
    const double source_x = box_width > 1.0
                                    ? local_x / (box_width - 1.0) * (sdl.clip.w - 1.0)
                                    : 0.0;
    const double source_y = box_height > 1.0
                                    ? local_y / (box_height - 1.0) * (sdl.clip.h - 1.0)
                                    : 0.0;

    const float normalized_x = sdl.clip.w > 1
                                       ? static_cast<float>(source_x / (sdl.clip.w - 1.0) *
                                                            sdl.mouse.xsensitivity / 100.0)
                                       : 0.0f;
    const float normalized_y = sdl.clip.h > 1
                                       ? static_cast<float>(source_y / (sdl.clip.h - 1.0) *
                                                            sdl.mouse.ysensitivity / 100.0)
                                       : 0.0f;

    const bool motion = (encoded_button & 32) != 0;
    const bool scroll = (encoded_button & 64) != 0;
    const int button = encoded_button & 3;

    if (motion) {
        float relative_x = 0.0f;
        float relative_y = 0.0f;
        if (last_mouse_x >= 0.0) {
            relative_x = static_cast<float>((source_x - last_mouse_x) *
                                            sdl.mouse.xsensitivity / 100.0);
            relative_y = static_cast<float>((source_y - last_mouse_y) *
                                            sdl.mouse.ysensitivity / 100.0);
        }
        Mouse_CursorMoved(relative_x, relative_y,
                          normalized_x, normalized_y, false);
    } else {
        Mouse_CursorMoved(0.0f, 0.0f, normalized_x, normalized_y, false);
    }
    last_mouse_x = source_x;
    last_mouse_y = source_y;

    if (scroll) {
        if (pressed && button == 0)
            Mouse_WheelMoved(-1);
        else if (pressed && button == 1)
            Mouse_WheelMoved(1);
        return;
    }
    if (motion)
        return;

    const uint8_t dosbox_button = button == 0 ? 0 : (button == 1 ? 2 : 1);
    if (pressed)
        Mouse_ButtonPressed(dosbox_button);
    else
        Mouse_ButtonReleased(dosbox_button);
}

static KBD_KEYS legacy_csi_key(const char final, const int number)
{
    switch (final) {
    case 'A': return KBD_up;
    case 'B': return KBD_down;
    case 'C': return KBD_right;
    case 'D': return KBD_left;
    case 'H': return KBD_home;
    case 'F': return KBD_end;
    case 'Z': return KBD_tab;
    case 'P': return KBD_f1;
    case 'Q': return KBD_f2;
    case 'R': return KBD_f3;
    case 'S': return KBD_f4;
    case '~':
        switch (number) {
        case 1: return KBD_home;
        case 2: return KBD_insert;
        case 3: return KBD_delete;
        case 4: return KBD_end;
        case 5: return KBD_pageup;
        case 6: return KBD_pagedown;
        case 7: return KBD_home;
        case 8: return KBD_end;
        case 11: return KBD_f1;
        case 12: return KBD_f2;
        case 13: return KBD_f3;
        case 14: return KBD_f4;
        case 15: return KBD_f5;
        case 17: return KBD_f6;
        case 18: return KBD_f7;
        case 19: return KBD_f8;
        case 20: return KBD_f9;
        case 21: return KBD_f10;
        case 23: return KBD_f11;
        case 24: return KBD_f12;
        default: return KBD_NONE;
        }
    default: return KBD_NONE;
    }
}

static void handle_csi(const std::string &parameters, const char final)
{
    if ((final == 'M' || final == 'm') && !parameters.empty() &&
        parameters[0] == '<') {
        const auto mouse_parts = split(parameters.substr(1), ';');
        if (mouse_parts.size() == 3) {
            handle_mouse_event(static_cast<int>(parse_number(mouse_parts[0])),
                               static_cast<int>(parse_number(mouse_parts[1])),
                               static_cast<int>(parse_number(mouse_parts[2])),
                               final == 'M');
        }
        return;
    }

    const auto parts = split(parameters, ';');
    if (final == 'u') {
        if (parts.empty() || (!parts[0].empty() &&
                              (parts[0][0] == '?' || parts[0][0] == '>')))
            return;
        const auto key_parts = split(parts[0], ':');
        const unsigned int code = static_cast<unsigned int>(
                std::max(0L, parse_number(key_parts[0])));
        unsigned int modifiers = 0;
        int event_type = 1;
        decode_modifiers(parts, modifiers, event_type);
        KBD_KEYS key = kitty_key(code);
        if (key_parts.size() > 2 && !key_parts[2].empty()) {
            const long base_layout_code = parse_number(key_parts[2], -1);
            if (base_layout_code >= 0) {
                const KBD_KEYS base_layout_key = kitty_key(
                        static_cast<unsigned int>(base_layout_code));
                if (base_layout_key != KBD_NONE)
                    key = base_layout_key;
            }
        }
        if (key == KBD_q && (modifiers & (2u | 4u)) == (2u | 4u) &&
            event_type != 3) {
            queue_quit_event();
            return;
        }
        const bool has_event_type = parts.size() > 1 &&
                                    parts[1].find(':') != std::string::npos;
        if (kitty_output && has_event_type &&
            event_type >= 1 && event_type <= 3)
            send_direct_key(key, event_type);
        else
            send_legacy_key(key, modifiers);
        return;
    }

    const int number = parts.empty()
                               ? 0
                               : static_cast<int>(parse_number(split(parts[0], ':')[0]));
    if (final == '~' && (number == 200 || number == 201))
        return;

    const KBD_KEYS key = legacy_csi_key(final, number);
    if (key == KBD_NONE)
        return;
    unsigned int modifiers = 0;
    int event_type = 1;
    decode_modifiers(parts, modifiers, event_type);
    if (final == 'Z')
        modifiers |= 1u;
    if (kitty_output && parts.size() > 1 && parts[1].find(':') != std::string::npos)
        send_direct_key(key, event_type);
    else
        send_legacy_key(key, modifiers);
}

static bool consume_input_sequence()
{
    if (input_buffer.empty())
        return false;

    const unsigned char first = static_cast<unsigned char>(input_buffer[0]);
    if (first != 0x1b) {
        input_buffer.erase(0, 1);
        handle_legacy_byte(first);
        escape_sequence_since = 0;
        return true;
    }

    const uint32_t now_stamp = get_ticks_ms() + 1;
    if (!escape_sequence_since)
        escape_sequence_since = now_stamp;
    const bool escape_timed_out =
            now_stamp - escape_sequence_since >= LegacyEscapeTimeoutMs;

    if (input_buffer.size() == 1) {
        if (!escape_timed_out)
            return false;
        input_buffer.erase(0, 1);
        handle_legacy_byte(27);
        escape_sequence_since = 0;
        return true;
    }

    if (input_buffer[1] == '[') {
        size_t final_at = std::string::npos;
        for (size_t i = 2; i < input_buffer.size() && i < 256; ++i) {
            const unsigned char byte = static_cast<unsigned char>(input_buffer[i]);
            if (byte >= 0x40 && byte <= 0x7e) {
                final_at = i;
                break;
            }
        }
        if (final_at == std::string::npos) {
            if (input_buffer.size() <= 256 && !escape_timed_out)
                return false;
            input_buffer.erase(0, 2);
            handle_legacy_byte('[', 2u);
            escape_sequence_since = 0;
            return true;
        }
        const std::string parameters = input_buffer.substr(2, final_at - 2);
        const char final = input_buffer[final_at];
        input_buffer.erase(0, final_at + 1);
        escape_sequence_since = 0;
        handle_csi(parameters, final);
        return true;
    }

    if (input_buffer[1] == 'O') {
        if (input_buffer.size() < 3) {
            if (!escape_timed_out)
                return false;
            input_buffer.erase(0, 2);
            handle_legacy_byte('O', 2u);
            escape_sequence_since = 0;
            return true;
        }
        const char final = input_buffer[2];
        input_buffer.erase(0, 3);
        escape_sequence_since = 0;
        send_legacy_key(legacy_csi_key(final, 0), 0);
        return true;
    }

    const unsigned char alt_byte = static_cast<unsigned char>(input_buffer[1]);
    input_buffer.erase(0, 2);
    escape_sequence_since = 0;
    handle_legacy_byte(alt_byte, 2u);
    return true;
}

static void read_terminal_input()
{
    char buffer[65536];
    while (true) {
        const ssize_t count = read(STDIN_FILENO, buffer, sizeof(buffer));
        if (count > 0) {
            input_buffer.append(buffer, static_cast<size_t>(count));
            continue;
        }
        if (count < 0 && errno == EINTR)
            continue;
        break;
    }
    while (consume_input_sequence()) {}
}

static void note_frame(const size_t bytes)
{
    if (frame_statistics.enabled < 0) {
        const char *setting = getenv("DOSBOX_TERM_STATS");
        frame_statistics.enabled = setting && *setting && *setting != '0' ? 1 : 0;
    }
    if (!frame_statistics.enabled)
        return;

    const uint32_t now = get_ticks_ms();
    if (!frame_statistics.last_report)
        frame_statistics.last_report = now;
    ++frame_statistics.frames_seen;
    if (!bytes)
        ++frame_statistics.idle_frames;
    frame_statistics.total_bytes += bytes;

    const uint32_t elapsed = now - frame_statistics.last_report;
    if (elapsed < 5000)
        return;
    const double seconds = elapsed / 1000.0;
    const uint32_t active = frame_statistics.frames_seen -
                            frame_statistics.idle_frames;
    fprintf(stderr,
            "TERMINAL STATS: %.1f fps (%.1f active), %.1f KiB/s, %llu bytes/active-frame\n",
            frame_statistics.frames_seen / seconds,
            active / seconds,
            frame_statistics.total_bytes / seconds / 1024.0,
            active ? frame_statistics.total_bytes / active : 0ULL);
    frame_statistics.frames_seen = frame_statistics.idle_frames = 0;
    frame_statistics.total_bytes = 0;
    frame_statistics.last_report = now;
}

struct SgrState {
    int foreground = -1;
    int background = -1;
};

static void append_sgr(std::string &output,
                       SgrState &state,
                       const int foreground,
                       const int background)
{
    const bool foreground_changed = foreground >= 0 && state.foreground != foreground;
    const bool background_changed = background >= 0 && state.background != background;
    if (!foreground_changed && !background_changed)
        return;

    char sequence[96] = {};
    if (foreground_changed && background_changed) {
        snprintf(sequence, sizeof(sequence),
                 "\033[38;2;%d;%d;%d;48;2;%d;%d;%dm",
                 (foreground >> 16) & 0xff,
                 (foreground >> 8) & 0xff,
                 foreground & 0xff,
                 (background >> 16) & 0xff,
                 (background >> 8) & 0xff,
                 background & 0xff);
    } else if (foreground_changed) {
        snprintf(sequence, sizeof(sequence), "\033[38;2;%d;%d;%dm",
                 (foreground >> 16) & 0xff,
                 (foreground >> 8) & 0xff,
                 foreground & 0xff);
    } else {
        snprintf(sequence, sizeof(sequence), "\033[48;2;%d;%d;%dm",
                 (background >> 16) & 0xff,
                 (background >> 8) & 0xff,
                 background & 0xff);
    }
    output += sequence;
    if (foreground_changed)
        state.foreground = foreground;
    if (background_changed)
        state.background = background;
}

static void append_half_block(std::string &output,
                              SgrState &state,
                              const uint32_t top,
                              const uint32_t bottom)
{
    const int top_rgb = static_cast<int>(top & 0x00ffffffu);
    const int bottom_rgb = static_cast<int>(bottom & 0x00ffffffu);
    if (top_rgb == bottom_rgb) {
        append_sgr(output, state, -1, bottom_rgb);
        output += ' ';
    } else {
        append_sgr(output, state, top_rgb, bottom_rgb);
        output += "\xe2\x96\x80";
    }
}

static uint32_t read_pixel(const uint8_t *pixels,
                           const Bitu pitch,
                           const int x,
                           const int y)
{
    uint32_t pixel = 0;
    memcpy(&pixel, pixels + static_cast<size_t>(y) * pitch +
                         static_cast<size_t>(x) * sizeof(pixel),
           sizeof(pixel));
    return pixel;
}

static void present_ansi(const uint8_t *pixels,
                         const int width,
                         const int height,
                         const Bitu pitch)
{
    if (!pixels || width <= 0 || height <= 0)
        return;
    update_layout();

    const int cols = placement.cols;
    const int rows = placement.rows;
    const size_t cell_count = static_cast<size_t>(cols) * rows;
    if (ansi_previous.size() != cell_count * 2 ||
        ansi_previous_cols != cols || ansi_previous_rows != rows) {
        ansi_previous.assign(cell_count * 2, 0u);
        ansi_previous_cols = cols;
        ansi_previous_rows = rows;
        ansi_previous_valid = false;
    }

    std::vector<uint32_t> top(static_cast<size_t>(cols));
    std::vector<uint32_t> bottom(static_cast<size_t>(cols));
    std::vector<uint8_t> changed(static_cast<size_t>(cols));
    std::string output = {};
    output.reserve(cell_count * 8);
    SgrState sgr = {};

    constexpr int MergeGap = 4;
    for (int row = 0; row < rows; ++row) {
        bool row_changed = false;
        const int source_top = std::min(height - 1,
                                        (row * 2) * height / (rows * 2));
        const int source_bottom = std::min(height - 1,
                                           (row * 2 + 1) * height / (rows * 2));
        for (int col = 0; col < cols; ++col) {
            const int source_x = std::min(width - 1, col * width / cols);
            top[col] = read_pixel(pixels, pitch, source_x, source_top);
            bottom[col] = read_pixel(pixels, pitch, source_x, source_bottom);
            const size_t index = (static_cast<size_t>(row) * cols + col) * 2;
            changed[col] = !ansi_previous_valid ||
                           ansi_previous[index] != top[col] ||
                           ansi_previous[index + 1] != bottom[col];
            row_changed = row_changed || changed[col];
        }
        if (!row_changed)
            continue;

        for (int col = 0; col < cols;) {
            if (!changed[col]) {
                ++col;
                continue;
            }
            int span_end = col;
            int gap = 0;
            for (int scan = col + 1; scan < cols; ++scan) {
                if (changed[scan]) {
                    span_end = scan;
                    gap = 0;
                } else if (++gap >= MergeGap) {
                    break;
                }
            }

            char cursor[48] = {};
            snprintf(cursor, sizeof(cursor), "\033[%d;%dH",
                     placement.row + row + 1,
                     placement.col + col + 1);
            output += cursor;
            for (int x = col; x <= span_end; ++x) {
                append_half_block(output, sgr, top[x], bottom[x]);
                const size_t index = (static_cast<size_t>(row) * cols + x) * 2;
                ansi_previous[index] = top[x];
                ansi_previous[index + 1] = bottom[x];
            }
            col = span_end + 1;
        }
    }

    if (!output.empty())
        output += "\033[0m";
    ansi_previous_valid = write_all(output);
    note_frame(output.size());
}

static std::string base64_encode(const uint8_t *data, const size_t size)
{
    static const char alphabet[] =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string output = {};
    output.reserve((size + 2) / 3 * 4);
    for (size_t i = 0; i < size; i += 3) {
        const uint32_t a = data[i];
        const uint32_t b = i + 1 < size ? data[i + 1] : 0;
        const uint32_t c = i + 2 < size ? data[i + 2] : 0;
        const uint32_t value = (a << 16) | (b << 8) | c;
        output += alphabet[(value >> 18) & 63];
        output += alphabet[(value >> 12) & 63];
        output += i + 1 < size ? alphabet[(value >> 6) & 63] : '=';
        output += i + 2 < size ? alphabet[value & 63] : '=';
    }
    return output;
}

static size_t transmit_kitty_data(const uint8_t *data,
                                  const size_t size,
                                  const std::string &first_control,
                                  const std::string &continuation_control)
{
    if (!data || !size)
        return 0;

    const uint8_t *wire_data = data;
    size_t wire_size = size;
    bool compressed = false;

#if C_LIBZ
    std::vector<uint8_t> compressed_data = {};
    uLongf compressed_size = compressBound(static_cast<uLong>(size));
    compressed_data.resize(static_cast<size_t>(compressed_size));
    if (compress2(compressed_data.data(), &compressed_size,
                  data, static_cast<uLong>(size), Z_BEST_SPEED) == Z_OK) {
        compressed_data.resize(static_cast<size_t>(compressed_size));
        if (compressed_data.size() < size) {
            wire_data = compressed_data.data();
            wire_size = compressed_data.size();
            compressed = true;
        }
    }
#endif

    const std::string encoded = base64_encode(wire_data, wire_size);
    std::string output = {};
    output.reserve(encoded.size() + encoded.size() / KittyChunkSize * 96 + 256);
    const size_t chunks = (encoded.size() + KittyChunkSize - 1) / KittyChunkSize;
    for (size_t index = 0; index < chunks; ++index) {
        const bool more = index + 1 < chunks;
        std::string control = index == 0 ? first_control : continuation_control;
        if (index == 0 && compressed)
            control += ",o=z";
        if (!control.empty())
            control += ',';
        control += std::string("m=") + (more ? "1" : "0");
        append_kitty_apc(output,
                         control,
                         encoded.substr(index * KittyChunkSize, KittyChunkSize));
    }
    write_all(output);
    return output.size();
}

static void framebuffer_to_rgb(const uint8_t *pixels,
                               const int width,
                               const int height,
                               const Bitu pitch,
                               std::vector<uint8_t> &rgb)
{
    rgb.resize(static_cast<size_t>(width) * height * 3);
    for (int y = 0; y < height; ++y) {
        uint8_t *destination = rgb.data() + static_cast<size_t>(y) * width * 3;
        for (int x = 0; x < width; ++x) {
            const uint32_t pixel = read_pixel(pixels, pitch, x, y);
            *destination++ = static_cast<uint8_t>((pixel >> 16) & 0xff);
            *destination++ = static_cast<uint8_t>((pixel >> 8) & 0xff);
            *destination++ = static_cast<uint8_t>(pixel & 0xff);
        }
    }
}

static bool find_dirty_band(const std::vector<uint8_t> &previous,
                            const std::vector<uint8_t> &current,
                            const int width,
                            const int height,
                            int &first_row,
                            int &row_count)
{
    if (previous.size() != current.size()) {
        first_row = 0;
        row_count = height;
        return true;
    }
    if (previous == current)
        return false;

    const size_t stride = static_cast<size_t>(width) * 3;
    first_row = 0;
    while (first_row < height &&
           memcmp(previous.data() + static_cast<size_t>(first_row) * stride,
                  current.data() + static_cast<size_t>(first_row) * stride,
                  stride) == 0)
        ++first_row;

    int last_row = height - 1;
    while (last_row > first_row &&
           memcmp(previous.data() + static_cast<size_t>(last_row) * stride,
                  current.data() + static_cast<size_t>(last_row) * stride,
                  stride) == 0)
        --last_row;
    row_count = last_row - first_row + 1;
    return true;
}

static void present_kitty(const uint8_t *pixels,
                          const int width,
                          const int height,
                          const Bitu pitch)
{
    if (!pixels || width <= 0 || height <= 0)
        return;
    update_layout();

    framebuffer_to_rgb(pixels, width, height, pitch, kitty_current);
    int first_row = 0;
    int row_count = height;
    const bool dirty = find_dirty_band(kitty_previous, kitty_current,
                                       width, height,
                                       first_row, row_count);
    const uint32_t now = get_ticks_ms();
    const bool dimensions_changed = kitty_previous_width != width ||
                                    kitty_previous_height != height;
    const bool periodic_full = kitty_placed &&
                               now - kitty_last_full >= KittyFullRefreshMs;
    if (!dirty && !periodic_full && !dimensions_changed) {
        note_frame(0);
        return;
    }

    size_t bytes = 0;
    const bool full = !kitty_placed || dimensions_changed || periodic_full ||
                      row_count * 100 >= height * 65;
    if (full) {
        char cursor[48] = {};
        snprintf(cursor, sizeof(cursor), "\033[%d;%dH",
                 placement.row + 1, placement.col + 1);
        std::string cursor_sequence = cursor;
        write_all(cursor_sequence);
        bytes += cursor_sequence.size();

        char control[256] = {};
        snprintf(control, sizeof(control),
                 "a=T,i=%u,p=1,z=-1,t=d,f=24,s=%d,v=%d,c=%d,r=%d,q=2,C=1",
                 kitty_image_id, width, height, placement.cols, placement.rows);
        bytes += transmit_kitty_data(kitty_current.data(),
                                     kitty_current.size(), control, "");
        kitty_placed = true;
        kitty_last_full = now;
    } else {
        const size_t stride = static_cast<size_t>(width) * 3;
        const uint8_t *dirty_pixels = kitty_current.data() +
                                      static_cast<size_t>(first_row) * stride;
        char control[256] = {};
        snprintf(control, sizeof(control),
                 "a=f,i=%u,r=1,x=0,y=%d,t=d,f=24,s=%d,v=%d,X=1,q=2",
                 kitty_image_id, first_row, width, row_count);
        bytes += transmit_kitty_data(dirty_pixels,
                                     static_cast<size_t>(row_count) * stride,
                                     control,
                                     "a=f,q=2");
    }

    kitty_previous.swap(kitty_current);
    kitty_previous_width = width;
    kitty_previous_height = height;
    note_frame(bytes);
}

} // namespace

void OUTPUT_TERMINAL_Initialize()
{
    if (!atexit_registered) {
        atexit(terminal_atexit);
        atexit_registered = true;
    }
}

void OUTPUT_TERMINAL_Select()
{
    sdl.desktop.want_type = SCREEN_TERMINAL;
    render.aspectOffload = true;
    sdl.desktop.fullscreen = false;
}

void OUTPUT_KITTY_Select()
{
    sdl.desktop.want_type = SCREEN_KITTY;
    render.aspectOffload = true;
    sdl.desktop.fullscreen = false;
}

Bitu OUTPUT_TERMINAL_SetSize()
{
    if (sdl.desktop.fullscreen)
        GFX_ForceFullscreenExit();

    const bool requested_kitty = sdl.desktop.want_type == SCREEN_KITTY;
    if (terminal_active && requested_kitty != kitty_output)
        OUTPUT_TERMINAL_Shutdown();
    kitty_output = requested_kitty;

    if (!terminal_active)
        LOG_MSG("TERMINAL: requested rendersize=%ux%u",
                static_cast<unsigned int>(sdl.draw.width),
                static_cast<unsigned int>(sdl.draw.height));
    if (!enter_terminal()) {
        OUTPUT_TERMINAL_Shutdown();
        return 0;
    }

    if (sdl.draw.width == 0 || sdl.draw.height == 0 ||
        sdl.draw.width > std::numeric_limits<size_t>::max() /
                                 sdl.draw.height / sizeof(uint32_t)) {
        LOG_MSG("TERMINAL: invalid framebuffer size %ux%u",
                static_cast<unsigned int>(sdl.draw.width),
                static_cast<unsigned int>(sdl.draw.height));
        OUTPUT_TERMINAL_Shutdown();
        return 0;
    }

    const size_t required_size = static_cast<size_t>(sdl.draw.width) *
                                 sdl.draw.height * sizeof(uint32_t);
    if (required_size != sdl.terminal.framebuf_size) {
        void *resized = realloc(sdl.terminal.framebuf, required_size);
        if (!resized) {
            OUTPUT_TERMINAL_Shutdown();
            LOG_MSG("TERMINAL: unable to allocate %lu-byte framebuffer",
                    static_cast<unsigned long>(required_size));
            return 0;
        }
        sdl.terminal.framebuf = resized;
        sdl.terminal.framebuf_size = required_size;
        memset(sdl.terminal.framebuf, 0, required_size);
    }

    sdl.surface = nullptr;
    sdl.clip.x = 0;
    sdl.clip.y = 0;
    sdl.clip.w = sdl.draw.width;
    sdl.clip.h = sdl.draw.height;
    sdl.terminal.pitch = sdl.draw.width * sizeof(uint32_t);

#if C_XBRZ
    if (sdl_xbrz.enable)
        xBRZ_SetScaleParameters(sdl.draw.width, sdl.draw.height,
                                sdl.clip.w, sdl.clip.h);
#endif

    sdl.desktop.type = requested_kitty ? SCREEN_KITTY : SCREEN_TERMINAL;
    sdl.deferred_resize = false;
    sdl.must_redraw_all = true;
    reset_render_history();
    layout_dirty = true;

    sdl.window = GFX_SetSDLWindowMode(640, 200, sdl.desktop.type);
    if (!sdl.window) {
        OUTPUT_TERMINAL_Shutdown();
        E_Exit("Could not create hidden terminal-output window: %s", SDL_GetError());
    }
    SDL_HideWindow(sdl.window);
    sdl.surface = SDL_GetWindowSurface(sdl.window);

    return GFX_CAN_32 | GFX_SCALING;
}

bool OUTPUT_TERMINAL_StartUpdate(uint8_t *&pixels, Bitu &pitch)
{
#if C_XBRZ
    if (sdl_xbrz.enable && sdl_xbrz.scale_on) {
        sdl_xbrz.renderbuf.resize(sdl.draw.width * sdl.draw.height);
        pixels = sdl_xbrz.renderbuf.empty()
                         ? nullptr
                         : reinterpret_cast<uint8_t *>(sdl_xbrz.renderbuf.data());
        pitch = sdl.draw.width * sizeof(uint32_t);
    } else
#endif
    {
        pixels = static_cast<uint8_t *>(sdl.terminal.framebuf);
        pitch = sdl.terminal.pitch;
    }
    if (!pixels)
        return false;
    sdl.updating = true;
    return true;
}

void OUTPUT_TERMINAL_EndUpdate(const uint16_t *changed_lines)
{
#if C_XBRZ
    if (sdl_xbrz.enable && sdl_xbrz.scale_on) {
        const uint32_t source_width = sdl.draw.width;
        const uint32_t source_height = sdl.draw.height;
        if (source_width > 0 && source_height > 0 &&
            sdl_xbrz.renderbuf.size() ==
                    static_cast<size_t>(source_width) * source_height) {
            const unsigned int scaled_width =
                    source_width * static_cast<unsigned int>(sdl_xbrz.scale_factor);
            const unsigned int scaled_height =
                    source_height * static_cast<unsigned int>(sdl_xbrz.scale_factor);
            sdl_xbrz.pixbuf.resize(static_cast<size_t>(scaled_width) * scaled_height);
            xBRZ_Render(sdl_xbrz.renderbuf.data(), sdl_xbrz.pixbuf.data(),
                        changed_lines,
                        static_cast<int>(source_width),
                        static_cast<int>(source_height),
                        sdl_xbrz.scale_factor);
            xBRZ_PostScale(sdl_xbrz.pixbuf.data(),
                           static_cast<int>(scaled_width),
                           static_cast<int>(scaled_height),
                           static_cast<int>(scaled_width * sizeof(uint32_t)),
                           static_cast<uint32_t *>(sdl.terminal.framebuf),
                           sdl.clip.w,
                           sdl.clip.h,
                           sdl.terminal.pitch,
                           sdl_xbrz.postscale_bilinear,
                           sdl_xbrz.task_granularity);
        }
    }
#else
    (void)changed_lines;
#endif

    if (!menu.hidecycles)
        ++frames;
    if (kitty_output)
        present_kitty(static_cast<const uint8_t *>(sdl.terminal.framebuf),
                      sdl.clip.w, sdl.clip.h, sdl.terminal.pitch);
    else
        present_ansi(static_cast<const uint8_t *>(sdl.terminal.framebuf),
                     sdl.clip.w, sdl.clip.h, sdl.terminal.pitch);
}

void OUTPUT_TERMINAL_PollInput()
{
    if (!terminal_active)
        return;
    if (quit_requested) {
        quit_requested = 0;
        queue_quit_event();
    }
    const uint32_t now = get_ticks_ms();
    if (resize_requested || now - last_geometry_poll >= 500) {
        resize_requested = 0;
        refresh_terminal_geometry();
        last_geometry_poll = now;
    }
    update_layout();
    read_terminal_input();
    update_legacy_keys();
}

void OUTPUT_TERMINAL_Shutdown()
{
    release_all_keys();
    restore_terminal();
    restore_mouse_state();
    last_mouse_x = last_mouse_y = -1.0;
    input_buffer.clear();
    escape_sequence_since = 0;
    quit_event_queued = false;
    quit_requested = resize_requested = 0;
    kitty_image_id = 0;
    frame_statistics = {};
    last_geometry_poll = 0;

    reset_render_history();
    if (sdl.terminal.framebuf) {
        free(sdl.terminal.framebuf);
        sdl.terminal.framebuf = nullptr;
    }
    sdl.terminal.framebuf_size = 0;
    sdl.terminal.pitch = 0;
    if (sdl.window)
        SDL_ShowWindow(sdl.window);
}

#endif // C_TERMINAL
