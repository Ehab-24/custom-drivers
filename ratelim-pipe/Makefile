# SPDX-License-Identifier: GPL-2.0
obj-m := throttled.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

CFLAGS_USER := -O2 -Wall -Wextra -std=gnu11
TOOLS := throttlectl thrbench

all: module tools

module:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

tools: $(TOOLS)

throttlectl: throttlectl.c throttled_uapi.h
	$(CC) $(CFLAGS_USER) -o $@ $<

thrbench: thrbench.c throttled_uapi.h
	$(CC) $(CFLAGS_USER) -o $@ $<

load: module
	sudo insmod throttled.ko $(ARGS)

unload:
	sudo rmmod throttled

test: all
	./test.sh

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	rm -f $(TOOLS)

.PHONY: all module tools load unload test clean
