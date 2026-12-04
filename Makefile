CC = gcc
CFLAGS = -std=gnu99 -Wall -Wextra -Werror -pthread -O2

TARGET = nfsd
SRCS = main.c nfsd.c
OBJS = $(SRCS:.c=.o)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS)

%.o: %.c nfsd.h
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all clean