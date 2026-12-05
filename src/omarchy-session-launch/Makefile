CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -Werror
LDLIBS := -lsystemd

all: omarchy-session-launch

omarchy-session-launch: omarchy-session-launch.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f omarchy-session-launch

.PHONY: all clean
