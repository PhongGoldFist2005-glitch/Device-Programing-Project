obj-m := sbpipe.o

KERNEL_DIR ?= $(abspath ..)

.PHONY: all clean

all:
	$(MAKE) -C "$(KERNEL_DIR)" M="$(CURDIR)" W=1 modules

clean:
	$(MAKE) -C "$(KERNEL_DIR)" M="$(CURDIR)" clean
