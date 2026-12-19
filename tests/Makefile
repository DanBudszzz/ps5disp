CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -Werror -std=c11 -I../common

all: test_proto
	./test_proto

test_proto: test_proto.c ../common/ps5disp_proto.h
	$(CC) $(CFLAGS) -o $@ test_proto.c

clean:
	rm -f test_proto

.PHONY: all clean
