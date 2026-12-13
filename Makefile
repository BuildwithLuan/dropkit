# DropKit build.
#   make            host build (Linux/macOS) for unit tests and simulation
#   make qnx        QNX SDP 8.0 x86_64 target (source qnxsdp-env.sh first)
#   make qnx ARCH=aarch64le    Raspberry Pi 4 / other ARM64 QNX targets
# SPDX-License-Identifier: Apache-2.0
ARCH   ?= x86_64
SRC_CORE = src/core/dk_plant.c src/core/dk_ctrl.c src/core/dk_stats.c src/core/dk_cmd.c
SRC_PLAT = src/app/dk_plat.c
APPS     = dropkitd dropkit-hwsim dropkit-wd dropkit-load dropkit-ctl test_core
CFLAGS  += -O2 -Wall -Wextra -std=gnu11 -Isrc/core -Isrc/app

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
$(OUT)/dropkitd:      src/app/dropkitd.c      $(SRC_CORE) $(SRC_PLAT) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(OUT)/dropkit-hwsim: src/app/dropkit_hwsim.c $(SRC_CORE) $(SRC_PLAT) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(OUT)/dropkit-comm:  src/app/dropkit_comm.c  $(SRC_PLAT) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(OUT)/dropkit-ctl:   src/app/dropkit_ctl.c   $(SRC_PLAT) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(OUT)/dropkit-wd:    src/app/dropkit_wd.c    $(SRC_PLAT) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(OUT)/dropkit-load:  src/app/dropkit_load.c  $(SRC_PLAT) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(OUT)/test_core:     tests/test_core.c       $(SRC_CORE) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

qnx:
	$(MAKE) TARGET=qnx ARCH=$(ARCH)
test: $(OUT)/test_core
	$(OUT)/test_core
clean:
	rm -rf build
.PHONY: all qnx test clean
