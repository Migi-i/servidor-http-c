CC = gcc
CFLAGS = -std=c11 -Wall -Wextra -Wpedantic -O2 -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE
SRC = src/main.c src/server.c src/http.c src/mime.c
BIN = build/servidor
PORT ?= 8080

.PHONY: build run test clean

build: $(BIN)

$(BIN): $(SRC) src/server.h src/http.h src/mime.h
	mkdir -p build
	$(CC) $(CFLAGS) -o $(BIN) $(SRC) -lz -pthread -lssl -lcrypto

run: build
	./$(BIN) --port $(PORT) --root www

test: build
	bash tests/test.sh

clean:
	rm -rf build
