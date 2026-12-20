obj-m := nb9_driver.o

nb9_driver-y := main.o mem.o hwbp.o hide.o gyro.o touch.o

KDIR ?= $(abspath $(CURDIR)/../../kernel)
OUT  ?= $(KDIR)
CLANG_DIR ?= $(KDIR)/clang-r596125

ifneq ($(OUT),$(KDIR))
    O_ARG := O=$(OUT)
endif

all:
	PATH="$(CLANG_DIR)/bin:$$PATH" $(MAKE) -C $(KDIR) M=$(CURDIR) $(O_ARG) ARCH=arm64 LLVM=1 \
		DEPMOD=depmod DTC_EXT=/usr/bin/dtc \
		CLANG_LTO_FULL=1 CLANG_BOLT=1 CLANG_PGO=1 CLANG_MLGO=1 modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(O_ARG) ARCH=arm64 LLVM=1 clean
