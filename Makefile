CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra
LDLIBS  := $(shell pkg-config --libs libavformat libavcodec libavutil libswresample alsa) -lm
CFLAGS  += $(shell pkg-config --cflags libavformat libavcodec libavutil libswresample alsa)

aphid: aphid.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f aphid

.PHONY: clean