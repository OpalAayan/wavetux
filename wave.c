// wave.c — Terminal wave visualizer (v2.0.0)
// High-DPI sub-cell rendering, 6 wave geometries, TrueColor palettes,
// interactive controls, timer/snapshot modes, and zero-leak cleanup.
//
// Copyright (c) 2026. MIT License.

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include <ctype.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

// ════════════════════════════════════════════════════════════════════
//  Constants
// ════════════════════════════════════════════════════════════════════

#define WAVE_VERSION "2.0.0"

#define WAVE_PI 3.14159265358979323846
#define WAVE_TWO_PI 6.28318530717958647692

#define DEFAULT_FPS 60
#define DEFAULT_NUM_WAVES 5
#define DEFAULT_SPEED 1.0
#define DEFAULT_PALETTE "rainbow"

#define MIN_FPS 1
#define MAX_FPS 240
#define MIN_WAVES 1
#define MAX_WAVES 100
#define MIN_SPEED 0.05
#define MAX_SPEED 20.0

#define MIN_TERM_ROWS 4
#define MIN_TERM_COLS 10
#define MAX_TERM_DIM 1024

#define MAX_GLYPH_BYTES 16
#define FRAME_BUF_PADDING 4096
#define CELL_SGR_HEADROOM 48
#define HUD_TOAST_SEC 2.2
#define STARFIELD_DENSITY 240

#define EXIT_OK 0
#define EXIT_ERR 1
#define EXIT_OOM 2

// ════════════════════════════════════════════════════════════════════
//  Types & Data Structures
// ════════════════════════════════════════════════════════════════════

typedef struct {
  uint8_t r;
  uint8_t g;
  uint8_t b;
} RGB;

typedef RGB (*palette_fn)(double t);

typedef struct {
  const char *name;
  const char *desc;
  palette_fn fn;
} Palette;

typedef enum {
  PAT_AUTO = 0,
  PAT_CLASSIC,
  PAT_HARMONIC,
  PAT_SILK,
  PAT_DNA,
  PAT_LISSAJOUS,
  PAT_AURORA,
  PAT_PULSE,
  PAT_COUNT
} PatternKind;

typedef enum {
  RENDER_BRAILLE = 0,
  RENDER_BLOCKS,
  RENDER_GLYPH,
  RENDER_COUNT
} RenderMode;

typedef struct {
  double speed_mult;
  int fps;
  int num_waves;
  int palette_idx;
  PatternKind pattern;
  RenderMode render_mode;
  bool render_explicit;
  const char *glyph; // NULL = use automatic glyphs
  int glyph_width;
  double duration_sec; // 0.0 = infinite
  bool start_frozen;
  bool snapshot;
  bool stars_enabled;
  bool hud_visible;
  bool force_256;
} WaveConfig;

typedef struct {
  uint8_t bits;
  float r;
  float g;
  float b;
  float weight;
  float max_bright;
} BrailleCell;

typedef struct {
  float r;
  float g;
  float b;
  float weight;
  float max_bright;
  bool lit;
} BlockSubpixel;

typedef struct {
  BlockSubpixel top;
  BlockSubpixel bot;
} BlockCell;

typedef struct {
  int wave_idx; // -1 if empty
  RGB color;
  float depth;
} GlyphCell;

typedef struct {
  int row;
  int col;
  double phase;
  double speed;
  bool bright_glyph;
} Star;

typedef struct {
  bool alt_screen_active;
  bool cursor_hidden;
  bool raw_mode_active;
  bool stdin_is_tty;
  bool stdout_is_tty;
  struct termios orig_termios;
} TermState;

typedef struct {
  int rows;
  int cols;
  size_t cells;
  BrailleCell *braille;
  BlockCell *blocks;
  GlyphCell *glyphs;
  char *frame_buf;
  size_t frame_cap;
  Star *stars;
  size_t star_count;
  uint32_t star_rng;
} Canvas;

typedef struct {
  WaveConfig cfg;
  TermState term;
  Canvas canvas;
  bool use_truecolor;
  bool paused;
  double sim_time;
  double elapsed_wall;
  double toast_until;
  char toast_msg[128];
} AppState;

typedef struct {
  size_t pos;
  size_t cap;
  char *data;
  bool use_truecolor;
  bool fg_set;
  bool bg_set;
  RGB cur_fg;
  RGB cur_bg;
  int cur_fg_256;
  int cur_bg_256;
} FrameWriter;

// ════════════════════════════════════════════════════════════════════
//  Globals (async-signal-safe flags + OOM cleanup hook)
// ════════════════════════════════════════════════════════════════════

static volatile sig_atomic_t g_resized = 1;
static volatile sig_atomic_t g_quit = 0;
static volatile sig_atomic_t g_suspended = 0;

static AppState *g_active_app = NULL;

static void term_leave(TermState *term);
static void app_destroy(AppState *app);

// ════════════════════════════════════════════════════════════════════
//  Safe arithmetic, memory, and I/O helpers
// ════════════════════════════════════════════════════════════════════

static bool safe_mul_size(size_t a, size_t b, size_t *out) {
  if (a != 0 && b > SIZE_MAX / a)
    return false;
  *out = a * b;
  return true;
}

static bool safe_add_size(size_t a, size_t b, size_t *out) {
  if (a > SIZE_MAX - b)
    return false;
  *out = a + b;
  return true;
}

__attribute__((format(printf, 1, 2))) static void die(const char *fmt, ...) {
  if (g_active_app) {
    term_leave(&g_active_app->term);
    app_destroy(g_active_app);
    g_active_app = NULL;
  }
  va_list ap;
  va_start(ap, fmt);
  fprintf(stderr, "\033[1;31merror:\033[0m ");
  vfprintf(stderr, fmt, ap);
  fputc('\n', stderr);
  va_end(ap);
  exit(EXIT_ERR);
}

static void die_oom(const char *context) {
  if (g_active_app) {
    term_leave(&g_active_app->term);
    app_destroy(g_active_app);
    g_active_app = NULL;
  }
  fprintf(stderr, "\033[1;31mfatal:\033[0m out of memory (%s)\n", context);
  exit(EXIT_OOM);
}

static void *xcalloc(size_t count, size_t size) {
  void *p = calloc(count == 0 ? 1 : count, size == 0 ? 1 : size);
  if (!p)
    die_oom("calloc");
  return p;
}

static void *xrealloc(void *ptr, size_t size) {
  void *p = realloc(ptr, size == 0 ? 1 : size);
  if (!p)
    die_oom("realloc");
  return p;
}

static void write_all(int fd, const char *buf, size_t len) {
  size_t written = 0;
  while (written < len) {
    ssize_t n = write(fd, buf + written, len - written);
    if (n > 0) {
      written += (size_t)n;
    } else if (n < 0 && errno == EINTR) {
      if (g_quit)
        break;
      continue;
    } else {
      break;
    }
  }
}

#ifndef WAVE_TEST
static double mono_now_sec(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

// ════════════════════════════════════════════════════════════════════
//  Signal handlers (async-signal-safe ONLY)
// ════════════════════════════════════════════════════════════════════

static void handle_sigwinch(int sig) {
  (void)sig;
  g_resized = 1;
}

static void handle_sigint(int sig) {
  (void)sig;
  g_quit = 1;
}

static void handle_sigtstp(int sig) {
  (void)sig;
  g_suspended = 1;
}

static void install_signal_handlers(void) {
  struct sigaction sa_winch;
  memset(&sa_winch, 0, sizeof(sa_winch));
  sa_winch.sa_handler = handle_sigwinch;
  sa_winch.sa_flags = 0; // wake poll() immediately on resize
  sigemptyset(&sa_winch.sa_mask);
  sigaction(SIGWINCH, &sa_winch, NULL);

  struct sigaction sa_int;
  memset(&sa_int, 0, sizeof(sa_int));
  sa_int.sa_handler = handle_sigint;
  sigemptyset(&sa_int.sa_mask);
  sigaction(SIGINT, &sa_int, NULL);
  sigaction(SIGTERM, &sa_int, NULL);

  struct sigaction sa_tstp;
  memset(&sa_tstp, 0, sizeof(sa_tstp));
  sa_tstp.sa_handler = handle_sigtstp;
  sigemptyset(&sa_tstp.sa_mask);
  sigaction(SIGTSTP, &sa_tstp, NULL);

  struct sigaction sa_pipe;
  memset(&sa_pipe, 0, sizeof(sa_pipe));
  sa_pipe.sa_handler = SIG_IGN;
  sigemptyset(&sa_pipe.sa_mask);
  sigaction(SIGPIPE, &sa_pipe, NULL);
}

// ════════════════════════════════════════════════════════════════════
//  Terminal lifecycle
// ════════════════════════════════════════════════════════════════════

static void term_enter(TermState *term, bool use_alt_screen) {
  term->stdin_is_tty = isatty(STDIN_FILENO) != 0;
  term->stdout_is_tty = isatty(STDOUT_FILENO) != 0;

  if (use_alt_screen && term->stdin_is_tty && !term->raw_mode_active) {
    if (tcgetattr(STDIN_FILENO, &term->orig_termios) == 0) {
      struct termios raw = term->orig_termios;
      // Keep ISIG enabled so Ctrl+C / Ctrl+Z still signal cleanly,
      // and keep c_oflag (ONLCR) untouched.
      raw.c_lflag &= (tcflag_t) ~(ICANON | ECHO);
#ifdef ECHOCTL
      raw.c_lflag &= (tcflag_t) ~(ECHOCTL);
#endif
      raw.c_cc[VMIN] = 0;
      raw.c_cc[VTIME] = 0;
      if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0) {
        term->raw_mode_active = true;
      }
    }
  }

  if (use_alt_screen && !term->alt_screen_active) {
    const char enter_seq[] = "\033[?1049h\033[?25l\033[?7l\033[2J\033[H";
    write_all(STDOUT_FILENO, enter_seq, sizeof(enter_seq) - 1);
    term->alt_screen_active = true;
    term->cursor_hidden = true;
  }
}
#endif // WAVE_TEST

static void term_leave(TermState *term) {
  if (term->raw_mode_active) {
    (void)tcsetattr(STDIN_FILENO, TCSANOW, &term->orig_termios);
    term->raw_mode_active = false;
  }
  if (term->alt_screen_active) {
    const char leave_seq[] = "\033[?2026l\033[0m\033[?7h\033[?25h\033[?1049l";
    write_all(STDOUT_FILENO, leave_seq, sizeof(leave_seq) - 1);
    term->alt_screen_active = false;
    term->cursor_hidden = false;
  } else if (term->cursor_hidden) {
    const char restore_seq[] = "\033[?2026l\033[0m\033[?7h\033[?25h\n";
    write_all(STDOUT_FILENO, restore_seq, sizeof(restore_seq) - 1);
    term->cursor_hidden = false;
  }
}

#ifndef WAVE_TEST
static void term_size(int *rows, int *cols) {
  struct winsize w;
  int r = 24;
  int c = 80;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0 && w.ws_row > 0 &&
      w.ws_col > 0) {
    r = w.ws_row;
    c = w.ws_col;
  } else {
    const char *env_lines = getenv("LINES");
    const char *env_cols = getenv("COLUMNS");
    if (env_lines) {
      long v = strtol(env_lines, NULL, 10);
      if (v > 0 && v <= MAX_TERM_DIM)
        r = (int)v;
    }
    if (env_cols) {
      long v = strtol(env_cols, NULL, 10);
      if (v > 0 && v <= MAX_TERM_DIM)
        c = (int)v;
    }
  }
  if (r < MIN_TERM_ROWS)
    r = MIN_TERM_ROWS;
  if (r > MAX_TERM_DIM)
    r = MAX_TERM_DIM;
  if (c < MIN_TERM_COLS)
    c = MIN_TERM_COLS;
  if (c > MAX_TERM_DIM)
    c = MAX_TERM_DIM;
  *rows = r;
  *cols = c;
}
#endif // WAVE_TEST

// ════════════════════════════════════════════════════════════════════
//  UTF-8 & Glyph Validation
// ════════════════════════════════════════════════════════════════════

static bool is_wide_codepoint(uint32_t cp) {
  if (cp >= 0x1100 && cp <= 0x115F)
    return true;
  if (cp >= 0x2E80 && cp <= 0x9FFF)
    return true;
  if (cp >= 0xAC00 && cp <= 0xD7A3)
    return true;
  if (cp >= 0xF900 && cp <= 0xFAFF)
    return true;
  if (cp >= 0xFE10 && cp <= 0xFE6F)
    return true;
  if (cp >= 0xFF00 && cp <= 0xFF60)
    return true;
  if (cp >= 0x1F300 && cp <= 0x1FAFF)
    return true;
  return false;
}

/// Bounds-checked UTF-8 display width (returns 0 on NULL/empty; never reads
/// past NUL terminator).
static int utf8_display_width(const char *s) {
  if (!s)
    return 0;
  int w = 0;
  const unsigned char *p = (const unsigned char *)s;
  while (*p) {
    if (*p < 0x80) {
      if (*p >= 0x20 && *p != 0x7F)
        w += 1;
      p += 1;
    } else if ((*p & 0xE0) == 0xC0) {
      if ((p[1] & 0xC0) != 0x80) {
        p += 1;
        w += 1;
        continue;
      }
      uint32_t cp = ((uint32_t)(p[0] & 0x1F) << 6) | (uint32_t)(p[1] & 0x3F);
      w += is_wide_codepoint(cp) ? 2 : 1;
      p += 2;
    } else if ((*p & 0xF0) == 0xE0) {
      if ((p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80) {
        p += 1;
        w += 1;
        continue;
      }
      uint32_t cp = ((uint32_t)(p[0] & 0x0F) << 12) |
                    ((uint32_t)(p[1] & 0x3F) << 6) | (uint32_t)(p[2] & 0x3F);
      w += is_wide_codepoint(cp) ? 2 : 1;
      p += 3;
    } else if ((*p & 0xF8) == 0xF0) {
      if ((p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80 ||
          (p[3] & 0xC0) != 0x80) {
        p += 1;
        w += 1;
        continue;
      }
      uint32_t cp = ((uint32_t)(p[0] & 0x07) << 18) |
                    ((uint32_t)(p[1] & 0x3F) << 12) |
                    ((uint32_t)(p[2] & 0x3F) << 6) | (uint32_t)(p[3] & 0x3F);
      w += is_wide_codepoint(cp) ? 2 : 1;
      p += 4;
    } else {
      // Stray continuation or invalid byte
      p += 1;
      w += 1;
    }
  }
  return w;
}

/// Validate a custom glyph string. Returns display width (1 or 2), or -1 if
/// invalid.
static int validate_glyph(const char *s) {
  if (!s || s[0] == '\0')
    return -1;
  size_t len = strlen(s);
  if (len > MAX_GLYPH_BYTES)
    return -1;
  for (size_t i = 0; i < len; i++) {
    unsigned char ch = (unsigned char)s[i];
    if (ch < 0x20 || ch == 0x7F)
      return -1;
  }
  int w = utf8_display_width(s);
  if (w < 1 || w > 2)
    return -1;
  return w;
}

// ════════════════════════════════════════════════════════════════════
//  Safe Number Parsing
// ════════════════════════════════════════════════════════════════════

static bool parse_double(const char *str, double *out) {
  if (!str || str[0] == '\0' || isspace((unsigned char)str[0]))
    return false;
  char *end = NULL;
  errno = 0;
  double val = strtod(str, &end);
  if (errno != 0 || end == str || *end != '\0' || !isfinite(val))
    return false;
  *out = val;
  return true;
}

static bool parse_long(const char *str, long *out) {
  if (!str || str[0] == '\0' || isspace((unsigned char)str[0]))
    return false;
  char *end = NULL;
  errno = 0;
  long val = strtol(str, &end, 10);
  if (errno != 0 || end == str || *end != '\0')
    return false;
  *out = val;
  return true;
}

// ════════════════════════════════════════════════════════════════════
//  Color Palettes (24-bit TrueColor + 256-color fallback)
// ════════════════════════════════════════════════════════════════════

static inline uint8_t clamp_u8(double v) {
  if (v <= 0.0)
    return 0;
  if (v >= 255.0)
    return 255;
  return (uint8_t)llround(v);
}

static inline RGB make_rgb(double r, double g, double b) {
  RGB c = {clamp_u8(r), clamp_u8(g), clamp_u8(b)};
  return c;
}

static inline RGB scale_rgb(RGB c, float brightness) {
  if (brightness <= 0.0f)
    return make_rgb(0, 0, 0);
  return make_rgb((double)c.r * brightness, (double)c.g * brightness,
                  (double)c.b * brightness);
}

static RGB pal_rainbow(double t) {
  double r = 135.0 + 120.0 * sin(WAVE_TWO_PI * t + 0.0);
  double g = 135.0 + 120.0 * sin(WAVE_TWO_PI * t + 2.0943951);
  double b = 135.0 + 120.0 * sin(WAVE_TWO_PI * t + 4.1887902);
  return make_rgb(r, g, b);
}

static RGB pal_dracula(double t) {
  double r = 165.0 + 85.0 * sin(WAVE_TWO_PI * t + 0.4);
  double g = 105.0 + 95.0 * sin(WAVE_TWO_PI * t + 3.4);
  double b = 205.0 + 50.0 * sin(WAVE_TWO_PI * t + 1.3);
  return make_rgb(r, g, b);
}

static RGB pal_ocean(double t) {
  double r = 38.0 + 48.0 * sin(WAVE_TWO_PI * t + 4.1);
  double g = 148.0 + 92.0 * sin(WAVE_TWO_PI * t + 0.9);
  double b = 205.0 + 50.0 * sin(WAVE_TWO_PI * t + 0.1);
  return make_rgb(r, g, b);
}

static RGB pal_fire(double t) {
  double r = 215.0 + 40.0 * sin(WAVE_TWO_PI * t + 0.0);
  double g = 115.0 + 105.0 * sin(WAVE_TWO_PI * t + 0.85);
  double b = 32.0 + 38.0 * sin(WAVE_TWO_PI * t + 1.7);
  return make_rgb(r, g, b);
}

static RGB pal_pastel(double t) {
  double r = 195.0 + 55.0 * sin(WAVE_TWO_PI * t + 0.0);
  double g = 185.0 + 55.0 * sin(WAVE_TWO_PI * t + 2.0943951);
  double b = 200.0 + 52.0 * sin(WAVE_TWO_PI * t + 4.1887902);
  return make_rgb(r, g, b);
}

static RGB pal_neon(double t) {
  double r = 138.0 + 117.0 * sin(WAVE_TWO_PI * t + 0.2);
  double g = 120.0 + 130.0 * sin(WAVE_TWO_PI * t + 2.55);
  double b = 155.0 + 100.0 * sin(WAVE_TWO_PI * t + 4.65);
  return make_rgb(r, g, b);
}

static RGB pal_aurora(double t) {
  double r = 68.0 + 78.0 * sin(WAVE_TWO_PI * t + 3.8);
  double g = 185.0 + 68.0 * sin(WAVE_TWO_PI * t + 0.1);
  double b = 155.0 + 85.0 * sin(WAVE_TWO_PI * t + 1.9);
  return make_rgb(r, g, b);
}

static RGB pal_matrix(double t) {
  // Rich emerald (0, 65, 22) to bright phosphor (95, 255, 130) — never black.
  double s = 0.5 + 0.5 * sin(WAVE_TWO_PI * t);
  double r = 10.0 + 85.0 * pow(s, 2.0);
  double g = 75.0 + 180.0 * s;
  double b = 24.0 + 105.0 * pow(s, 1.5);
  return make_rgb(r, g, b);
}

static RGB pal_catppuccin(double t) {
  double r = 182.0 + 65.0 * sin(WAVE_TWO_PI * t + 0.6);
  double g = 165.0 + 65.0 * sin(WAVE_TWO_PI * t + 2.4);
  double b = 212.0 + 42.0 * sin(WAVE_TWO_PI * t + 4.3);
  return make_rgb(r, g, b);
}

static RGB pal_synthwave(double t) {
  double r = 168.0 + 87.0 * sin(WAVE_TWO_PI * t + 0.1);
  double g = 88.0 + 95.0 * sin(WAVE_TWO_PI * t + 2.9);
  double b = 195.0 + 60.0 * sin(WAVE_TWO_PI * t + 4.5);
  return make_rgb(r, g, b);
}

static RGB pal_sunset(double t) {
  double r = 215.0 + 40.0 * sin(WAVE_TWO_PI * t + 0.2);
  double g = 122.0 + 88.0 * sin(WAVE_TWO_PI * t + 1.15);
  double b = 115.0 + 85.0 * sin(WAVE_TWO_PI * t + 3.6);
  return make_rgb(r, g, b);
}

static RGB pal_ice(double t) {
  double s = 0.5 + 0.5 * sin(WAVE_TWO_PI * t);
  double r = 90.0 + 135.0 * s;
  double g = 175.0 + 75.0 * (0.5 + 0.5 * sin(WAVE_TWO_PI * t + 0.6));
  double b = 225.0 + 30.0 * (0.5 + 0.5 * sin(WAVE_TWO_PI * t + 1.1));
  return make_rgb(r, g, b);
}

static const Palette palettes[] = {
    {"rainbow", "Full spectrum cycling", pal_rainbow},
    {"dracula", "Violet-pink dark theme", pal_dracula},
    {"ocean", "Deep aquatic cyan-blue", pal_ocean},
    {"fire", "Molten amber-crimson", pal_fire},
    {"pastel", "Soft luminous tones", pal_pastel},
    {"neon", "Electric high-contrast", pal_neon},
    {"aurora", "Emerald-violet northern lights", pal_aurora},
    {"matrix", "Phosphor emerald green", pal_matrix},
    {"catppuccin", "Mocha pastel accents", pal_catppuccin},
    {"synthwave", "Retro magenta-ultraviolet-cyan", pal_synthwave},
    {"sunset", "Coral, rose & warm gold", pal_sunset},
    {"ice", "Glacier cyan & crystalline blue", pal_ice},
};
static const int NUM_PALETTES = (int)(sizeof(palettes) / sizeof(palettes[0]));

static int find_palette_idx(const char *name) {
  if (!name)
    return -1;
  for (int i = 0; i < NUM_PALETTES; i++) {
    if (strcasecmp(palettes[i].name, name) == 0)
      return i;
  }
  return -1;
}

static int rgb_to_256(RGB c) {
  int max_c = c.r > c.g ? (c.r > c.b ? c.r : c.b) : (c.g > c.b ? c.g : c.b);
  int min_c = c.r < c.g ? (c.r < c.b ? c.r : c.b) : (c.g < c.b ? c.g : c.b);
  if (max_c - min_c <= 10) {
    int avg = ((int)c.r + (int)c.g + (int)c.b) / 3;
    if (avg < 8)
      return 16;
    if (avg > 246)
      return 231;
    int gidx = (avg - 8) * 24 / 238;
    if (gidx < 0)
      gidx = 0;
    if (gidx > 23)
      gidx = 23;
    return 232 + gidx;
  }
  int r6 = ((int)c.r * 5 + 127) / 255;
  int g6 = ((int)c.g * 5 + 127) / 255;
  int b6 = ((int)c.b * 5 + 127) / 255;
  return 16 + 36 * r6 + 6 * g6 + b6;
}

static bool detect_truecolor(bool force_256) {
  if (force_256)
    return false;
  const char *term_env = getenv("TERM");
  if (term_env &&
      (strcmp(term_env, "dumb") == 0 || strcmp(term_env, "linux") == 0))
    return false;
  return true;
}

// ════════════════════════════════════════════════════════════════════
//  Pattern & Render Mode Names
// ════════════════════════════════════════════════════════════════════

static const char *pattern_names[PAT_COUNT] = {
    "auto", "classic", "harmonic", "silk", "dna", "lissajous", "aurora", "pulse",
};

static const char *render_names[RENDER_COUNT] = {
    "braille",
    "blocks",
    "glyph",
};

static int find_pattern_idx(const char *name) {
  if (!name)
    return -1;
  for (int i = 0; i < PAT_COUNT; i++) {
    if (strcasecmp(pattern_names[i], name) == 0)
      return i;
  }
  if (strcasecmp(name, "old-dna") == 0 || strcasecmp(name, "old") == 0 ||
      strcasecmp(name, "retro") == 0 || strcasecmp(name, "v1") == 0)
    return PAT_CLASSIC;
  return -1;
}

static RenderMode effective_render_mode(const WaveConfig *cfg) {
  if (cfg->render_explicit)
    return cfg->render_mode;
  if (cfg->pattern == PAT_CLASSIC)
    return RENDER_GLYPH;
  return cfg->render_mode;
}

static int find_render_idx(const char *name) {
  if (!name)
    return -1;
  for (int i = 0; i < RENDER_COUNT; i++) {
    if (strcasecmp(render_names[i], name) == 0)
      return i;
  }
  return -1;
}

static PatternKind resolve_pattern(PatternKind requested, int num_waves) {
  if (requested != PAT_AUTO)
    return requested;
  return (num_waves >= 9) ? PAT_SILK : PAT_HARMONIC;
}

// ════════════════════════════════════════════════════════════════════
//  Canvas Allocation & Starfield
// ════════════════════════════════════════════════════════════════════

static const char *classic_glyphs[] = {"█", "▓", "░", "●", "◆",
                                         "╳", "◈", "▪", "⬡", "✦"};
static const int NUM_CLASSIC_GLYPHS = 10;

static const char *default_glyphs_small[] = {"█", "▓", "▒", "●", "◆",
                                             "◈", "▪", "✦", "◦", "·"};
static const int NUM_DEFAULT_GLYPHS_SMALL = 10;

static const char *default_glyphs_dense[] = {"·", "░", "▒", "▓", "█"};
static const int NUM_DEFAULT_GLYPHS_DENSE = 5;

static uint32_t xorshift32(uint32_t *state) {
  uint32_t x = *state;
  if (x == 0)
    x = 0x6D2B79F5u;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  *state = x;
  return x;
}

static void canvas_init_stars(Canvas *cv) {
  free(cv->stars);
  cv->stars = NULL;
  cv->star_count = 0;

  if (cv->cells == 0)
    return;

  size_t target = cv->cells / STARFIELD_DENSITY;
  if (target < 4)
    target = 4;
  if (target > 160)
    target = 160;

  cv->stars = xcalloc(target, sizeof(Star));
  cv->star_count = target;
  cv->star_rng = 0x9E3779B9u ^ (uint32_t)(cv->rows * 131 + cv->cols);

  for (size_t i = 0; i < target; i++) {
    uint32_t r1 = xorshift32(&cv->star_rng);
    uint32_t r2 = xorshift32(&cv->star_rng);
    uint32_t r3 = xorshift32(&cv->star_rng);
    cv->stars[i].row = (int)(r1 % (uint32_t)cv->rows);
    cv->stars[i].col = (int)(r2 % (uint32_t)cv->cols);
    cv->stars[i].phase = (double)(r3 & 0xFFFFu) / 65535.0 * WAVE_TWO_PI;
    cv->stars[i].speed = 0.8 + ((double)((r3 >> 16) & 0xFFu) / 255.0) * 1.8;
    cv->stars[i].bright_glyph = ((r1 >> 20) & 7u) == 0;
  }
}

static void canvas_resize(Canvas *cv, int rows, int cols,
                          size_t max_glyph_bytes) {
  size_t cells = 0;
  if (!safe_mul_size((size_t)rows, (size_t)cols, &cells))
    die_oom("canvas cells overflow");

  size_t braille_bytes = 0, block_bytes = 0, glyph_bytes = 0;
  if (!safe_mul_size(cells, sizeof(BrailleCell), &braille_bytes) ||
      !safe_mul_size(cells, sizeof(BlockCell), &block_bytes) ||
      !safe_mul_size(cells, sizeof(GlyphCell), &glyph_bytes)) {
    die_oom("canvas buffer overflow");
  }

  size_t per_cell_frame = CELL_SGR_HEADROOM + max_glyph_bytes;
  size_t frame_cap = 0;
  if (!safe_mul_size(cells, per_cell_frame, &frame_cap) ||
      !safe_add_size(frame_cap, FRAME_BUF_PADDING, &frame_cap)) {
    die_oom("frame buffer overflow");
  }

  cv->braille = xrealloc(cv->braille, braille_bytes);
  cv->blocks = xrealloc(cv->blocks, block_bytes);
  cv->glyphs = xrealloc(cv->glyphs, glyph_bytes);
  cv->frame_buf = xrealloc(cv->frame_buf, frame_cap);

  cv->rows = rows;
  cv->cols = cols;
  cv->cells = cells;
  cv->frame_cap = frame_cap;

  canvas_init_stars(cv);
}

static void canvas_clear(Canvas *cv, RenderMode mode) {
  if (cv->cells == 0)
    return;
  if (mode == RENDER_BRAILLE) {
    memset(cv->braille, 0, cv->cells * sizeof(BrailleCell));
  } else if (mode == RENDER_BLOCKS) {
    memset(cv->blocks, 0, cv->cells * sizeof(BlockCell));
  } else {
    for (size_t i = 0; i < cv->cells; i++) {
      cv->glyphs[i].wave_idx = -1;
      cv->glyphs[i].depth = -1.0f;
    }
  }
}

static void canvas_destroy(Canvas *cv) {
  free(cv->braille);
  free(cv->blocks);
  free(cv->glyphs);
  free(cv->frame_buf);
  free(cv->stars);
  memset(cv, 0, sizeof(*cv));
}

static void app_destroy(AppState *app) {
  canvas_destroy(&app->canvas);
  memset(app, 0, sizeof(*app));
}

// ════════════════════════════════════════════════════════════════════
//  Sub-cell & Glyph Plotting + Bresenham Rasterizer
// ════════════════════════════════════════════════════════════════════

static void plot_braille_subpixel(Canvas *cv, int px, int py, RGB c,
                                  float brightness) {
  int virt_w = cv->cols * 2;
  int virt_h = cv->rows * 4;
  if (px < 0 || px >= virt_w || py < 0 || py >= virt_h)
    return;

  static const uint8_t dot_mask[2][4] = {
      {0x01, 0x02, 0x04, 0x40},
      {0x08, 0x10, 0x20, 0x80},
  };

  int cell_x = px >> 1;
  int cell_y = py >> 2;
  int sub_x = px & 1;
  int sub_y = py & 3;

  BrailleCell *cell = &cv->braille[(size_t)cell_y * (size_t)cv->cols +
                                   (size_t)cell_x];
  cell->bits |= dot_mask[sub_x][sub_y];

  float w = brightness > 0.05f ? brightness : 0.05f;
  cell->r += (float)c.r * w;
  cell->g += (float)c.g * w;
  cell->b += (float)c.b * w;
  cell->weight += w;
  if (brightness > cell->max_bright)
    cell->max_bright = brightness;
}

static void plot_block_subpixel(Canvas *cv, int px, int py, RGB c,
                                float brightness) {
  int virt_w = cv->cols;
  int virt_h = cv->rows * 2;
  if (px < 0 || px >= virt_w || py < 0 || py >= virt_h)
    return;

  int cell_x = px;
  int cell_y = py >> 1;
  int sub_y = py & 1;

  BlockCell *cell =
      &cv->blocks[(size_t)cell_y * (size_t)cv->cols + (size_t)cell_x];
  BlockSubpixel *sp = (sub_y == 0) ? &cell->top : &cell->bot;
  sp->lit = true;

  float w = brightness > 0.05f ? brightness : 0.05f;
  sp->r += (float)c.r * w;
  sp->g += (float)c.g * w;
  sp->b += (float)c.b * w;
  sp->weight += w;
  if (brightness > sp->max_bright)
    sp->max_bright = brightness;
}

static void plot_glyph_cell(Canvas *cv, int px, int py, int wave_idx, RGB c,
                            float depth) {
  if (px < 0 || px >= cv->cols || py < 0 || py >= cv->rows)
    return;
  GlyphCell *cell =
      &cv->glyphs[(size_t)py * (size_t)cv->cols + (size_t)px];
  if (cell->wave_idx < 0 || depth >= cell->depth) {
    cell->wave_idx = wave_idx;
    cell->color = c;
    cell->depth = depth;
  }
}

static void plot_point(Canvas *cv, RenderMode mode, int px, int py,
                       int wave_idx, RGB c, float depth) {
  if (mode == RENDER_BRAILLE) {
    plot_braille_subpixel(cv, px, py, c, depth);
  } else if (mode == RENDER_BLOCKS) {
    plot_block_subpixel(cv, px, py, c, depth);
  } else {
    plot_glyph_cell(cv, px, py, wave_idx, c, depth);
  }
}

static void canvas_draw_line(Canvas *cv, RenderMode mode, int px0, int py0,
                             int px1, int py1, int wave_idx, RGB c,
                             float depth) {
  int dx = px1 > px0 ? (px1 - px0) : (px0 - px1);
  int dy = py1 > py0 ? (py1 - py0) : (py0 - py1);
  int sx = px0 < px1 ? 1 : -1;
  int sy = py0 < py1 ? 1 : -1;
  int err = dx - dy;

  for (;;) {
    plot_point(cv, mode, px0, py0, wave_idx, c, depth);
    if (px0 == px1 && py0 == py1)
      break;
    int e2 = 2 * err;
    if (e2 > -dy) {
      err -= dy;
      px0 += sx;
    }
    if (e2 < dx) {
      err += dx;
      py0 += sy;
    }
  }
}

static inline int norm_to_py(double v, int virt_h) {
  double center_y = (double)(virt_h - 1) * 0.5;
  double half_y = (double)(virt_h - 1) * 0.44;
  return (int)llround(center_y - v * half_y);
}

static inline double wrap01(double v) {
  double r = fmod(v, 1.0);
  return r < 0.0 ? r + 1.0 : r;
}

// ════════════════════════════════════════════════════════════════════
//  6 Wave Geometries
// ════════════════════════════════════════════════════════════════════

static void virtual_dims(const Canvas *cv, RenderMode mode, int *virt_w,
                         int *virt_h) {
  if (mode == RENDER_BRAILLE) {
    *virt_w = cv->cols * 2;
    *virt_h = cv->rows * 4;
  } else if (mode == RENDER_BLOCKS) {
    *virt_w = cv->cols;
    *virt_h = cv->rows * 2;
  } else {
    *virt_w = cv->cols;
    *virt_h = cv->rows;
  }
}

static void render_pattern_harmonic(Canvas *cv, RenderMode mode,
                                    palette_fn colorize, int n, double t) {
  int vw = 0, vh = 0;
  virtual_dims(cv, mode, &vw, &vh);
  double denom_x = (double)(vw > 1 ? vw - 1 : 1);

  for (int i = 0; i < n; i++) {
    double s = (n > 1) ? (double)i / (double)(n - 1) : 0.0;
    double freq = 0.0, amp = 0.0, spd = 0.0, phase = 0.0;
    float depth = 1.0f;

    if (n <= 10) {
      freq = 1.5 + 2.2 * s;
      amp = 0.84 - 0.40 * s;
      spd = 1.15 + 1.35 * s;
      phase = i * 0.62;
      depth = (float)(1.0 - 0.42 * s);
    } else {
      // Organize large wave counts into 3 braided harmonic choirs
      int band = i % 3;
      int band_count = (n + 2) / 3;
      double k = (band_count > 1) ? (double)(i / 3) / (double)(band_count - 1)
                                  : 0.0;
      freq = 1.35 + band * 0.85 + 0.25 * k;
      amp = 0.78 - 0.14 * band - 0.18 * k;
      spd = 0.95 + band * 0.45 + 0.30 * k;
      phase = band * 2.1 + k * 1.8;
      depth = (float)(0.38 + 0.62 * (1.0 - k));
    }

    int prev_px = 0, prev_py = 0;
    for (int px = 0; px < vw; px++) {
      double u = (double)px / denom_x;
      double v =
          amp * (0.86 * sin(WAVE_TWO_PI * freq * u - t * spd + phase) +
                 0.14 * sin(WAVE_TWO_PI * (freq * 2.0) * u + t * spd * 0.55));
      int py = norm_to_py(v, vh);
      double ct = wrap01(u * 0.75 + t * 0.06 + s * 0.45);
      RGB col = colorize(ct);
      if (mode == RENDER_GLYPH)
        col = scale_rgb(col, depth);

      if (px == 0) {
        plot_point(cv, mode, px, py, i, col, depth);
      } else {
        canvas_draw_line(cv, mode, prev_px, prev_py, px, py, i, col, depth);
      }
      prev_px = px;
      prev_py = py;
    }
  }
}

static void render_pattern_silk(Canvas *cv, RenderMode mode,
                                palette_fn colorize, int n, double t) {
  int vw = 0, vh = 0;
  virtual_dims(cv, mode, &vw, &vh);
  double denom_x = (double)(vw > 1 ? vw - 1 : 1);

  for (int i = 0; i < n; i++) {
    double s = (n > 1) ? (double)i / (double)(n - 1) : 0.5;
    double phi = (s - 0.5) * 2.0; // [-1, 1] across the sheet

    int prev_px = 0, prev_py = 0;
    for (int px = 0; px < vw; px++) {
      double u = (double)px / denom_x;
      double spine = 0.34 * sin(WAVE_TWO_PI * 1.15 * u - t * 0.90) +
                     0.14 * cos(WAVE_TWO_PI * 2.05 * u + t * 0.52);
      double twist = WAVE_TWO_PI * 1.65 * u - t * 1.28 +
                     0.62 * sin(WAVE_TWO_PI * 0.85 * u + t * 0.42);
      double width = 0.44 * (0.60 + 0.40 * sin(WAVE_TWO_PI * 0.90 * u + t * 0.68));
      double angle = twist + phi * 1.45;
      double y_twist = width * sin(angle);
      double z_depth = cos(angle);
      double ripple =
          0.035 * sin(WAVE_TWO_PI * 4.2 * u + phi * 2.8 - t * 1.65);

      double v = spine + y_twist + ripple;
      int py = norm_to_py(v, vh);
      float depth = (float)(0.26 + 0.74 * (0.5 + 0.5 * z_depth));

      double ct = wrap01(u * 0.62 + s * 0.38 + t * 0.065);
      RGB col = colorize(ct);
      if (mode == RENDER_GLYPH)
        col = scale_rgb(col, depth);

      if (px == 0) {
        plot_point(cv, mode, px, py, i, col, depth);
      } else {
        canvas_draw_line(cv, mode, prev_px, prev_py, px, py, i, col, depth);
      }
      prev_px = px;
      prev_py = py;
    }
  }
}

static void render_pattern_dna(Canvas *cv, RenderMode mode, palette_fn colorize,
                               int n, double t) {
  int vw = 0, vh = 0;
  virtual_dims(cv, mode, &vw, &vh);
  double denom_x = (double)(vw > 1 ? vw - 1 : 1);

  const double helix_cycles = 2.2;
  const double helix_speed = 1.45;

  // Draw subtle moving base-pair rungs connecting the two primary strands
  const int num_rungs = 14;
  double drift = t * (helix_speed / (WAVE_TWO_PI * helix_cycles));
  for (int k = 0; k < num_rungs; k++) {
    double u = wrap01((double)k / (double)num_rungs + drift);
    int px = (int)llround(u * denom_x);
    double spine = 0.14 * sin(WAVE_TWO_PI * 0.75 * u + t * 0.50);
    double angle = WAVE_TWO_PI * helix_cycles * u - t * helix_speed;
    double v0 = spine + 0.66 * sin(angle);
    double v1 = spine + 0.66 * sin(angle + WAVE_PI);
    int py0 = norm_to_py(v0, vh);
    int py1 = norm_to_py(v1, vh);
    RGB rung_col = colorize(wrap01(u * 0.8 + t * 0.05 + 0.5));
    float rung_depth = 0.34f;
    if (mode == RENDER_GLYPH)
      rung_col = scale_rgb(rung_col, rung_depth);
    canvas_draw_line(cv, mode, px, py0, px, py1, 0, rung_col, rung_depth);
  }

  // Draw twin braided helical cables
  int per_strand = (n + 1) / 2;
  for (int i = 0; i < n; i++) {
    int strand_id = i & 1;
    double strand_phase = strand_id ? WAVE_PI : 0.0;
    double sub =
        (per_strand > 1) ? (double)(i / 2) / (double)(per_strand - 1) : 0.5;
    double spread = (n > 2) ? (sub - 0.5) * 0.34 : 0.0;

    int prev_px = 0, prev_py = 0;
    for (int px = 0; px < vw; px++) {
      double u = (double)px / denom_x;
      double spine = 0.14 * sin(WAVE_TWO_PI * 0.75 * u + t * 0.50);
      double angle =
          WAVE_TWO_PI * helix_cycles * u - t * helix_speed + strand_phase + spread;
      double v = spine + 0.66 * sin(angle);
      double z = cos(angle);
      int py = norm_to_py(v, vh);
      float depth = (float)(0.28 + 0.72 * (0.5 + 0.5 * z));

      double ct = wrap01(u * 0.6 + (strand_id ? 0.45 : 0.0) + t * 0.06);
      RGB col = colorize(ct);
      if (mode == RENDER_GLYPH)
        col = scale_rgb(col, depth);

      if (px == 0) {
        plot_point(cv, mode, px, py, i, col, depth);
      } else {
        canvas_draw_line(cv, mode, prev_px, prev_py, px, py, i, col, depth);
      }
      prev_px = px;
      prev_py = py;
    }
  }
}

static void render_pattern_lissajous(Canvas *cv, RenderMode mode,
                                     palette_fn colorize, int n, double t) {
  int vw = 0, vh = 0;
  virtual_dims(cv, mode, &vw, &vh);

  double cx = (double)(vw - 1) * 0.5;
  double hx = (double)(vw - 1) * 0.45;
  double cy = (double)(vh - 1) * 0.5;
  double hy = (double)(vh - 1) * 0.44;

  int steps = vw * 2;
  if (steps < 420)
    steps = 420;
  if (steps > 2400)
    steps = 2400;

  double mix = 0.5 + 0.5 * sin(t * 0.22);

  for (int i = 0; i < n; i++) {
    double s = (n > 1) ? (double)i / (double)(n - 1) : 0.0;
    double r_scale = 0.88 - 0.36 * s;
    double delta = t * 0.65 + s * 1.15;
    double y_shift = 0.32 * sin(t * 0.28);

    int prev_px = 0, prev_py = 0;
    for (int k = 0; k <= steps; k++) {
      double theta = WAVE_TWO_PI * (double)(k % steps) / (double)steps;
      double nx = r_scale * ((1.0 - mix) * sin(3.0 * theta + delta) +
                             mix * sin(5.0 * theta + delta));
      double ny = r_scale * ((1.0 - mix) * sin(2.0 * theta) +
                             mix * sin(4.0 * theta + y_shift));
      int px = (int)llround(cx + nx * hx);
      int py = (int)llround(cy - ny * hy);
      double z = cos(theta + delta * 0.5);
      float depth = (float)(0.28 + 0.72 * (0.5 + 0.5 * z));

      double ct = wrap01((double)(k % steps) / (double)steps + s * 0.35 +
                         t * 0.07);
      RGB col = colorize(ct);
      if (mode == RENDER_GLYPH)
        col = scale_rgb(col, depth);

      if (k == 0) {
        plot_point(cv, mode, px, py, i, col, depth);
      } else {
        canvas_draw_line(cv, mode, prev_px, prev_py, px, py, i, col, depth);
      }
      prev_px = px;
      prev_py = py;
    }
  }
}

static void render_pattern_aurora(Canvas *cv, RenderMode mode,
                                  palette_fn colorize, int n, double t) {
  int vw = 0, vh = 0;
  virtual_dims(cv, mode, &vw, &vh);
  double denom_x = (double)(vw > 1 ? vw - 1 : 1);

  for (int i = 0; i < n; i++) {
    double s = (n > 1) ? (double)i / (double)(n - 1) : 0.5;
    double base_v = (n > 1) ? (0.68 - 1.36 * s) : 0.0;
    double amp = (n > 8) ? 0.24 : 0.30;
    float depth = (float)(0.36 + 0.64 * s);

    int prev_px = 0, prev_py = 0;
    for (int px = 0; px < vw; px++) {
      double u = (double)px / denom_x;
      double v =
          base_v +
          amp * (0.62 * sin(WAVE_TWO_PI * (1.2 + 0.55 * s) * u -
                            t * (0.45 + 0.32 * s) + s * 2.4) +
                 0.38 * sin(WAVE_TWO_PI * (2.6 + 0.75 * s) * u + t * 0.30 +
                            s * 5.1));
      int py = norm_to_py(v, vh);
      double ct = wrap01(u * 0.55 + s * 0.45 + t * 0.045);
      RGB col = colorize(ct);
      if (mode == RENDER_GLYPH)
        col = scale_rgb(col, depth);

      if (px == 0) {
        plot_point(cv, mode, px, py, i, col, depth);
      } else {
        canvas_draw_line(cv, mode, prev_px, prev_py, px, py, i, col, depth);
      }
      if (mode != RENDER_GLYPH && n <= 20) {
        // Subtle descending curtain glow below each aurora crest
        plot_point(cv, mode, px, py + 1, i, col, depth * 0.42f);
        plot_point(cv, mode, px, py + 2, i, col, depth * 0.18f);
      }
      prev_px = px;
      prev_py = py;
    }
  }
}

static void render_pattern_pulse(Canvas *cv, RenderMode mode,
                                 palette_fn colorize, int n, double t) {
  int vw = 0, vh = 0;
  virtual_dims(cv, mode, &vw, &vh);
  double denom_x = (double)(vw > 1 ? vw - 1 : 1);

  for (int i = 0; i < n; i++) {
    double s = (n > 1) ? (double)i / (double)(n - 1) : 0.0;
    double freq = 2.6 + 2.2 * s;
    double spd = 2.1 + 1.2 * s;
    double amp = 0.92 - 0.32 * s;
    float base_depth = (float)(0.38 + 0.62 * (1.0 - s));

    int prev_px = 0, prev_py = 0;
    for (int px = 0; px < vw; px++) {
      double u = (double)px / denom_x;
      double s_win = sin(WAVE_PI * u);
      double env = s_win * s_win;
      double beat = 0.65 + 0.35 * cos(WAVE_TWO_PI * 0.6 * u + t * 1.25 - s * 0.8);
      double carrier = sin(WAVE_TWO_PI * freq * u - t * spd + s * 1.5);
      double v = env * amp * beat * carrier;
      int py = norm_to_py(v, vh);
      float depth = base_depth * (float)(0.40 + 0.60 * env);

      double ct = wrap01(u * 0.70 + s * 0.30 + t * 0.08);
      RGB col = colorize(ct);
      if (mode == RENDER_GLYPH)
        col = scale_rgb(col, depth);

      if (px == 0) {
        plot_point(cv, mode, px, py, i, col, depth);
      } else {
        canvas_draw_line(cv, mode, prev_px, prev_py, px, py, i, col, depth);
      }
      prev_px = px;
      prev_py = py;
    }
  }
}

static void render_pattern_classic(Canvas *cv, RenderMode mode,
                                   const char *custom_glyph,
                                   palette_fn colorize, int n, double t) {
  int vw = 0, vh = 0;
  virtual_dims(cv, mode, &vw, &vh);

  double center_y = (double)(vh - 1) * 0.5;
  double half_y = (double)(vh - 1) * 0.46;
  double frame_equiv = t * 60.0;
  double cols_d = (double)(cv->cols > 0 ? cv->cols : 1);

  for (int i = 0; i < n; i++) {
    double tw = (n > 1) ? (double)i / (double)(n - 1) : 0.0;
    double freq = 0.06 + 0.10 * tw;
    double amp = 0.85 - 0.50 * tw;
    double phase = (0.030 + 0.055 * tw) * frame_equiv;
    float z_depth = 1.0f - 0.005f * (float)i;
    float sub_bright = (mode == RENDER_GLYPH) ? z_depth : 0.92f;
    bool connect_line = (mode != RENDER_GLYPH) || (custom_glyph != NULL) ||
                        ((i % NUM_CLASSIC_GLYPHS) < 3);

    int prev_px = 0, prev_py = 0;
    for (int px = 0; px < vw; px++) {
      double col_x = (mode == RENDER_BRAILLE) ? ((double)px * 0.5) : (double)px;
      double y_norm = amp * sin(freq * col_x + phase);
      int py = (int)llround(center_y + y_norm * half_y);
      double ct =
          wrap01(col_x / cols_d + frame_equiv / 200.0 + (double)i * 0.18);
      RGB col = colorize(ct);

      if (px == 0 || !connect_line) {
        plot_point(cv, mode, px, py, i, col, sub_bright);
      } else {
        canvas_draw_line(cv, mode, prev_px, prev_py, px, py, i, col,
                         sub_bright);
      }
      prev_px = px;
      prev_py = py;
    }
  }
}

static void render_waves(AppState *app) {
  PatternKind pat = resolve_pattern(app->cfg.pattern, app->cfg.num_waves);
  palette_fn colorize = palettes[app->cfg.palette_idx].fn;
  int n = app->cfg.num_waves;
  double t = app->sim_time;
  RenderMode mode = effective_render_mode(&app->cfg);

  canvas_clear(&app->canvas, mode);

  switch (pat) {
  case PAT_CLASSIC:
    render_pattern_classic(&app->canvas, mode, app->cfg.glyph, colorize, n, t);
    break;
  case PAT_SILK:
    render_pattern_silk(&app->canvas, mode, colorize, n, t);
    break;
  case PAT_DNA:
    render_pattern_dna(&app->canvas, mode, colorize, n, t);
    break;
  case PAT_LISSAJOUS:
    render_pattern_lissajous(&app->canvas, mode, colorize, n, t);
    break;
  case PAT_AURORA:
    render_pattern_aurora(&app->canvas, mode, colorize, n, t);
    break;
  case PAT_PULSE:
    render_pattern_pulse(&app->canvas, mode, colorize, n, t);
    break;
  case PAT_HARMONIC:
  case PAT_AUTO:
  default:
    render_pattern_harmonic(&app->canvas, mode, colorize, n, t);
    break;
  }
}

// ════════════════════════════════════════════════════════════════════
//  Fast Frame Buffer Writer & SGR State Elision
// ════════════════════════════════════════════════════════════════════

static inline void fw_append_bytes(FrameWriter *fw, const char *s, size_t len) {
  if (fw->pos + len >= fw->cap)
    return;
  memcpy(fw->data + fw->pos, s, len);
  fw->pos += len;
}

static inline void fw_append_char(FrameWriter *fw, char c) {
  if (fw->pos + 1 >= fw->cap)
    return;
  fw->data[fw->pos++] = c;
}

static inline void fw_append_uint(FrameWriter *fw, unsigned int v) {
  char tmp[16];
  int len = 0;
  if (v == 0) {
    fw_append_char(fw, '0');
    return;
  }
  while (v > 0) {
    tmp[len++] = (char)('0' + (v % 10u));
    v /= 10u;
  }
  if (fw->pos + (size_t)len >= fw->cap)
    return;
  for (int i = len - 1; i >= 0; i--) {
    fw->data[fw->pos++] = tmp[i];
  }
}

static inline bool rgb_equal(RGB a, RGB b) {
  return a.r == b.r && a.g == b.g && a.b == b.b;
}

static void fw_reset_attrs(FrameWriter *fw) {
  if (fw->fg_set || fw->bg_set) {
    fw_append_bytes(fw, "\033[0m", 4);
    fw->fg_set = false;
    fw->bg_set = false;
  }
}

static void fw_reset_bg(FrameWriter *fw) {
  if (fw->bg_set) {
    fw_append_bytes(fw, "\033[49m", 5);
    fw->bg_set = false;
  }
}

static void fw_set_fg(FrameWriter *fw, RGB c) {
  if (fw->use_truecolor) {
    if (fw->fg_set && rgb_equal(fw->cur_fg, c))
      return;
    fw_append_bytes(fw, "\033[38;2;", 7);
    fw_append_uint(fw, c.r);
    fw_append_char(fw, ';');
    fw_append_uint(fw, c.g);
    fw_append_char(fw, ';');
    fw_append_uint(fw, c.b);
    fw_append_char(fw, 'm');
    fw->fg_set = true;
    fw->cur_fg = c;
  } else {
    int idx = rgb_to_256(c);
    if (fw->fg_set && fw->cur_fg_256 == idx)
      return;
    fw_append_bytes(fw, "\033[38;5;", 7);
    fw_append_uint(fw, (unsigned int)idx);
    fw_append_char(fw, 'm');
    fw->fg_set = true;
    fw->cur_fg_256 = idx;
  }
}

static void fw_set_bg(FrameWriter *fw, RGB c) {
  if (fw->use_truecolor) {
    if (fw->bg_set && rgb_equal(fw->cur_bg, c))
      return;
    fw_append_bytes(fw, "\033[48;2;", 7);
    fw_append_uint(fw, c.r);
    fw_append_char(fw, ';');
    fw_append_uint(fw, c.g);
    fw_append_char(fw, ';');
    fw_append_uint(fw, c.b);
    fw_append_char(fw, 'm');
    fw->bg_set = true;
    fw->cur_bg = c;
  } else {
    int idx = rgb_to_256(c);
    if (fw->bg_set && fw->cur_bg_256 == idx)
      return;
    fw_append_bytes(fw, "\033[48;5;", 7);
    fw_append_uint(fw, (unsigned int)idx);
    fw_append_char(fw, 'm');
    fw->bg_set = true;
    fw->cur_bg_256 = idx;
  }
}

static RGB resolve_weighted_rgb(float r_sum, float g_sum, float b_sum,
                                float weight, float max_bright) {
  if (weight <= 0.0f)
    return make_rgb(0, 0, 0);
  float r = r_sum / weight;
  float g = g_sum / weight;
  float b = b_sum / weight;
  float extra = weight - max_bright;
  if (extra < 0.0f)
    extra = 0.0f;
  float boost = max_bright * (1.0f + 0.14f * log1pf(extra));
  if (boost > 1.35f)
    boost = 1.35f;
  return make_rgb(r * boost, g * boost, b * boost);
}

// ════════════════════════════════════════════════════════════════════
//  HUD & Toast Formatting
// ════════════════════════════════════════════════════════════════════

static bool should_draw_bottom_bar(const AppState *app, double now) {
  if (app->cfg.snapshot)
    return app->cfg.hud_visible;
  if (app->cfg.hud_visible || app->paused)
    return true;
  if (app->toast_msg[0] != '\0' && now < app->toast_until)
    return true;
  return false;
}

static void format_bottom_bar(const AppState *app, double now, char *out,
                              size_t out_cap) {
  PatternKind resolved =
      resolve_pattern(app->cfg.pattern, app->cfg.num_waves);
  const char *pat_label = (app->cfg.pattern == PAT_AUTO)
                              ? pattern_names[resolved]
                              : pattern_names[app->cfg.pattern];

  if (!app->cfg.hud_visible && app->toast_msg[0] != '\0' &&
      now < app->toast_until) {
    snprintf(out, out_cap, " %s", app->toast_msg);
    return;
  }

  if (!app->cfg.hud_visible && app->paused) {
    snprintf(out, out_cap,
             " [FROZEN]  t=%.2fs  |  Space:resume  ./,:step  Tab:pattern  "
             "c:color  r:render  h:hud  q:quit",
             app->sim_time);
    return;
  }

  char timer_buf[32] = "";
  if (app->cfg.duration_sec > 0.0) {
    double rem = app->cfg.duration_sec - app->elapsed_wall;
    if (rem < 0.0)
      rem = 0.0;
    snprintf(timer_buf, sizeof(timer_buf), "  T-%.1fs", rem);
  }

  snprintf(out, out_cap,
           " %s | %s | %s | %d waves | %.2fx | %d fps%s%s | [Space]freeze "
           "[Tab]pat [c]col [r]rnd [h]hud [q]quit",
           pat_label, palettes[app->cfg.palette_idx].name,
           render_names[effective_render_mode(&app->cfg)], app->cfg.num_waves,
           app->cfg.speed_mult, app->cfg.fps,
           app->paused ? " | FROZEN" : "", timer_buf);
}

static void emit_bottom_bar(FrameWriter *fw, const AppState *app, double now,
                            int cols) {
  char bar[256];
  format_bottom_bar(app, now, bar, sizeof(bar));

  fw_reset_attrs(fw);
  fw_append_bytes(fw, "\033[2m", 4);
  RGB hud_fg = make_rgb(178, 188, 208);
  fw_set_fg(fw, hud_fg);

  int printed = 0;
  for (size_t i = 0; bar[i] != '\0' && printed < cols; i++) {
    unsigned char ch = (unsigned char)bar[i];
    if (ch >= 0x20 && ch < 0x7F) {
      fw_append_char(fw, (char)ch);
      printed++;
    }
  }
  while (printed < cols) {
    fw_append_char(fw, ' ');
    printed++;
  }
  fw_reset_attrs(fw);
}

// ════════════════════════════════════════════════════════════════════
//  Frame Serialization
// ════════════════════════════════════════════════════════════════════

static size_t build_frame(AppState *app, double now) {
  Canvas *cv = &app->canvas;
  int rows = cv->rows;
  int cols = cv->cols;

  FrameWriter fw = {
      .pos = 0,
      .cap = cv->frame_cap,
      .data = cv->frame_buf,
      .use_truecolor = app->use_truecolor,
      .fg_set = false,
      .bg_set = false,
      .cur_fg = {0, 0, 0},
      .cur_bg = {0, 0, 0},
      .cur_fg_256 = -1,
      .cur_bg_256 = -1,
  };

  if (!app->cfg.snapshot) {
    // Synchronized output begin + cursor home
    fw_append_bytes(&fw, "\033[?2026h\033[H", 11);
  }

  // Build quick lookup map for stars on empty cells when enabled
  // We map star index or iterate stars per row? Rows <= 1024 and stars <= 160:
  // checking matching stars for a row is tiny and avoids extra allocation.
  bool draw_bar = should_draw_bottom_bar(app, now);
  int wave_rows = draw_bar && rows > 1 ? rows - 1 : rows;

  int n = app->cfg.num_waves;
  RenderMode mode = effective_render_mode(&app->cfg);
  PatternKind resolved_pat = resolve_pattern(app->cfg.pattern, n);
  const char *custom_glyph = app->cfg.glyph;
  int custom_w = app->cfg.glyph_width;

  for (int r = 0; r < wave_rows; r++) {
    for (int c = 0; c < cols; c++) {
      size_t idx = (size_t)r * (size_t)cols + (size_t)c;
      bool cell_drawn = false;

      if (mode == RENDER_BRAILLE) {
        const BrailleCell *bc = &cv->braille[idx];
        if (bc->bits != 0) {
          RGB col = resolve_weighted_rgb(bc->r, bc->g, bc->b, bc->weight,
                                         bc->max_bright);
          fw_reset_bg(&fw);
          fw_set_fg(&fw, col);
          char utf8[3] = {
              (char)0xE2,
              (char)(0xA0 | ((bc->bits >> 6) & 0x03)),
              (char)(0x80 | (bc->bits & 0x3F)),
          };
          fw_append_bytes(&fw, utf8, 3);
          cell_drawn = true;
        }
      } else if (mode == RENDER_BLOCKS) {
        const BlockCell *bl = &cv->blocks[idx];
        if (bl->top.lit && bl->bot.lit) {
          RGB tcol = resolve_weighted_rgb(bl->top.r, bl->top.g, bl->top.b,
                                          bl->top.weight, bl->top.max_bright);
          RGB bcol = resolve_weighted_rgb(bl->bot.r, bl->bot.g, bl->bot.b,
                                          bl->bot.weight, bl->bot.max_bright);
          bool same = app->use_truecolor
                          ? (abs((int)tcol.r - (int)bcol.r) <= 2 &&
                             abs((int)tcol.g - (int)bcol.g) <= 2 &&
                             abs((int)tcol.b - (int)bcol.b) <= 2)
                          : (rgb_to_256(tcol) == rgb_to_256(bcol));
          if (same) {
            fw_reset_bg(&fw);
            fw_set_fg(&fw, tcol);
            fw_append_bytes(&fw, "\xE2\x96\x88", 3); // █
          } else {
            fw_set_fg(&fw, tcol);
            fw_set_bg(&fw, bcol);
            fw_append_bytes(&fw, "\xE2\x96\x80", 3); // ▀
          }
          cell_drawn = true;
        } else if (bl->top.lit) {
          RGB tcol = resolve_weighted_rgb(bl->top.r, bl->top.g, bl->top.b,
                                          bl->top.weight, bl->top.max_bright);
          fw_reset_bg(&fw);
          fw_set_fg(&fw, tcol);
          fw_append_bytes(&fw, "\xE2\x96\x80", 3); // ▀
          cell_drawn = true;
        } else if (bl->bot.lit) {
          RGB bcol = resolve_weighted_rgb(bl->bot.r, bl->bot.g, bl->bot.b,
                                          bl->bot.weight, bl->bot.max_bright);
          fw_reset_bg(&fw);
          fw_set_fg(&fw, bcol);
          fw_append_bytes(&fw, "\xE2\x96\x84", 3); // ▄
          cell_drawn = true;
        }
      } else {
        const GlyphCell *gc = &cv->glyphs[idx];
        if (gc->wave_idx >= 0) {
          const char *gl = NULL;
          int gw = 1;
          if (custom_glyph) {
            gl = custom_glyph;
            gw = custom_w;
          } else if (resolved_pat == PAT_CLASSIC) {
            gl = classic_glyphs[gc->wave_idx % NUM_CLASSIC_GLYPHS];
          } else if (n <= 10) {
            gl = default_glyphs_small[gc->wave_idx % NUM_DEFAULT_GLYPHS_SMALL];
          } else {
            int gidx = (int)(gc->depth * (float)(NUM_DEFAULT_GLYPHS_DENSE - 1) +
                             0.5f);
            if (gidx < 0)
              gidx = 0;
            if (gidx >= NUM_DEFAULT_GLYPHS_DENSE)
              gidx = NUM_DEFAULT_GLYPHS_DENSE - 1;
            gl = default_glyphs_dense[gidx];
          }

          if (gw == 2 && c + 1 >= cols) {
            // Prevent 2-column glyph from wrapping at end of row
            fw_reset_bg(&fw);
            fw_append_char(&fw, ' ');
          } else {
            fw_reset_bg(&fw);
            fw_set_fg(&fw, gc->color);
            fw_append_bytes(&fw, gl, strlen(gl));
            if (gw == 2)
              c++; // consume adjacent cell
          }
          cell_drawn = true;
        }
      }

      if (!cell_drawn) {
        bool star_drawn = false;
        if (app->cfg.stars_enabled && cv->stars) {
          for (size_t s = 0; s < cv->star_count; s++) {
            if (cv->stars[s].row == r && cv->stars[s].col == c) {
              double tw =
                  0.5 + 0.5 * sin(app->sim_time * cv->stars[s].speed +
                                  cv->stars[s].phase);
              uint8_t lum = (uint8_t)llround(52.0 + 82.0 * tw);
              RGB star_col = {lum, (uint8_t)(lum + 6), (uint8_t)(lum + 18)};
              fw_reset_bg(&fw);
              fw_set_fg(&fw, star_col);
              if (cv->stars[s].bright_glyph && tw > 0.72) {
                fw_append_bytes(&fw, "\xE2\x9C\xA6", 3); // ✦
              } else {
                fw_append_bytes(&fw, "\xC2\xB7", 2); // ·
              }
              star_drawn = true;
              break;
            }
          }
        }
        if (!star_drawn) {
          fw_reset_bg(&fw);
          fw_append_char(&fw, ' ');
        }
      }
    }
    if (r < rows - 1) {
      fw_reset_attrs(&fw);
      fw_append_char(&fw, '\n');
    }
  }

  if (draw_bar && rows > 1) {
    emit_bottom_bar(&fw, app, now, cols);
  }

  fw_reset_attrs(&fw);
  if (app->cfg.snapshot) {
    fw_append_char(&fw, '\n');
  } else {
    fw_append_bytes(&fw, "\033[?2026l", 8);
  }

  return fw.pos;
}

// ════════════════════════════════════════════════════════════════════
//  Interactive Input Handling
// ════════════════════════════════════════════════════════════════════

__attribute__((format(printf, 3, 4))) static void
set_toast(AppState *app, double now, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(app->toast_msg, sizeof(app->toast_msg), fmt, ap);
  va_end(ap);
  app->toast_until = now + HUD_TOAST_SEC;
}

static void handle_key_action(AppState *app, double now, char ch) {
  if (ch == 'q' || ch == 'Q') {
    g_quit = 1;
    return;
  }

  if (ch == ' ') {
    app->paused = !app->paused;
    set_toast(app, now, "%s",
              app->paused ? "FROZEN (Space to resume, . / , to step)"
                          : "RESUMED");
    return;
  }

  if (ch == '.') {
    app->sim_time += 1.0 / (double)app->cfg.fps;
    set_toast(app, now, "Step +1 frame (t=%.2fs)", app->sim_time);
    return;
  }

  if (ch == ',') {
    app->sim_time -= 1.0 / (double)app->cfg.fps;
    set_toast(app, now, "Step -1 frame (t=%.2fs)", app->sim_time);
    return;
  }

  if (ch == '+' || ch == '=') {
    app->cfg.speed_mult *= 1.25;
    if (app->cfg.speed_mult > MAX_SPEED)
      app->cfg.speed_mult = MAX_SPEED;
    set_toast(app, now, "Speed: %.2fx", app->cfg.speed_mult);
    return;
  }

  if (ch == '-') {
    app->cfg.speed_mult /= 1.25;
    if (app->cfg.speed_mult < MIN_SPEED)
      app->cfg.speed_mult = MIN_SPEED;
    set_toast(app, now, "Speed: %.2fx", app->cfg.speed_mult);
    return;
  }

  if (ch == '0') {
    app->cfg.speed_mult = DEFAULT_SPEED;
    set_toast(app, now, "Speed reset: %.2fx", app->cfg.speed_mult);
    return;
  }

  if (ch == ']') {
    int delta = (app->cfg.num_waves >= 20) ? 5 : 1;
    app->cfg.num_waves += delta;
    if (app->cfg.num_waves > MAX_WAVES)
      app->cfg.num_waves = MAX_WAVES;
    set_toast(app, now, "Waves: %d (%s)", app->cfg.num_waves,
              pattern_names[resolve_pattern(app->cfg.pattern,
                                            app->cfg.num_waves)]);
    return;
  }

  if (ch == '[') {
    int delta = (app->cfg.num_waves > 20) ? 5 : 1;
    app->cfg.num_waves -= delta;
    if (app->cfg.num_waves < MIN_WAVES)
      app->cfg.num_waves = MIN_WAVES;
    set_toast(app, now, "Waves: %d (%s)", app->cfg.num_waves,
              pattern_names[resolve_pattern(app->cfg.pattern,
                                            app->cfg.num_waves)]);
    return;
  }

  if (ch == '\t' || ch == 'p') {
    app->cfg.pattern = (PatternKind)((app->cfg.pattern + 1) % PAT_COUNT);
    PatternKind res = resolve_pattern(app->cfg.pattern, app->cfg.num_waves);
    if (app->cfg.pattern == PAT_AUTO)
      set_toast(app, now, "Pattern: auto (%s)", pattern_names[res]);
    else
      set_toast(app, now, "Pattern: %s", pattern_names[app->cfg.pattern]);
    return;
  }

  if (ch == 'P') {
    app->cfg.pattern =
        (PatternKind)((app->cfg.pattern + PAT_COUNT - 1) % PAT_COUNT);
    PatternKind res = resolve_pattern(app->cfg.pattern, app->cfg.num_waves);
    if (app->cfg.pattern == PAT_AUTO)
      set_toast(app, now, "Pattern: auto (%s)", pattern_names[res]);
    else
      set_toast(app, now, "Pattern: %s", pattern_names[app->cfg.pattern]);
    return;
  }

  if (ch == 'c') {
    app->cfg.palette_idx = (app->cfg.palette_idx + 1) % NUM_PALETTES;
    set_toast(app, now, "Palette: %s", palettes[app->cfg.palette_idx].name);
    return;
  }

  if (ch == 'C') {
    app->cfg.palette_idx =
        (app->cfg.palette_idx + NUM_PALETTES - 1) % NUM_PALETTES;
    set_toast(app, now, "Palette: %s", palettes[app->cfg.palette_idx].name);
    return;
  }

  if (ch == 'r') {
    RenderMode cur = effective_render_mode(&app->cfg);
    app->cfg.render_mode = (RenderMode)((cur + 1) % RENDER_COUNT);
    app->cfg.render_explicit = true;
    set_toast(app, now, "Renderer: %s", render_names[app->cfg.render_mode]);
    return;
  }

  if (ch == 'b') {
    app->cfg.stars_enabled = !app->cfg.stars_enabled;
    set_toast(app, now, "Starfield: %s",
              app->cfg.stars_enabled ? "ON" : "OFF");
    return;
  }

  if (ch == 'h' || ch == '?') {
    app->cfg.hud_visible = !app->cfg.hud_visible;
    app->toast_msg[0] = '\0';
    return;
  }
}

#ifndef WAVE_TEST
static void process_stdin(AppState *app, double now) {
  char buf[64];
  ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
  if (n <= 0)
    return;

  for (ssize_t i = 0; i < n && !g_quit; i++) {
    unsigned char ch = (unsigned char)buf[i];
    if (ch == 0x1B) {
      // Disambiguate standalone Esc vs ANSI escape sequence (arrows)
      if (i + 2 < n && (buf[i + 1] == '[' || buf[i + 1] == 'O')) {
        char code = buf[i + 2];
        i += 2;
        if (code == 'A')
          handle_key_action(app, now, '+'); // Up -> speed up
        else if (code == 'B')
          handle_key_action(app, now, '-'); // Down -> slow down
        else if (code == 'C')
          handle_key_action(app, now, '.'); // Right -> step forward
        else if (code == 'D')
          handle_key_action(app, now, ','); // Left -> step backward
        continue;
      }
      if (i == n - 1) {
        struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN, .revents = 0};
        if (poll(&pfd, 1, 15) > 0 && (pfd.revents & POLLIN)) {
          char extra[16];
          ssize_t m = read(STDIN_FILENO, extra, sizeof(extra));
          if (m >= 2 && (extra[0] == '[' || extra[0] == 'O')) {
            if (extra[1] == 'A')
              handle_key_action(app, now, '+');
            else if (extra[1] == 'B')
              handle_key_action(app, now, '-');
            else if (extra[1] == 'C')
              handle_key_action(app, now, '.');
            else if (extra[1] == 'D')
              handle_key_action(app, now, ',');
            continue;
          }
        } else {
          g_quit = 1;
          return;
        }
      }
      continue;
    }
    handle_key_action(app, now, (char)ch);
  }
}
#endif // WAVE_TEST

// ════════════════════════════════════════════════════════════════════
//  Help / Version Banner
// ════════════════════════════════════════════════════════════════════

#define BOX_INNER_W 43

static void print_version(void) { printf("wave %s\n", WAVE_VERSION); }

static void print_box_line(int border_color, int content_color,
                           const char *content) {
  int cw = utf8_display_width(content);
  int pad = BOX_INNER_W - cw;
  if (pad < 0)
    pad = 0;
  printf("\033[38;5;%dm  │\033[0m", border_color);
  if (content_color > 0)
    printf("\033[1;38;5;%dm%s\033[0m", content_color, content);
  else
    printf("%s", content);
  printf("%*s", pad, "");
  printf("\033[38;5;%dm│\033[0m\n", border_color);
}

static void print_help(bool use_truecolor) {
  printf("\n");
  printf("\033[38;5;39m  ┌");
  for (int i = 0; i < BOX_INNER_W; i++)
    printf("─");
  printf("┐\033[0m\n");

  print_box_line(39, 39, "  ██╗    ██╗ █████╗ ██╗   ██╗███████╗");
  print_box_line(75, 75, "  ██║    ██║██╔══██╗██║   ██║██╔════╝");
  print_box_line(111, 111, "  ██║ █╗ ██║███████║██║   ██║█████╗");
  print_box_line(147, 147, "  ██║███╗██║██╔══██║╚██╗ ██╔╝██╔══╝");
  print_box_line(183, 183, "  ╚███╔███╔╝██║  ██║ ╚████╔╝ ███████╗");
  print_box_line(212, 212, "   ╚══╝╚══╝ ╚═╝  ╚═╝  ╚═══╝  ╚══════╝");
  print_box_line(212, 0, "");

  {
    char subtitle[128];
    snprintf(subtitle, sizeof(subtitle),
             "  🌊 Terminal wave visualizer · v%s", WAVE_VERSION);
    int cw = utf8_display_width(subtitle);
    int pad = BOX_INNER_W - cw;
    if (pad < 0)
      pad = 0;
    printf("\033[38;5;141m  │\033[0m");
    printf("  \033[2;38;5;248m🌊 Terminal wave visualizer · v%s\033[0m",
           WAVE_VERSION);
    printf("%*s", pad, "");
    printf("\033[38;5;141m│\033[0m\n");
  }

  printf("\033[38;5;141m  └");
  for (int i = 0; i < BOX_INNER_W; i++)
    printf("─");
  printf("┘\033[0m\n\n");

  printf("\033[1mUSAGE\033[0m\n"
         "  \033[38;5;248m$\033[0m wave \033[38;5;114m[OPTIONS]\033[0m\n\n"

         "\033[1mOPTIONS\033[0m\n"
         "  \033[38;5;114m-s, --speed\033[0m   \033[38;5;248m<float>\033[0m  "
         "Speed multiplier (%.2f-%.0f)     \033[2m[default: %.1f]\033[0m\n"
         "  \033[38;5;114m-f, --fps\033[0m     \033[38;5;248m<int>\033[0m    "
         "Target FPS (%d-%d)             \033[2m[default: %d]\033[0m\n"
         "  \033[38;5;114m-c, --color\033[0m   \033[38;5;248m<name>\033[0m   "
         "Color palette                   \033[2m[default: %s]\033[0m\n"
         "  \033[38;5;114m-p, --pattern\033[0m \033[38;5;248m<name>\033[0m   "
         "Wave geometry                   \033[2m[default: auto]\033[0m\n"
         "  \033[38;5;114m-r, --render\033[0m  \033[38;5;248m<mode>\033[0m   "
         "braille | blocks | glyph        \033[2m[default: braille]\033[0m\n"
         "  \033[38;5;114m-g, --char\033[0m    \033[38;5;248m<str>\033[0m    "
         "Custom glyph (sets glyph mode)  \033[2m[default: auto]\033[0m\n"
         "  \033[38;5;114m-n, --waves\033[0m   \033[38;5;248m<int>\033[0m    "
         "Number of waves (%d-%d)         \033[2m[default: %d]\033[0m\n"
         "  \033[38;5;114m-t, --time\033[0m    \033[38;5;248m<float>\033[0m  "
         "Auto-stop after N seconds       \033[2m[default: infinite]\033[0m\n"
         "  \033[38;5;114m-z, --freeze\033[0m           "
         "Start frozen (or freeze at -t)  \033[2m[default: off]\033[0m\n"
         "  \033[38;5;114m    --snapshot\033[0m         "
         "Print one static frame & exit\n"
         "  \033[38;5;114m    --stars\033[0m            "
         "Enable twinkling starfield\n"
         "  \033[38;5;114m    --hud\033[0m              "
         "Show status bar\n"
         "  \033[38;5;114m    --256\033[0m              "
         "Force 256-color fallback\n"
         "  \033[38;5;114m-v, --version\033[0m          Print version\n"
         "  \033[38;5;114m-h, --help\033[0m             Show this help\n\n",
         MIN_SPEED, MAX_SPEED, DEFAULT_SPEED, MIN_FPS, MAX_FPS, DEFAULT_FPS,
         DEFAULT_PALETTE, MIN_WAVES, MAX_WAVES, DEFAULT_NUM_WAVES);

  printf("\033[1mPATTERNS\033[0m\n"
         "  auto       Harmonic for <=8 waves, 3D Silk Ribbon for >=9 waves\n"
         "  classic    Original v1.0 chunky glyph waves (alias: old-dna)\n"
         "  harmonic   Interfering sine choirs\n"
         "  silk       3D twisting parametric ribbon (ideal for -n 25..100)\n"
         "  dna        Twin opposing helices with moving base-pair rungs\n"
         "  lissajous  Closed morphing 3D toroidal harmonic knots\n"
         "  aurora     Stratified northern-lights curtains\n"
         "  pulse      Standing/traveling Gaussian wavepackets\n\n");

  printf("\033[1mPALETTES\033[0m\n");
  for (int i = 0; i < NUM_PALETTES; i++) {
    printf("  ");
    for (int s = 0; s < 10; s++) {
      double t = (double)s / 9.0;
      RGB c = palettes[i].fn(t);
      if (use_truecolor)
        printf("\033[38;2;%u;%u;%um▄\033[0m", c.r, c.g, c.b);
      else
        printf("\033[38;5;%dm▄\033[0m", rgb_to_256(c));
    }
    printf("  %-12s", palettes[i].name);
    if ((i % 2) == 1 || i == NUM_PALETTES - 1)
      putchar('\n');
  }

  printf("\n\033[1mCONTROLS\033[0m\n"
         "  Space      Freeze / Resume       . / , or ←/→  Step frame\n"
         "  + / -      Speed up / slow       0             Reset speed\n"
         "  ] / [      Add / remove waves    Tab / p       Cycle pattern\n"
         "  c          Cycle palette         r             Cycle renderer\n"
         "  b          Toggle starfield      h             Toggle HUD\n"
         "  q / Esc    Quit cleanly\n\n");
}

// ════════════════════════════════════════════════════════════════════
//  CLI Argument Parsing
// ════════════════════════════════════════════════════════════════════

static WaveConfig parse_args(int argc, char **argv) {
  WaveConfig cfg = {
      .speed_mult = DEFAULT_SPEED,
      .fps = DEFAULT_FPS,
      .num_waves = DEFAULT_NUM_WAVES,
      .palette_idx = 0,
      .pattern = PAT_AUTO,
      .render_mode = RENDER_BRAILLE,
      .render_explicit = false,
      .glyph = NULL,
      .glyph_width = 1,
      .duration_sec = 0.0,
      .start_frozen = false,
      .snapshot = false,
      .stars_enabled = false,
      .hud_visible = false,
      .force_256 = false,
  };

  enum {
    OPT_SNAPSHOT = 1000,
    OPT_STARS,
    OPT_HUD,
    OPT_FORCE_256,
  };

  static struct option long_opts[] = {
      {"speed", required_argument, NULL, 's'},
      {"fps", required_argument, NULL, 'f'},
      {"color", required_argument, NULL, 'c'},
      {"char", required_argument, NULL, 'g'},
      {"waves", required_argument, NULL, 'n'},
      {"pattern", required_argument, NULL, 'p'},
      {"render", required_argument, NULL, 'r'},
      {"time", required_argument, NULL, 't'},
      {"freeze", no_argument, NULL, 'z'},
      {"snapshot", no_argument, NULL, OPT_SNAPSHOT},
      {"stars", no_argument, NULL, OPT_STARS},
      {"hud", no_argument, NULL, OPT_HUD},
      {"256", no_argument, NULL, OPT_FORCE_256},
      {"version", no_argument, NULL, 'v'},
      {"help", no_argument, NULL, 'h'},
      {NULL, 0, NULL, 0},
  };

  optind = 1;
  int opt;
  while ((opt = getopt_long(argc, argv, "s:f:c:g:n:p:r:t:zvh", long_opts,
                            NULL)) != -1) {
    switch (opt) {
    case 's': {
      double val = 0.0;
      if (!parse_double(optarg, &val) || val < MIN_SPEED || val > MAX_SPEED)
        die("invalid speed '%s' (must be %.2f..%.0f)", optarg, MIN_SPEED,
            MAX_SPEED);
      cfg.speed_mult = val;
      break;
    }
    case 'f': {
      long val = 0;
      if (!parse_long(optarg, &val) || val < MIN_FPS || val > MAX_FPS)
        die("invalid fps '%s' (must be integer %d..%d)", optarg, MIN_FPS,
            MAX_FPS);
      cfg.fps = (int)val;
      break;
    }
    case 'c': {
      int idx = find_palette_idx(optarg);
      if (idx < 0) {
        fprintf(stderr, "\033[1;31merror:\033[0m unknown palette '%s'\navailable: ",
                optarg);
        for (int i = 0; i < NUM_PALETTES; i++) {
          fprintf(stderr, "%s%s", palettes[i].name,
                  i < NUM_PALETTES - 1 ? ", " : "\n");
        }
        exit(EXIT_ERR);
      }
      cfg.palette_idx = idx;
      break;
    }
    case 'g': {
      int gw = validate_glyph(optarg);
      if (gw < 0)
        die("invalid glyph '%s' (must be printable UTF-8, 1-2 cols, <=%d bytes)",
            optarg, MAX_GLYPH_BYTES);
      cfg.glyph = optarg;
      cfg.glyph_width = gw;
      if (!cfg.render_explicit)
        cfg.render_mode = RENDER_GLYPH;
      break;
    }
    case 'n': {
      long val = 0;
      if (!parse_long(optarg, &val) || val < MIN_WAVES || val > MAX_WAVES)
        die("invalid wave count '%s' (must be integer %d..%d)", optarg,
            MIN_WAVES, MAX_WAVES);
      cfg.num_waves = (int)val;
      break;
    }
    case 'p': {
      int idx = find_pattern_idx(optarg);
      if (idx < 0) {
        fprintf(stderr, "\033[1;31merror:\033[0m unknown pattern '%s'\navailable: ",
                optarg);
        for (int i = 0; i < PAT_COUNT; i++) {
          fprintf(stderr, "%s%s", pattern_names[i],
                  i < PAT_COUNT - 1 ? ", " : "\n");
        }
        exit(EXIT_ERR);
      }
      cfg.pattern = (PatternKind)idx;
      break;
    }
    case 'r': {
      int idx = find_render_idx(optarg);
      if (idx < 0) {
        die("unknown renderer '%s' (available: braille, blocks, glyph)",
            optarg);
      }
      cfg.render_mode = (RenderMode)idx;
      cfg.render_explicit = true;
      break;
    }
    case 't': {
      double val = 0.0;
      if (!parse_double(optarg, &val) || val < 0.0)
        die("invalid time '%s' (must be >= 0)", optarg);
      cfg.duration_sec = val;
      break;
    }
    case 'z':
      cfg.start_frozen = true;
      break;
    case OPT_SNAPSHOT:
      cfg.snapshot = true;
      break;
    case OPT_STARS:
      cfg.stars_enabled = true;
      break;
    case OPT_HUD:
      cfg.hud_visible = true;
      break;
    case OPT_FORCE_256:
      cfg.force_256 = true;
      break;
    case 'v':
      print_version();
      exit(EXIT_OK);
    case 'h':
      print_help(detect_truecolor(false));
      exit(EXIT_OK);
    default:
      exit(EXIT_ERR);
    }
  }

  if (optind < argc) {
    die("unexpected positional argument '%s' (see --help)", argv[optind]);
  }
  return cfg;
}

// ════════════════════════════════════════════════════════════════════
//  Main Loop
// ════════════════════════════════════════════════════════════════════

#ifndef WAVE_TEST
int main(int argc, char **argv) {
  AppState app;
  memset(&app, 0, sizeof(app));
  g_active_app = &app;

  app.cfg = parse_args(argc, argv);
  app.use_truecolor = detect_truecolor(app.cfg.force_256);

  // If -z without -t: start frozen immediately.
  // If -z WITH -t: run for duration_sec then freeze!
  bool freeze_after_timer =
      (app.cfg.start_frozen && app.cfg.duration_sec > 0.0);
  app.paused = (app.cfg.start_frozen && app.cfg.duration_sec == 0.0);

  install_signal_handlers();

  int rows = 0, cols = 0;
  term_size(&rows, &cols);
  size_t max_glyph_bytes = app.cfg.glyph ? strlen(app.cfg.glyph) : 4;
  canvas_resize(&app.canvas, rows, cols, max_glyph_bytes);

  if (app.cfg.snapshot) {
    render_waves(&app);
    size_t bytes = build_frame(&app, mono_now_sec());
    write_all(STDOUT_FILENO, app.canvas.frame_buf, bytes);
    app_destroy(&app);
    g_active_app = NULL;
    return EXIT_OK;
  }

  term_enter(&app.term, true);

  // Non-TTY stdin with -z and no -t would hang waiting for keys unless exited.
  if (app.paused && !app.term.stdin_is_tty && app.cfg.duration_sec == 0.0) {
    render_waves(&app);
    size_t bytes = build_frame(&app, mono_now_sec());
    write_all(STDOUT_FILENO, app.canvas.frame_buf, bytes);
    term_leave(&app.term);
    app_destroy(&app);
    g_active_app = NULL;
    return EXIT_OK;
  }

  const double frame_period = 1.0 / (double)app.cfg.fps;
  double last_ts = mono_now_sec();
  bool timer_triggered = false;

  while (!g_quit) {
    if (g_suspended) {
      g_suspended = 0;
      term_leave(&app.term);
      struct sigaction sa_dfl;
      memset(&sa_dfl, 0, sizeof(sa_dfl));
      sa_dfl.sa_handler = SIG_DFL;
      sigemptyset(&sa_dfl.sa_mask);
      sigaction(SIGTSTP, &sa_dfl, NULL);
      raise(SIGTSTP);

      // Resumed from SIGCONT
      install_signal_handlers();
      term_enter(&app.term, true);
      g_resized = 1;
      last_ts = mono_now_sec();
    }

    if (g_resized) {
      g_resized = 0;
      term_size(&rows, &cols);
      canvas_resize(&app.canvas, rows, cols, max_glyph_bytes);
      const char cls[] = "\033[2J";
      write_all(STDOUT_FILENO, cls, sizeof(cls) - 1);
    }

    double now = mono_now_sec();
    double dt = now - last_ts;
    last_ts = now;
    if (dt < 0.0)
      dt = 0.0;
    if (dt > 0.1)
      dt = 0.1;

    app.elapsed_wall += dt;
    if (!app.paused) {
      app.sim_time += dt * app.cfg.speed_mult;
    }

    if (app.cfg.duration_sec > 0.0 && !timer_triggered &&
        app.elapsed_wall >= app.cfg.duration_sec) {
      timer_triggered = true;
      if (freeze_after_timer) {
        app.paused = true;
        set_toast(&app, now, "Timer reached %.2fs — FROZEN",
                  app.cfg.duration_sec);
      } else {
        g_quit = 1;
        break;
      }
    }

    render_waves(&app);
    size_t frame_bytes = build_frame(&app, now);
    write_all(STDOUT_FILENO, app.canvas.frame_buf, frame_bytes);

    double after_render = mono_now_sec();
    double sleep_sec = frame_period - (after_render - now);
    if (sleep_sec < 0.001)
      sleep_sec = 0.001;
    int timeout_ms = (int)llround(sleep_sec * 1000.0);
    if (timeout_ms < 1)
      timeout_ms = 1;

    if (app.term.stdin_is_tty) {
      struct pollfd pfd = {
          .fd = STDIN_FILENO,
          .events = POLLIN,
          .revents = 0,
      };
      int pr = poll(&pfd, 1, timeout_ms);
      if (pr > 0 && (pfd.revents & POLLIN)) {
        process_stdin(&app, mono_now_sec());
      } else if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
        app.term.stdin_is_tty = false;
      }
    } else {
      struct timespec req = {
          .tv_sec = (time_t)sleep_sec,
          .tv_nsec = (long)((sleep_sec - (double)(time_t)sleep_sec) * 1e9),
      };
      nanosleep(&req, NULL);
    }
  }

  term_leave(&app.term);
  app_destroy(&app);
  g_active_app = NULL;
  return EXIT_OK;
}
#endif
