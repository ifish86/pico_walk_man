CC ?= gcc
CFLAGS := -std=c11 -Wall -Wextra -Werror -O1 -g -I../src
PURE := ../src/cd_ring_math.c ../src/cd_audio.c ../src/cd_msf.c \
        ../src/cd_cdb.c ../src/cd_toc.c ../src/cd_sense.c
TESTS := test_cd_ring_math test_cd_audio test_cd_msf test_cd_cdb test_cd_toc test_cd_sense

.PHONY: all run clean
all: run

$(TESTS): %: %.c $(PURE) test_util.h
	@$(CC) $(CFLAGS) -o $@ $< $(PURE)

run: $(TESTS)
	@fail=0; for t in $(TESTS); do ./$$t || fail=1; done; \
	if [ $$fail -eq 0 ]; then echo "all host tests passed"; \
	else echo "HOST TESTS FAILED"; fi; exit $$fail

clean:
	@rm -f $(TESTS)
