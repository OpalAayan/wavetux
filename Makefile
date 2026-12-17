CC        = gcc
CFLAGS    = -std=c11 -O2 -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes -Wformat=2 -Wvla
SAN_FLAGS = -std=c11 -g -O1 -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes -Wformat=2 -Wvla -Werror -fsanitize=address,undefined
LDFLAGS   = -lm
TARGET    = wave
PREFIX   ?= /usr/local

# ── Default release target ───────────────────────────────────────────
$(TARGET): wave.c
	rm -f $(TARGET)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

# ── Debug build with sanitizers ──────────────────────────────────────
debug: wave.c
	rm -f $(TARGET)
	$(CC) $(SAN_FLAGS) -o $(TARGET) $< $(LDFLAGS)

# ── Unit + E2E test suite (ASan + UBSan + LSan) ──────────────────────
test: wave.c tests/test_wave.c tests/test_e2e.py
	$(CC) $(SAN_FLAGS) -DWAVE_TEST -o tests/test_wave tests/test_wave.c $(LDFLAGS)
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ./tests/test_wave
	$(CC) $(SAN_FLAGS) -o wave_san wave.c $(LDFLAGS)
	python3 tests/test_e2e.py ./wave_san
	rm -f tests/test_wave wave_san

# ── Install / Uninstall ──────────────────────────────────────────────
install: $(TARGET)
	install -Dm755 $(TARGET) $(PREFIX)/bin/$(TARGET)

uninstall:
	rm -f $(PREFIX)/bin/$(TARGET)

# ── Housekeeping ─────────────────────────────────────────────────────
clean:
	rm -f $(TARGET) wave_san tests/test_wave

format:
	clang-format -i wave.c tests/test_wave.c

.PHONY: clean debug test install uninstall format
