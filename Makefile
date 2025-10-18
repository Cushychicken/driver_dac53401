# Minimal Kbuild-style Makefile for an external module
# Works with Buildroot's kernel-module.mk and also via plain `make -C /lib/modules/$(uname -r)/build M=$PWD`

obj-m += dac53401.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

# For Buildroot, add a package using linux-module infra that points to this dir or a tarball.
