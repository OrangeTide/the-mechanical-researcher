# Build the ejson demo and self-test.
# jsmn.h is header-only and compiled into ejson.o via JSMN_STATIC.

CC      ?= cc
CFLAGS  ?= -std=c99 -O2 -Wall -Wextra
# turn on diagnostic logging from the library with: make CPPFLAGS=-DEJSON_DEBUG
CPPFLAGS ?=

OBJ = ejson.o

all: ejson-demo ejson-test

ejson.o: ejson.c ejson.h jsmn.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ ejson.c

ejson-demo: main.c $(OBJ) ejson.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ main.c $(OBJ)

ejson-test: selftest.c $(OBJ) ejson.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ selftest.c $(OBJ)

check: ejson-test
	./ejson-test

run: ejson-demo
	./ejson-demo

clean:
	rm -f ejson-demo ejson-test $(OBJ)

.PHONY: all check run clean
