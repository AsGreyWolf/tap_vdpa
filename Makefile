obj-m += tap_vdpa.o

KDIR ?= /lib/modules/$(shell uname -r)/build
CC ?= cc
CFLAGS_HELPER ?= -O2 -Wall -Wextra -Werror

.PHONY: all module helper clean

all: module

module:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

helper: tap-vdpa-attach

tap-vdpa-attach: tools/tap-vdpa-attach.c tap_vdpa_uapi.h
	$(CC) $(CFLAGS_HELPER) -o $@ tools/tap-vdpa-attach.c

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	$(RM) tap-vdpa-attach
