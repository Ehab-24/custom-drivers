# Kbuild part
ifneq ($(KERNELRELEASE),)
obj-m := eventlog.o
else

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)
CC_USER ?= cc
CFLAGS_USER ?= -O2 -Wall -Wextra -std=gnu11

all: module eventctl

module:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

eventctl: eventctl.c eventlog_uapi.h
	$(CC_USER) $(CFLAGS_USER) -o $@ eventctl.c

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	rm -f eventctl

load: module
	sudo insmod eventlog.ko $(ARGS)

unload:
	sudo rmmod eventlog

test: all
	sudo ./test.sh

.PHONY: all module clean load unload test
endif
