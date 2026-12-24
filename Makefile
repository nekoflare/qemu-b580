# An Intel Arc B580 for QEMU. `make`: ./b580; `make test`.
CC = clang
CFLAGS = -O2 -g -pipe
WARN = -std=gnu17 -Wall -Wextra -Wshadow -Wvla -Wno-unused-parameter
OBJ = $(patsubst src/%.c,obj/%.o,$(wildcard src/*.c))

b580: $(OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
obj/%.o: src/%.c Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(WARN) -MMD -c -o $@ $<
clean:
	rm -rf obj b580
.PHONY: clean
-include $(OBJ:.o=.d)
test: b580
	@for t in $(wildcard tests/*.test.sh); do echo "-- $$t"; bash $$t || exit 1; done
.PHONY: test
