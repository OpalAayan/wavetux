// tests/test_wave.c — Unit & regression tests for wave.c (compiled with ASan+UBSan+LSan)
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../wave.c"

static int g_tests_run = 0;

#define RUN_TEST(fn)                                                           \
  do {                                                                         \
    printf("  [TEST] %s ... ", #fn);                                           \
    fflush(stdout);                                                            \
    fn();                                                                      \
    g_tests_run++;                                                             \
    printf("OK\n");                                                            \
  } while (0)

static bool is_valid_utf8(const char *buf, size_t len) {
  const unsigned char *p = (const unsigned char *)buf;
  size_t i = 0;
  while (i < len) {
    unsigned char b = p[i];
    if (b < 0x80) {
      i += 1;
    } else if ((b & 0xE0) == 0xC0) {
      if (i + 1 >= len || (p[i + 1] & 0xC0) != 0x80)
        return false;
      i += 2;
    } else if ((b & 0xF0) == 0xE0) {
      if (i + 2 >= len || (p[i + 1] & 0xC0) != 0x80 ||
          (p[i + 2] & 0xC0) != 0x80)
        return false;
      i += 3;
    } else if ((b & 0xF8) == 0xF0) {
      if (i + 3 >= len || (p[i + 1] & 0xC0) != 0x80 ||
          (p[i + 2] & 0xC0) != 0x80 || (p[i + 3] & 0xC0) != 0x80)
        return false;
      i += 4;
    } else {
      return false;
    }
  }
  return true;
}

static void test_number_parsing(void) {
  double d = 0.0;
  assert(parse_double("1.5", &d) && fabs(d - 1.5) < 1e-9);
  assert(parse_double("0.05", &d) && fabs(d - 0.05) < 1e-9);
  assert(parse_double("-3.25", &d) && fabs(d + 3.25) < 1e-9);
  assert(!parse_double("", &d));
  assert(!parse_double(" 1.0", &d));
  assert(!parse_double("1.0abc", &d));
  assert(!parse_double("nan", &d));
  assert(!parse_double("NaN", &d));
  assert(!parse_double("inf", &d));
  assert(!parse_double("-inf", &d));
  assert(!parse_double("1e999", &d));

  long l = 0;
  assert(parse_long("42", &l) && l == 42);
  assert(parse_long("-7", &l) && l == -7);
  assert(!parse_long("", &l));
  assert(!parse_long(" 42", &l));
  assert(!parse_long("42px", &l));
  assert(!parse_long("99999999999999999999999999", &l));
}

static void test_utf8_and_glyph_validation(void) {
  assert(utf8_display_width(NULL) == 0);
  assert(utf8_display_width("") == 0);
  assert(utf8_display_width("abc") == 3);
  assert(utf8_display_width("█▓░") == 3);
  assert(utf8_display_width("🌊") == 2);

  // Truncated UTF-8 sequences right before NUL must NOT read out of bounds
  char trunc2[2] = {(char)0xC3, '\0'};
  char trunc3[2] = {(char)0xE2, '\0'};
  char trunc4[3] = {(char)0xF0, (char)0x9F, '\0'};
  assert(utf8_display_width(trunc2) == 1);
  assert(utf8_display_width(trunc3) == 1);
  assert(utf8_display_width(trunc4) == 2);

  assert(validate_glyph("~") == 1);
  assert(validate_glyph("◆") == 1);
  assert(validate_glyph("🌊") == 2);
  assert(validate_glyph("") == -1);
  assert(validate_glyph(NULL) == -1);
  assert(validate_glyph("\n") == -1);
  assert(validate_glyph("\033") == -1);
  assert(validate_glyph("12345678901234567") == -1);
  assert(validate_glyph("abc") == -1); // display width 3 > 2
}

static void test_palettes_and_256(void) {
  assert(NUM_PALETTES == 12);
  assert(find_palette_idx("rainbow") == 0);
  assert(find_palette_idx("CATPPUCCIN") >= 0);
  assert(find_palette_idx("nonexistent") == -1);

  for (int i = 0; i < NUM_PALETTES; i++) {
    for (int s = 0; s <= 100; s++) {
      double t = (double)s / 100.0;
      RGB c = palettes[i].fn(t);
      int c256 = rgb_to_256(c);
      assert(c256 >= 16 && c256 <= 255);
      // Matrix palette should never dip to pure black
      if (strcmp(palettes[i].name, "matrix") == 0) {
        assert(c.g >= 60);
      }
    }
  }
}

static void test_resolve_pattern_auto(void) {
  assert(resolve_pattern(PAT_AUTO, 1) == PAT_HARMONIC);
  assert(resolve_pattern(PAT_AUTO, 5) == PAT_HARMONIC);
  assert(resolve_pattern(PAT_AUTO, 8) == PAT_HARMONIC);
  assert(resolve_pattern(PAT_AUTO, 9) == PAT_SILK);
  assert(resolve_pattern(PAT_AUTO, 50) == PAT_SILK);
  assert(resolve_pattern(PAT_AUTO, 100) == PAT_SILK);
  assert(resolve_pattern(PAT_DNA, 50) == PAT_DNA);
  assert(resolve_pattern(PAT_CLASSIC, 5) == PAT_CLASSIC);

  assert(find_pattern_idx("classic") == PAT_CLASSIC);
  assert(find_pattern_idx("old-dna") == PAT_CLASSIC);
  assert(find_pattern_idx("OLD-DNA") == PAT_CLASSIC);
  assert(find_pattern_idx("retro") == PAT_CLASSIC);
  assert(find_pattern_idx("v1") == PAT_CLASSIC);

  WaveConfig cfg = {0};
  cfg.render_mode = RENDER_BRAILLE;
  cfg.render_explicit = false;
  cfg.pattern = PAT_CLASSIC;
  assert(effective_render_mode(&cfg) == RENDER_GLYPH);
  cfg.render_explicit = true;
  assert(effective_render_mode(&cfg) == RENDER_BRAILLE);
  cfg.render_mode = RENDER_BLOCKS;
  assert(effective_render_mode(&cfg) == RENDER_BLOCKS);
}

static void test_midline_symmetry_no_flatspot(void) {
  // Verify norm_to_py maps values around 0 symmetrically without a double-wide
  // zero bucket caused by truncation toward zero.
  const int vh = 101; // center_y = 50.0, half_y = 44.0
  int counts[101];
  memset(counts, 0, sizeof(counts));
  const int samples = 10000;
  for (int i = 0; i <= samples; i++) {
    double v = -1.0 + 2.0 * (double)i / (double)samples;
    int py = norm_to_py(v, vh);
    assert(py >= 0 && py < vh);
    counts[py]++;
  }
  // Center bin (50) and immediate neighbors (49, 51) must all have nearly
  // identical bin widths (~113 samples each), never 2x wider at center.
  int c49 = counts[49];
  int c50 = counts[50];
  int c51 = counts[51];
  assert(abs(c50 - c49) <= 4);
  assert(abs(c50 - c51) <= 4);
  assert(c49 == c51 || abs(c49 - c51) <= 2);
}

static void test_all_patterns_and_renderers(void) {
  const int wave_counts[] = {1, 5, 50, 100};
  const PatternKind pats[] = {PAT_CLASSIC,   PAT_HARMONIC, PAT_SILK, PAT_DNA,
                              PAT_LISSAJOUS, PAT_AURORA,   PAT_PULSE};
  const RenderMode modes[] = {RENDER_BRAILLE, RENDER_BLOCKS, RENDER_GLYPH};

  AppState app;
  memset(&app, 0, sizeof(app));
  app.cfg.fps = 60;
  app.cfg.speed_mult = 1.0;
  app.cfg.duration_sec = 5.0;
  app.sim_time = 1.25;
  app.elapsed_wall = 1.0;

  canvas_resize(&app.canvas, 32, 100, 8);

  for (int tc = 0; tc < 2; tc++) {
    app.use_truecolor = (tc == 0);
    for (int st = 0; st < 2; st++) {
      app.cfg.stars_enabled = (st == 1);
      app.cfg.hud_visible = (st == 1);
      for (size_t pi = 0; pi < sizeof(pats) / sizeof(pats[0]); pi++) {
        app.cfg.pattern = pats[pi];
        for (size_t mi = 0; mi < sizeof(modes) / sizeof(modes[0]); mi++) {
          app.cfg.render_mode = modes[mi];
          app.cfg.render_explicit = true;
          for (size_t wi = 0; wi < sizeof(wave_counts) / sizeof(wave_counts[0]);
               wi++) {
            app.cfg.num_waves = wave_counts[wi];
            render_waves(&app);
            size_t len = build_frame(&app, 2.0);
            assert(len > 100);
            assert(len < app.canvas.frame_cap);
            assert(is_valid_utf8(app.canvas.frame_buf, len));
          }
        }
      }
    }
  }

  app_destroy(&app);
}

static void test_resize_and_wide_glyph_safety(void) {
  const int sizes[][2] = {
      {4, 10}, {24, 80}, {25, 81}, {60, 200}, {10, 20}, {45, 160},
  };

  AppState app;
  memset(&app, 0, sizeof(app));
  app.cfg.fps = 60;
  app.cfg.speed_mult = 1.0;
  app.cfg.num_waves = 12;
  app.cfg.pattern = PAT_AUTO;
  app.cfg.render_mode = RENDER_GLYPH;
  app.cfg.glyph = "🌊";
  app.cfg.glyph_width = validate_glyph(app.cfg.glyph);
  assert(app.cfg.glyph_width == 2);
  app.cfg.stars_enabled = true;
  app.cfg.hud_visible = true;
  app.use_truecolor = true;
  app.sim_time = 0.75;

  for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
    canvas_resize(&app.canvas, sizes[i][0], sizes[i][1],
                  strlen(app.cfg.glyph));
    render_waves(&app);
    size_t len = build_frame(&app, 1.0);
    assert(len > 0 && len < app.canvas.frame_cap);
    assert(is_valid_utf8(app.canvas.frame_buf, len));
  }

  app_destroy(&app);
}

static void test_cli_parse_and_key_actions(void) {
  char *argv1[] = {(char *)"wave",    (char *)"-s", (char *)"2.5",
                   (char *)"-f",      (char *)"120", (char *)"-c",
                   (char *)"synthwave", (char *)"-n", (char *)"50",
                   (char *)"-p",      (char *)"silk", (char *)"-t",
                   (char *)"3.5",     (char *)"-z", (char *)"--stars",
                   (char *)"--hud",   (char *)"--256"};
  WaveConfig cfg = parse_args((int)(sizeof(argv1) / sizeof(argv1[0])), argv1);
  assert(fabs(cfg.speed_mult - 2.5) < 1e-9);
  assert(cfg.fps == 120);
  assert(cfg.num_waves == 50);
  assert(cfg.pattern == PAT_SILK);
  assert(fabs(cfg.duration_sec - 3.5) < 1e-9);
  assert(cfg.start_frozen);
  assert(cfg.stars_enabled);
  assert(cfg.hud_visible);
  assert(cfg.force_256);

  AppState app;
  memset(&app, 0, sizeof(app));
  app.cfg = cfg;
  handle_key_action(&app, 1.0, ' ');
  assert(app.paused);
  handle_key_action(&app, 1.1, '.');
  assert(app.sim_time > 0.0);
  handle_key_action(&app, 1.2, ',');
  assert(fabs(app.sim_time) < 1e-9);
  handle_key_action(&app, 1.3, '+');
  assert(app.cfg.speed_mult > 2.5);
  handle_key_action(&app, 1.4, '0');
  assert(fabs(app.cfg.speed_mult - DEFAULT_SPEED) < 1e-9);
  handle_key_action(&app, 1.5, ']');
  assert(app.cfg.num_waves == 55);
  handle_key_action(&app, 1.6, '[');
  assert(app.cfg.num_waves == 50);
  handle_key_action(&app, 1.7, 'c');
  handle_key_action(&app, 1.8, 'r');
  handle_key_action(&app, 1.9, 'p');
  handle_key_action(&app, 2.0, 'b');
  assert(!app.cfg.stars_enabled);
  handle_key_action(&app, 2.1, 'h');
  assert(!app.cfg.hud_visible);
}

int main(void) {
  printf("Running wavetux C unit tests...\n");
  RUN_TEST(test_number_parsing);
  RUN_TEST(test_utf8_and_glyph_validation);
  RUN_TEST(test_palettes_and_256);
  RUN_TEST(test_resolve_pattern_auto);
  RUN_TEST(test_midline_symmetry_no_flatspot);
  RUN_TEST(test_all_patterns_and_renderers);
  RUN_TEST(test_resize_and_wide_glyph_safety);
  RUN_TEST(test_cli_parse_and_key_actions);
  printf("All %d unit tests passed!\n", g_tests_run);
  return 0;
}
