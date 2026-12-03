ifneq ($(KERNELRELEASE),)
obj-m += q3_drv.o
else
KDIR ?= /lib/modules/$(shell uname -r)/build
ARCH ?= arm64
CROSS_COMPILE ?=
APP_CC ?= $(CROSS_COMPILE)gcc
CFLAGS ?= -O2 -g -std=c11 -Wall -Wextra -Werror -ffp-contract=off
.PHONY: all app module overlay
# Native board defaults: build every deployment artifact without extra variables.
all: module app overlay
app: build/q3_test
build:
	mkdir -p $@
build/q3_test: q3_test.c q3_hal.c q3_reference.c q3_hal.h q3_abi.h | build
	$(APP_CC) $(CFLAGS) q3_test.c q3_hal.c q3_reference.c -lm -o $@
module:
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) modules
overlay: | build
	dtc -@ -I dts -O dtb -o build/gemv-q3.dtbo gemv-q3.dtso
endif
