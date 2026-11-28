# TickWarden - build for QNX 8.0 with the SDP toolchain (qcc).
#   source ~/qnx800/qnxsdp-env.sh && make            # x86_64 (QEMU)
#   make ARCH=aarch64le                              # e.g. Raspberry Pi 5
ARCH    ?= x86_64
QCC     ?= qcc
VARIANT  = $(if $(filter aarch64le,$(ARCH)),gcc_ntoaarch64le,gcc_nto$(ARCH))
CFLAGS  ?= -O2 -g -Wall -Wextra -Wno-unused-parameter
CFLAGS  += -V$(VARIANT) -std=gnu11 -Iinclude
LDFLAGS += -V$(VARIANT)
OUT      = build/$(ARCH)

BINS = tickwardend ctrl_loop cpu_hog twtop twbridge

all: $(addprefix $(OUT)/,$(BINS))

$(OUT):
	mkdir -p $@

$(OUT)/libtw.o: src/libtw.c include/tickwarden.h | $(OUT)
	$(QCC) $(CFLAGS) -c $< -o $@

$(OUT)/tickwardend: src/tickwardend.c include/tickwarden.h | $(OUT)
	$(QCC) $(CFLAGS) $< -o $@ $(LDFLAGS)

$(OUT)/ctrl_loop: src/ctrl_loop.c $(OUT)/libtw.o | $(OUT)
	$(QCC) $(CFLAGS) $< $(OUT)/libtw.o -o $@ $(LDFLAGS) -lm

$(OUT)/cpu_hog: src/cpu_hog.c | $(OUT)
	$(QCC) $(CFLAGS) $< -o $@ $(LDFLAGS)

$(OUT)/twtop: src/twtop.c $(OUT)/libtw.o | $(OUT)
	$(QCC) $(CFLAGS) $< $(OUT)/libtw.o -o $@ $(LDFLAGS)

$(OUT)/twbridge: src/twbridge.c | $(OUT)
	$(QCC) $(CFLAGS) $< -o $@ $(LDFLAGS) -lsocket

clean:
	rm -rf build

.PHONY: all clean
