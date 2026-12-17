<h1 align="center">wave</h1>

<p align="center">
  A fast, GPU-free terminal wave visualizer written in pure C.<br>
  High-DPI Braille &amp; Half-Block rendering · 6 wave geometries · 12 TrueColor palettes · live freeze &amp; timer controls.
</p>

<p align="center">
  <a href="#installation">Installation</a> · 
  <a href="#usage">Usage</a> · 
  <a href="#patterns">Patterns</a> · 
  <a href="#palettes">Palettes</a> · 
  <a href="#controls">Controls</a> · 
  <a href="#cli-reference">CLI Reference</a> · 
  <a href="#license">License</a>
</p>

<p align="center">
  <img src="assets/wave.png" alt="wave — terminal wave visualizer" width="700">
  <img src="assets/wavecli.png" alt="wave — wave rendering preview">
</p>

---

## Demo

https://github.com/user-attachments/assets/waveshowcase.mp4

> You can find the demo video locally at [`assets/waveshowcase.mp4`](assets/waveshowcase.mp4).

---

## Features

- **High-DPI Sub-Cell Rendering** — `braille` (`2×4` dots per cell with energy-weighted caustic glow) and `blocks` (`1×2` half-blocks), plus a depth-buffered `glyph` engine.
- **Preserves Terminal Transparency** — Empty cells keep your terminal's native background/blur intact.
- **6 Mathematical Wave Geometries** — `harmonic`, `silk`, `dna`, `lissajous`, `aurora`, and `pulse`, with smart `auto` mode that morphs high wave counts (`-n 50`) into a sculpted 3D silk ribbon instead of noisy overlap.
- **24-bit TrueColor + 12 Palettes** — Smooth anti-aliased gradients with `--256` fallback when needed.
- **Interactive Controls, Freeze & Timer** — Freeze/unfreeze, single-step frames, cycle patterns/palettes/renderers live, or auto-exit/freeze with `-t` / `-z` / `--snapshot`.
- **Flicker-Free & Signal-Safe** — Synchronized terminal updates (`\033[?2026h/l`), alternate screen buffer, SGR state elision, `SIGWINCH` resize, and `SIGTSTP` suspend/resume.
- **Zero Memory Leaks** — Verified under AddressSanitizer, UndefinedBehaviorSanitizer, and LeakSanitizer (`make test`).

---

## Installation

### Prerequisites

- GCC or Clang (C11 or later)
- `make`
- A terminal with UTF-8 and TrueColor (or 256-color) support

### Build

```bash
git clone https://github.com/OpalAayan/wavecli.git
cd wavecli
make
```

This produces the `wave` binary in the project root.

### Test (ASan + UBSan + LSan)

```bash
make test
```

### Install system-wide (optional)

```bash
sudo make install          # installs to /usr/local/bin
```

To change the install prefix:

```bash
sudo make install PREFIX=/usr
```

### Uninstall

```bash
sudo make uninstall
```

---

## Usage

```bash
./wave                                  # run with defaults (Braille, harmonic)
./wave -p classic                       # original v1.0 chunky glyph wave style (alias: old-dna)
./wave -n 50                            # 50 waves -> auto 3D twisted silk ribbon!
./wave -p dna -c synthwave              # twin helix with moving base-pair rungs
./wave -p lissajous -n 25 -c catppuccin # rotating 3D harmonic torus knot
./wave -p aurora --stars                # northern lights + twinkling starfield
./wave -t 10                            # auto-stop cleanly after 10 seconds
./wave -t 3 -z                          # animate 3s then freeze for inspection
./wave --snapshot -n 50                 # print one static frame and exit
```

---

## Patterns

| Pattern | Description |
|:---|:---|
| `auto` | `harmonic` for ≤8 waves, `silk` 3D ribbon for ≥9 waves (default) |
| `classic` | Original v1.0 chunky glyph waves (`█▓░●◆╳◈▪⬡✦`, aliases: `old-dna`, `old`, `retro`, `v1`) |
| `harmonic` | Interfering sine choirs with braided high-density bands |
| `silk` | 3D twisting parametric ribbon with caustic folds (`-n 20..100`) |
| `dna` | Twin opposing helical cables with moving base-pair rungs |
| `lissajous` | Closed morphing 3D toroidal harmonic knots |
| `aurora` | Vertically stratified northern-lights curtains |
| `pulse` | Gaussian-windowed standing & traveling wavepackets |

---

## Palettes

| Palette | Description |
|:---|:---|
| `rainbow` | Full spectrum color cycling (default) |
| `dracula` | Violet-pink dark theme |
| `ocean` | Deep aquatic cyan-blue |
| `fire` | Molten amber-crimson |
| `pastel` | Soft luminous tones |
| `neon` | Electric high-contrast |
| `aurora` | Emerald-violet northern lights |
| `matrix` | Phosphor emerald green |
| `catppuccin` | Catppuccin Mocha pastel accents |
| `synthwave` | Retro magenta-ultraviolet-cyan |
| `sunset` | Coral, rose & warm gold |
| `ice` | Glacier cyan & crystalline blue |

---

## Controls

| Key | Action |
|:---|:---|
| `Space` | Freeze / Resume animation |
| `.` / `,` or `→` / `←` | Step forward / backward 1 frame |
| `+` / `-` or `↑` / `↓` | Speed up / slow down (`0` resets to `1.0x`) |
| `]` / `[` | Add / remove waves |
| `Tab` / `p` (`P`) | Cycle next (previous) pattern |
| `c` (`C`) | Cycle next (previous) palette |
| `r` | Cycle renderer (`braille` → `blocks` → `glyph`) |
| `b` | Toggle persistent twinkling starfield |
| `h` / `?` | Toggle status HUD bar |
| `q` / `Esc` / `Ctrl+C` | Quit and restore terminal cleanly |

---

## CLI Reference

```
USAGE
  $ wave [OPTIONS]

OPTIONS
  -s, --speed   <float>  Speed multiplier (0.05-20)     [default: 1.0]
  -f, --fps     <int>    Target FPS (1-240)             [default: 60]
  -c, --color   <name>   Color palette                  [default: rainbow]
  -p, --pattern <name>   Wave geometry                  [default: auto]
  -r, --render  <mode>   braille | blocks | glyph       [default: braille]
  -g, --char    <str>    Custom glyph (sets glyph mode) [default: auto]
  -n, --waves   <int>    Number of waves (1-100)        [default: 5]
  -t, --time    <float>  Auto-stop after N seconds      [default: infinite]
  -z, --freeze           Start frozen (or freeze at -t) [default: off]
      --snapshot         Print one static frame & exit
      --stars            Enable twinkling starfield
      --hud              Show status bar
      --256              Force 256-color fallback
  -v, --version          Print version
  -h, --help             Show help with palette preview
```

---

## Makefile Targets

| Target | Description |
|:---|:---|
| `make` | Build optimized release binary |
| `make debug` | Build with AddressSanitizer + UBSan |
| `make test` | Run C unit tests + PTY E2E tests under ASan + UBSan + LSan |
| `make install` | Install to `$PREFIX/bin` (default `/usr/local`) |
| `make uninstall` | Remove installed binary |
| `make clean` | Remove build & test artifacts |
| `make format` | Format source with `clang-format` |

---

## License
<sub> MIT License — Copyright (c) 2026 **Aayan~** </sub>

---
<div align="center">

### 🎔 Made with love by [OpalAayan](mailto:YougurtMyFace@proton.me)


## Star History

[![Star History Chart](https://api.star-history.com/svg?repos=OpalAayan/wavecli&type=date&legend=top-left)](https://www.star-history.com/#OpalAayan/wavecli&type=date&legend=top-left)

<p align="center"><img src="https://raw.githubusercontent.com/catppuccin/catppuccin/main/assets/footers/gray0_ctp_on_line.svg?sanitize=true" /></p>

</div>
