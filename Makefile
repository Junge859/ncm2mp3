CC ?= cc
CFLAGS ?= -O3 -std=c11 -Wall -Wextra -DNDEBUG
LDFLAGS ?=
PREFIX ?= /usr/local

SRC := src/main.c src/ncm.c src/aes.c src/tags.c
OBJ := $(SRC:.c=.o)
BIN := dist/ncm2mp3

UNAME_M := $(shell uname -m)
ifeq ($(UNAME_M),arm64)
  ARCHFLAGS := -mcpu=native
else
  ARCHFLAGS := -march=native
endif

.PHONY: all clean install test web app

all: $(BIN) web

$(BIN): $(OBJ)
	@mkdir -p dist
	$(CC) $(CFLAGS) $(ARCHFLAGS) -o $@ $(OBJ) $(LDFLAGS) -lpthread

src/%.o: src/%.c src/ncm.h src/aes.h src/tags.h
	$(CC) $(CFLAGS) $(ARCHFLAGS) -c $< -o $@

web:
	@mkdir -p dist
	cp web/index.html dist/ncm2mp3.html

app:
	./app/build.sh

test: $(BIN) web
	python3 tests/make_fixtures.py
	python3 tests/run_tests.py
	@echo "\nJS ↔ C 交叉验证:"
	node tests/js_core_test.cjs

clean:
	rm -f src/*.o $(BIN)

install: $(BIN) web
	install -m 0755 $(BIN) $(PREFIX)/bin/ncm2mp3
