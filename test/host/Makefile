# Host unit tests for the pure protocol code (no ESP-IDF needed).
CC      ?= cc
CFLAGS  ?= -std=c11 -Wall -Wextra -Werror -Wshadow -O1 -g -fno-omit-frame-pointer
SAN     ?= -fsanitize=address,undefined -fno-sanitize-recover=all
SRC_DIR := ../../components/w5500_native/src

all: run

test_proto: test_proto.c $(SRC_DIR)/w5500_proto.c $(SRC_DIR)/w5500_proto.h
	$(CC) $(CFLAGS) $(SAN) -I$(SRC_DIR) test_proto.c $(SRC_DIR)/w5500_proto.c -o $@

run: test_proto
	./test_proto

clean:
	rm -f test_proto

.PHONY: all run clean
