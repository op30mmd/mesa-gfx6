CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra

all: libvkprofile.so

libvkprofile.so: vkprofile.c
	$(CC) $(CFLAGS) -fPIC -shared -o $@ $< -ldl -lpthread

clean:
	rm -f libvkprofile.so

.PHONY: all clean
