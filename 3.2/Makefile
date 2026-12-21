CC ?= gcc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -pthread
LDFLAGS ?= -pthread
TARGET ?= http_proxy

SRCS := main.c proxy.c http_util.c
OBJS := $(SRCS:.c=.o)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

run: $(TARGET)
	sudo ./$(TARGET) -p 80

test-port: $(TARGET)
	./$(TARGET) -p 8080 -w 16

help: $(TARGET)
	./$(TARGET) --help

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all run test-port help clean
