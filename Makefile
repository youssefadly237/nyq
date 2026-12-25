CFLAGS   ?= -O2 -g
CFLAGS   += -Wall -Wextra -std=c11
CPPFLAGS += -D_GNU_SOURCE $(shell pkg-config --cflags libpipewire-0.3 libcjson)
LDLIBS   += -lm $(shell pkg-config --libs libpipewire-0.3 libcjson) -lsystemd -lpthread

SRC = main.c util.c pw.c mpris.c mpris-fallback.c sock.c pw-tracker.c player-tracker.c requests.c snapshot.c server.c format.c
HDR = util.h pw.h mpris.h mpris-internal.h sock.h daemon.h daemon-internal.h format.h
OBJ = $(SRC:.c=.o)
DEP = $(OBJ:.o=.d)
BIN = nyq
FMT = clang-format

.PHONY: all clean lint format check compdb

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<

-include $(DEP)

clean:
	rm -f $(OBJ) $(DEP) $(BIN)

lint:
	$(FMT) --dry-run --Werror $(SRC) $(HDR)

format:
	$(FMT) -i $(SRC) $(HDR)

check: lint all

compdb:
	bear -- $(MAKE) --always-make
