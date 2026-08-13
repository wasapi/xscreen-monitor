CC = gcc
CFLAGS = -O2 -Wall -Wextra
LDLIBS = -lX11 -lXrandr

TARGET = xscreen-monitor
PREFIX ?= $(HOME)/.local
BINDIR = $(PREFIX)/bin

.PHONY: all build install clean

all: build

build: $(TARGET)

$(TARGET): xscreen-monitor.c
	$(CC) $(CFLAGS) $< -o $@ $(LDLIBS)

install: $(TARGET)
	install -d $(BINDIR)
	install -m 755 $(TARGET) $(BINDIR)/$(TARGET)

clean:
	rm -f $(TARGET)
