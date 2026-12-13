# DropKit build.
#   make            host build (tested on Linux) for unit tests and simulation
#   make qnx        QNX SDP 8.0 x86_64 target (source qnxsdp-env.sh first)
#   make qnx ARCH=aarch64le    ARM64 QNX targets (Raspberry Pi 4): expected to build, not tested by us
# SPDX-License-Identifier: Apache-2.0
ARCH   ?= x86_64
SRC_CORE = src/core/dk_plant.c src/core/dk_ctrl.c src/core/dk_stats.c src/core/dk_cmd.c
SRC_PLAT = src/app/dk_plat.c
APPS     = dropkitd dropkit-hwsim dropkit-wd dropkit-load dropkit-ctl test_core
CFLAGS  += -O2 -Wall -Wextra -std=gnu11 -Isrc/core -Isrc/app
HDRS     = $(wildcard src/core/*.h src/app/*.h)   # every binary rebuilds when a header changes

ifeq ($(TARGET),qnx)
  CC      = qcc -Vgcc_nto$(ARCH)
  OUT     = build/qnx-$(ARCH)
  LDLIBS  = -lm
else
  OUT     = build/host
  LDLIBS  = -lm -lpthread -lrt
endif

all: $(addprefix $(OUT)/,$(APPS))
ifeq ($(TARGET),qnx)
all: $(OUT)/dropkit-comm
endif

$(OUT):
	mkdir -p $@
$(OUT)/dropkitd:      src/app/dropkitd.c      $(SRC_CORE) $(SRC_PLAT) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)
$(OUT)/dropkit-hwsim: src/app/dropkit_hwsim.c $(SRC_CORE) $(SRC_PLAT) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)
$(OUT)/dropkit-comm:  src/app/dropkit_comm.c  $(SRC_PLAT) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)
$(OUT)/dropkit-ctl:   src/app/dropkit_ctl.c   $(SRC_PLAT) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)
$(OUT)/dropkit-wd:    src/app/dropkit_wd.c    $(SRC_PLAT) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)
$(OUT)/dropkit-load:  src/app/dropkit_load.c  $(SRC_PLAT) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)
$(OUT)/test_core:     tests/test_core.c       $(SRC_CORE) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

qnx:
	$(MAKE) TARGET=qnx ARCH=$(ARCH)
test: $(OUT)/test_core
	$(OUT)/test_core
clean:
	rm -rf build
.PHONY: all qnx test clean
