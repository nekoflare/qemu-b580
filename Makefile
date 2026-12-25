# An Intel Arc B580 for QEMU. `make`: ./b580; `make test`; `make SAN=1 test`: the same with clang's sanitizers, as ./b580-san.
CC = clang
CFLAGS = -O2 -g -pipe
WARN = -std=gnu17 -Wall -Wextra -Wshadow -Wvla -Wno-unused-parameter
LDLIBS = -lm -lpthread
ifdef SAN
O = obj-san
B580 = b580-san
CFLAGS += -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer
else
O = obj
B580 = b580
endif
# The window is SDL3's, if it's installed: only src/window.c has to do with that, and its test.
ifeq ($(shell pkg-config --exists sdl3 && echo yes),yes)
$(O)/window.o $(O)/tests/input.o: CFLAGS += -DHAVE_SDL3 $(shell pkg-config --cflags sdl3)
LDLIBS += $(shell pkg-config --libs sdl3)
endif
OBJ = $(patsubst src/%.c,$(O)/%.o,$(wildcard src/*.c))
# A test is tests/NAME.c, or tests/NAME.test.sh, which may run $T/NAME; or both. One in C has the client (client.h), and of
# the card's own parts what it uses.
TESTS = $(patsubst tests/%.c,$(O)/tests/%,$(filter-out tests/client.c tests/gpu_math.c,$(wildcard tests/*.c)))
# Some of them once more, with their shaders looked at in two ways: tests/closely.c.
TESTS += $(patsubst %,$(O)/tests/closely-%,eu render_replay)
TESTS += $(O)/tests/gpu_math-render_replay

$(B580): $(OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(O)/%.o: src/%.c Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(WARN) -MMD -MP -c -o $@ $<
$(O)/tests/%.o: tests/%.c Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(WARN) -MMD -MP -c -o $@ $<
$(O)/parts.a: $(filter-out $(O)/main.o,$(OBJ))
	@rm -f $@
	ar rcs $@ $^
$(O)/tests/%: $(O)/tests/%.o $(O)/tests/client.o $(O)/parts.a
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(O)/tests/closely-%: $(O)/tests/%.o $(O)/tests/closely.o $(O)/tests/client.o $(O)/parts.a
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
# And some whose math unit is the host's GPU's, by $MATH: tests/gpu_math.c.
$(O)/tests/gpu_math-%: $(O)/tests/%.o $(O)/tests/gpu_math.o $(O)/tests/client.o $(O)/parts.a
	$(CC) $(CFLAGS) -Wl,--wrap=eu_math16,--wrap=eu_math,--wrap=gpu_sampling_of -o $@ $^ $(LDLIBS)
.PRECIOUS: $(O)/tests/%.o
clean:
	rm -rf obj obj-san b580 b580-san rom/b580.rom
# (What the card's parts make once is never given back, which isn't a leak: tests/fuzz.c sees to it that it doesn't grow.)
test: $(B580) $(TESTS)
	@mkdir -p tmp
	@export B580=./$(B580) T=$(O)/tests ASAN_OPTIONS=detect_leaks=0; for t in $(sort $(basename $(basename $(wildcard tests/*.test.sh))) $(filter-out tests/client tests/gpu_math,$(basename $(wildcard tests/*.c)))); do \
	  echo "-- $$t"; if [ -e $$t.test.sh ]; then bash $$t.test.sh; else $$T/$${t#tests/}; fi || exit 1; done
include rom/rom.mk
docs/messages.md: src/explain.c | b580
	./b580 --messages > $@
.PHONY: clean test
-include $(OBJ:.o=.d) $(TESTS:=.d) $(O)/tests/client.d
