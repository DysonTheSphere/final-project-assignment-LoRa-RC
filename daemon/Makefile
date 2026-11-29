CC ?= $(CROSS_COMPILE)gcc
CFLAGS ?= -g -Wall -Wextra -Werror
#CFLAGS += -DUSE_LORA_CHAR_DEVICE=1

default: all

all: lorad

lorad: lorad.c
	$(CC) $(CFLAGS) -o lorad lorad.c $(LDFLAGS) -lgpiod

clean:
	rm -f lorad *.o
