CC      = gcc
PKGS    = gstreamer-1.0
CFLAGS  = -Wall -Wextra -O2 $(shell pkg-config --cflags $(PKGS))
LIBS    = $(shell pkg-config --libs $(PKGS))

all: transmissor_tee receptor_tee

transmissor_tee: transmissor_tee.c
	$(CC) $(CFLAGS) $< -o $@ $(LIBS)

receptor_tee: receptor_tee.c
	$(CC) $(CFLAGS) $< -o $@ $(LIBS)

clean:
	rm -f transmissor_tee receptor_tee *.exe

.PHONY: all clean
