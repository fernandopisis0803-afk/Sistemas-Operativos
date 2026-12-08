CC = gcc
CFLAGS = -std=c11 -Wall -Wextra -Wpedantic -O2

all: vfs

vfs: vfs.c
	$(CC) $(CFLAGS) -o vfs vfs.c

clean:
	rm -f vfs

.PHONY: all clean
