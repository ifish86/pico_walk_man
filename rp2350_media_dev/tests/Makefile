CC ?= gcc
CFLAGS := -std=c11 -Wall -Wextra -Werror -O1 -g -I../src
# cd_tone builds its sine table with sin() once at startup; that is the only
# use of math.h in the pure modules.
LDLIBS := -lm
PURE := ../src/cd_ring_math.c ../src/cd_audio.c ../src/cd_msf.c \
        ../src/cd_cdb.c ../src/cd_toc.c ../src/cd_sense.c ../src/cd_crc32.c ../src/cd_read.c \
        ../src/cd_tone.c ../src/cd_player.c \
        ../src/font5x7.c ../src/ssd1306_fb.c ../src/ui.c ../src/cd_text.c \
        ../src/sh1122_fb.c ../src/panel.c ../src/buttons.c ../src/cd_seek.c ../src/cd_c2.c \
        ../src/i2c_dev.c
TESTS := test_cd_ring_math test_cd_audio test_cd_msf test_cd_cdb test_cd_toc test_cd_sense test_cd_crc32 test_cd_read \
         test_cd_tone test_cd_player test_ssd1306_fb test_ui test_cd_text test_panel test_buttons test_cd_seek test_cd_c2 test_i2c_dev

.PHONY: all run clean
all: run

$(TESTS): %: %.c $(PURE) test_util.h
	@$(CC) $(CFLAGS) -o $@ $< $(PURE) $(LDLIBS)

# PYTESTS are host tools, tested with the interpreter rather than compiled.
PYTESTS = test_cdcmp.py

run: $(TESTS)
	@fail=0; for t in $(TESTS); do ./$$t || fail=1; done; \
	for t in $(PYTESTS); do \
	  out=`python3 ./$$t` || fail=1; echo "$$out" | tail -1; \
	done; \
	if [ $$fail -eq 0 ]; then echo "all host tests passed"; \
	else echo "HOST TESTS FAILED"; fi; exit $$fail

clean:
	@rm -f $(TESTS)
