# Makefile for sbpipe kernel module and fault-injection variant
obj-m += sbpipe.o
obj-m += sbpipe_buggy.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

.PHONY: all clean

all:
	$(MAKE) -C $(KDIR) M=$(PWD) CC=x86_64-linux-gnu-gcc modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
