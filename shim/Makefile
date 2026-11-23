# marble-shim (M0-M3 bring-up pages, M5 XNU loader)
#
#   make                      phone image, header v4: out/marble/marble-shim-v4.img
#                             (ABL takes the DTB from the phone's vendor_boot)
#   make HDR=2 DTB=<dtb>      phone image, header v2 with our own DTB: out/marble/marble-shim-v2.img
#   make BOARD=qemu           QEMU build:  out/qemu/Image
#   make qemu-run PAGE=N      boot the QEMU build on page N, dump the framebuffer to out/qemu/page-N.png
#   make CMDLINE="shim.hold=1"  extra cmdline for the phone image (shim.hold=1, shim.page=N, shim.mdp=1)

BOARD     ?= marble
LLVM      ?= $(shell brew --prefix llvm 2>/dev/null || echo /usr)/bin
LLD       ?= $(shell brew --prefix lld 2>/dev/null || echo /usr)/bin
CC        := $(LLVM)/clang
OBJCOPY   := $(LLVM)/llvm-objcopy
READELF   := $(LLVM)/llvm-readelf
NM        := $(LLVM)/llvm-nm
LD        := $(LLD)/ld.lld
PYTHON    ?= python3

OUT       := out/$(BOARD)
QEMU_FB_BASE ?= 0x9c000000
BOARD_DEF := $(if $(filter qemu,$(BOARD)),-DBOARD_QEMU -DQEMU_FB=$(QEMU_FB_BASE)UL,-DBOARD_MARBLE)

CFLAGS := --target=aarch64-none-elf -march=armv8-a -O2 -std=gnu11 \
	-ffreestanding -fno-builtin -nostdlib -fno-pic -fno-pie -fno-jump-tables -fno-strict-aliasing \
	-mgeneral-regs-only -mstrict-align -fno-stack-protector \
	-fno-asynchronous-unwind-tables -fno-unwind-tables \
	-Wall -Wextra -Werror $(BOARD_DEF)

SRCS := start.S main.c console.c fdt.c smp.c gic.c loader.c ufs.c usb.c zap.c libc.c
OBJS := $(patsubst %,$(OUT)/%.o,$(basename $(SRCS)))

# M5a test kernel (tk.c): a stand-in for XNU, packed as a payload in the ramdisk.
TK_OBJS := $(OUT)/start.o $(OUT)/tk.o $(OUT)/console.o $(OUT)/libc.o
ifeq ($(BOARD),qemu)
TK_PHYS   ?= 0x100000000
TK_MEM    ?= 0x100000000
TK_PREFIX ?= 13
else
TK_PHYS   ?= 0x840000000
TK_MEM    ?= 0x140000000
TK_PREFIX ?= 0
endif
TK_CMDLINE ?= tk.hold=1

# Phone boot image. v4: DTB from the phone's vendor_boot (design plan B, needs
# no extraction). v2: DTB inside the image (plan A, ios-sweet layout).
HDR       ?= 4
DTB       ?=
CMDLINE   ?=
OS_VER    ?= 15.0.0
OS_PATCH  ?= 2035-06

.PHONY: zaptest gptwrite gptrestore all clean qemu-run qemu-tk tk check FORCE

ifeq ($(BOARD),qemu)
all: $(OUT)/Image
else
all: $(OUT)/marble-shim-v$(HDR).img
endif

$(OUT)/%.o: %.c board.h console.h fdt.h shim.h payload.h | $(OUT)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/%.o: %.S | $(OUT)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT):
	mkdir -p $@

# No absolute relocations outside the Image header: the code must run at any address.
CHECK_OBJS = $(filter-out $(OUT)/start.o,$(sort $(OBJS) $(TK_OBJS)))
check: $(OBJS) $(TK_OBJS)
	@n=$$($(READELF) -r $(CHECK_OBJS) | grep -c R_AARCH64_ABS64 || true); \
	if [ "$$n" != 0 ]; then echo "error: $$n absolute relocations in C objects" >&2; \
		$(READELF) -r $(CHECK_OBJS) | grep ABS64 >&2; exit 1; fi

$(OUT)/shim.elf: $(OBJS) shim.ld check
	$(LD) -T shim.ld -nostdlib -static --no-dynamic-linker --build-id=none -o $@ $(OBJS)

$(OUT)/tk.elf: $(TK_OBJS) shim.ld check
	$(LD) -T shim.ld -nostdlib -static --no-dynamic-linker --build-id=none -o $@ $(TK_OBJS)

$(OUT)/tk.Image: $(OUT)/tk.elf
	$(OBJCOPY) -O binary $< $@
	@size=$$($(NM) $< | awk '$$3=="_end"{print $$1}'); \
	$(PYTHON) -c "import sys;f=open(sys.argv[1],'r+b');f.truncate(int(sys.argv[2],16))" $@ $$size

$(OUT)/tk-payload.bin: $(OUT)/tk.Image ../tools/mkpayload_tk.py FORCE
	$(PYTHON) -I ../tools/mkpayload_tk.py $< $@ --phys-base $(TK_PHYS) --mem-size $(TK_MEM) \
		--prefix $(TK_PREFIX) --cmdline "$(TK_CMDLINE)"

# Shim + tk payload in the ramdisk (header v4): the shim goes straight to page 5 and jumps to tk.
tk: $(OUT)/marble-shim-tk-v4.img
$(OUT)/marble-shim-tk-v4.img: $(OUT)/Image $(OUT)/tk-payload.bin ../tools/mkbootimg_shim.py FORCE
	$(PYTHON) -I ../tools/mkbootimg_shim.py --header-version 4 --kernel $(OUT)/Image \
		--ramdisk $(OUT)/tk-payload.bin --cmdline "$(CMDLINE)" \
		--os-version $(OS_VER) --os-patch-level $(OS_PATCH) -o $@

# LUN-0 GPT replacement (docs/gpt-plan.md step 3). The initrd is a MARBLGPT blob
# from tools/gpt_marble.py pack: the shim writes only if the disk holds GPT_FROM.
#   make gptwrite     GPT_FROM (backup) -> GPT_TO (new layout)
#   make gptrestore   GPT_TO -> GPT_FROM (undo)
#   make gptwrite GPT_MODE=dry   every check, list the writes, write nothing
# UFS write path check first: make CMDLINE="shim.usb=1 shim.writetest=cust"
GPT_FROM ?= ../build-local/backup/lun0-gpt
GPT_TO   ?= ../build-local/gpt-new
GPT_MODE ?= yes
gptwrite: $(OUT)/marble-shim-gptwrite-v4.img
gptrestore: $(OUT)/marble-shim-gptrestore-v4.img
$(OUT)/gptwrite.bin: ../tools/gpt_marble.py FORCE | $(OUT)
	$(PYTHON) -I ../tools/gpt_marble.py pack $(GPT_FROM) $(GPT_TO) $@
$(OUT)/gptrestore.bin: ../tools/gpt_marble.py FORCE | $(OUT)
	$(PYTHON) -I ../tools/gpt_marble.py pack $(GPT_TO) $(GPT_FROM) $@
$(OUT)/marble-shim-gpt%-v4.img: $(OUT)/Image $(OUT)/gpt%.bin ../tools/mkbootimg_shim.py FORCE
	$(PYTHON) -I ../tools/mkbootimg_shim.py --header-version 4 --kernel $(OUT)/Image \
		--ramdisk $(OUT)/gpt$*.bin --cmdline "shim.usb=1 shim.gptwrite=$(GPT_MODE)" \
		--os-version $(OS_VER) --os-patch-level $(OS_PATCH) -o $@

# GPU zap shader through TrustZone (docs/gpu-plan.md G1). Firmware from the
# phone's vendor (build-local/fw/gpu, not redistributable): out/marble/marble-shim-zaptest-v4.img
ZAP_FW ?= ../build-local/fw/gpu/a730_zap
zaptest: $(OUT)/marble-shim-zaptest-v4.img
$(OUT)/zap.bin: ../tools/zapblob.py FORCE | $(OUT)
	$(PYTHON) -I ../tools/zapblob.py $(ZAP_FW) $@
$(OUT)/marble-shim-zaptest-v4.img: $(OUT)/Image $(OUT)/zap.bin ../tools/mkbootimg_shim.py FORCE
	$(PYTHON) -I ../tools/mkbootimg_shim.py --header-version 4 --kernel $(OUT)/Image \
		--ramdisk $(OUT)/zap.bin --cmdline "shim.usb=1 shim.zaptest=yes" \
		--os-version $(OS_VER) --os-patch-level $(OS_PATCH) -o $@

# Flat binary padded to image_size (= _end) so .bss and the stack are real zero bytes.
$(OUT)/Image: $(OUT)/shim.elf
	$(OBJCOPY) -O binary $< $@
	@size=$$($(NM) $< | awk '$$3=="_end"{print $$1}'); \
	$(PYTHON) -c "import sys;f=open(sys.argv[1],'r+b');f.truncate(int(sys.argv[2],16))" $@ $$size; \
	ls -l $@

$(OUT)/marble-shim-v4.img: $(OUT)/Image ../tools/mkbootimg_shim.py FORCE
	$(PYTHON) -I ../tools/mkbootimg_shim.py --header-version 4 --kernel $(OUT)/Image \
		--cmdline "$(CMDLINE)" --os-version $(OS_VER) --os-patch-level $(OS_PATCH) -o $@

$(OUT)/marble-shim-v2.img: $(OUT)/Image ../tools/mkbootimg_shim.py FORCE
	@if [ -z "$(DTB)" ]; then echo "error: set DTB=<stock base dtb from vendor_boot> (see README)" >&2; exit 1; fi
	$(PYTHON) -I ../tools/mkbootimg_shim.py --header-version 2 --kernel $(OUT)/Image --dtb $(DTB) \
		--cmdline "$(CMDLINE)" --os-version $(OS_VER) --os-patch-level $(OS_PATCH) -o $@

# M5b-2: shim + a real XNU payload in the ramdisk (header v4).
#   make xnu XNU_KERNEL=<kernel.development.sweet built with -DSWEET_BOARD_MARBLE>
# ADT from tools/mkadt_marble.py; payload from ios-sweet's mkpayload.py
# (SWEETXNU, phys_base/mem_size taken from the ADT's /chosen dram-base/size).
XNU_KERNEL  ?=
XNU_CMDLINE ?= debug=0xc serial=3 cpus=8 keepsyms=1 sweettouch=1 sweetkeys=0 sweetusb=3 sweetlog=0 sweetfb_hz=60 sweetfb_noconsole=1
SWEET_TOOLS := ../third_party/ios-sweet/tools
.PHONY: xnu
xnu: $(OUT)/marble-shim-xnu-v4.img
ADT_FLAGS ?=
$(OUT)/marble.adt: ../tools/mkadt_marble.py FORCE | $(OUT)
	$(PYTHON) -I ../tools/mkadt_marble.py $@ $(ADT_FLAGS)
# XNU_RAMDISK=<image>: appended to the payload as md0 (ADT /chosen/memory-map
# RAMDisk) and booted with rd=md0. With mockfs the image may be a single static
# Mach-O, which XNU then runs as /sbin/launchd (see 'xnu-init').
XNU_RAMDISK ?=
$(OUT)/xnu-payload.bin: $(OUT)/marble.adt FORCE
	@if [ -z "$(XNU_KERNEL)" ]; then echo "error: set XNU_KERNEL=<marble-board kernel>" >&2; exit 1; fi
	$(PYTHON) -I $(SWEET_TOOLS)/mkpayload.py $(XNU_KERNEL) $(OUT)/marble.adt $@ \
		--cmdline "$(XNU_CMDLINE)$(if $(XNU_RAMDISK), rd=md0)" $(if $(XNU_RAMDISK),--ramdisk $(XNU_RAMDISK))

# ios-sweet's first userspace program (PID 1 hello + 5 s heartbeat), as a static ad-hoc signed Mach-O.
out/sweet-init: $(SWEET_TOOLS)/sweet-init.S $(SWEET_TOOLS)/mkinit.py
	mkdir -p out
	/usr/bin/clang -target arm64-apple-ios16.0 -c $(SWEET_TOOLS)/sweet-init.S -o out/sweet-init.o
	$(PYTHON) -I $(SWEET_TOOLS)/mkinit.py out/sweet-init.o $@
.PHONY: xnu-ufs
# M5b-3b: XNU with its root on a UFS partition (read only), e.g. UFSROOT=cust.
UFSROOT ?= cust
xnu-ufs:
	$(MAKE) xnu ADT_FLAGS=--ufs XNU_CMDLINE="$(XNU_CMDLINE) rd=ufsroot0 ufsroot=$(UFSROOT)"
.PHONY: xnu-gpu
# G1: iOS root on the ios partition with msh as PID 1, plus the Adreno bring-up
# (xnu/marble-patches/1011, marblegpu=1) and its firmware in the ADT
# (build-local/fw/gpu, from the phone's vendor image; never commit the image).
GPU_FW ?= ../build-local/fw/gpu
xnu-gpu:
	$(MAKE) xnu ADT_FLAGS="--ufs --gpu-fw $(GPU_FW)" \
		XNU_CMDLINE="$(XNU_CMDLINE) ufsrw=1 rootrw=1 launchdsuffix=msh marblegpu=1 rd=ufsroot0 ufsroot=ios"
.PHONY: xnu-gpudraw
# G5-0: xnu-gpu plus one replayed draw (tools/gpureplay: a Mesa freedreno
# capture packed by rd2adt.py into GPU_REPLAY); the kernel maps it, runs it
# after CP bring-up and counts the render target's pixels.
GPU_REPLAY ?= ../build-local/g4/tri.mrpl
xnu-gpudraw:
	$(MAKE) xnu ADT_FLAGS="--ufs --gpu-fw $(GPU_FW) --gpu-replay $(GPU_REPLAY)" \
		XNU_CMDLINE="$(XNU_CMDLINE) ufsrw=1 rootrw=1 launchdsuffix=msh marblegpu=1 rd=ufsroot0 ufsroot=ios"
.PHONY: xnu-gpusvc
# G5 R1: GPU service for user space. Full launchd boot (dynamic binaries do
# not run under msh) with marblegpu=2 (GMU stays up) and marblemetal=1
# (MarbleAccelerator, 'marb' client). backboardd loads MarbleMetal.bundle,
# which replays GPU_SVC_CAPTURE (bundled as gpu.mrpl) through the service and
# logs "MARBLE GPU USER: gpusubmit: ..." to the kernel log.
GPU_SVC_CAPTURE ?= ../build-local/g4/tds4f.mrpl
GPU_SVC_NIR ?= ../build-local/g4/nir-tds4
GPU_SVC_PACK ?= ../build-local/g4/capack
xnu-gpusvc:
	$(MAKE) -C ../userland/marblemetal
	rm -rf $(INSTALL_DIR)
	mkdir -p $(INSTALL_DIR)/System/Library/Extensions
	cp -R ../userland/marblemetal/out/MarbleMetal.bundle $(INSTALL_DIR)/System/Library/Extensions/
	cp $(GPU_SVC_CAPTURE) $(INSTALL_DIR)/System/Library/Extensions/MarbleMetal.bundle/gpu.mrpl
	# G5 R2: NIR of the CA Tds4 pipeline (catest CATEST_SAVE on the Linux host)
	if [ -f $(GPU_SVC_NIR)/vs.nir ]; then cp $(GPU_SVC_NIR)/vs.nir $(INSTALL_DIR)/System/Library/Extensions/MarbleMetal.bundle/tds4_vs.nir; \
	  cp $(GPU_SVC_NIR)/fs.nir $(INSTALL_DIR)/System/Library/Extensions/MarbleMetal.bundle/tds4_fs.nir; fi
	# G5 R3b: CA pipeline pack (tools/capack.py)
	if [ -d $(GPU_SVC_PACK) ]; then cp -R $(GPU_SVC_PACK) $(INSTALL_DIR)/System/Library/Extensions/MarbleMetal.bundle/capack; fi
	codesign -f -s - -i org.marble.MarbleMetal $(INSTALL_DIR)/System/Library/Extensions/MarbleMetal.bundle
	$(MAKE) xnu ADT_FLAGS="--ufs --gpu-fw $(GPU_FW) --install $(INSTALL_DIR)" \
		XNU_CMDLINE="$(XNU_CMDLINE) ufsrw=1 rootrw=1 marblegpu=2 marblemetal=1 unentitled_ios_sim_launch=1 ignition_level=1 wdt_test=no_user_checkin launchd_unsecure_cache=1 wdt=-1 -noprogress rd=ufsroot0 ufsroot=ios"

.PHONY: xnu-ui
# Apple launchd + iOS UI with CoreAnimation's software renderer (no Metal
# probe). Needs build-local/ipsw/dt/d22ap.adt for /product (see
# tools/mkadt_marble.py), else SpringBoard aborts on a UIKit asset.
xnu-ui:
	$(MAKE) xnu ADT_FLAGS="--ufs --gpu-fw $(GPU_FW)" \
		XNU_CMDLINE="$(XNU_CMDLINE) ufsrw=1 rootrw=1 unentitled_ios_sim_launch=1 ignition_level=1 wdt_test=no_user_checkin launchd_unsecure_cache=1 wdt=-1 -noprogress rd=ufsroot0 ufsroot=ios"
.PHONY: xnu-metal
# G3: like xnu-gpu, plus the IOAcceleratorES service (marblemetal=1) and the
# files under INSTALL_DIR written to the root at boot (Metal probe bundle,
# new msh). make -C ../userland && make -C ../userland/marblemetal first.
INSTALL_DIR ?= ../build-local/install-metal
METAL_INIT  ?= msh
xnu-metal:
	rm -rf $(INSTALL_DIR)
	mkdir -p $(INSTALL_DIR)/System/Library/Extensions $(INSTALL_DIR)/usr/appleinternal/sbin
	cp -R ../userland/marblemetal/out/MarbleMetal.bundle $(INSTALL_DIR)/System/Library/Extensions/
	cp ../userland/out/msh $(INSTALL_DIR)/usr/appleinternal/sbin/launchd.msh
	$(MAKE) xnu ADT_FLAGS="--ufs --gpu-fw $(GPU_FW) --install $(INSTALL_DIR)" \
		XNU_CMDLINE="$(XNU_CMDLINE) ufsrw=1 rootrw=1 marblegpu=1 marblemetal=1 $(if $(filter msh,$(METAL_INIT)),launchdsuffix=msh,unentitled_ios_sim_launch=1 ignition_level=1 wdt_test=no_user_checkin launchd_unsecure_cache=1 wdt=-1 -noprogress) rd=ufsroot0 ufsroot=ios"
.PHONY: xnu-init
# M5b-3a: XNU + mockfs RAM disk root running sweet-init as PID 1.
xnu-init: out/sweet-init
	$(MAKE) xnu XNU_RAMDISK=out/sweet-init
$(OUT)/marble-shim-xnu-v4.img: $(OUT)/Image $(OUT)/xnu-payload.bin ../tools/mkbootimg_shim.py FORCE
	$(PYTHON) -I ../tools/mkbootimg_shim.py --header-version 4 --kernel $(OUT)/Image \
		--ramdisk $(OUT)/xnu-payload.bin --cmdline "$(CMDLINE)" \
		--os-version $(OS_VER) --os-patch-level $(OS_PATCH) -o $@

# Repack every time: CMDLINE is not a file dependency.
FORCE:

QEMU_FB_SIZE := 10368000
PAGE         ?= 0

qemu-run:
	$(MAKE) BOARD=qemu
	rm -f out/qemu/fb.raw
	( printf 'pmemsave $(QEMU_FB_BASE) $(QEMU_FB_SIZE) out/qemu/fb.raw\nquit\n' | \
	  { sleep 4; cat; } | qemu-system-aarch64 -M virt,gic-version=3 -cpu max -smp 8 -m 4G \
	  -nographic -no-reboot -kernel out/qemu/Image -append "shim.page=$(PAGE)" \
	  -monitor stdio -serial none ) >/dev/null
	$(PYTHON) -I ../tools/fb2png.py out/qemu/fb.raw 1080 2400 out/qemu/page-$(PAGE).png

# QEMU: shim + tk payload as -initrd (with a junk prefix), framebuffer dumped after tk has run.
qemu-tk:
	$(MAKE) BOARD=qemu out/qemu/Image out/qemu/tk-payload.bin
	( printf 'pmemsave $(QEMU_FB_BASE) $(QEMU_FB_SIZE) out/qemu/fb.raw\nquit\n' | \
	  { sleep 6; cat; } | qemu-system-aarch64 -M virt,gic-version=3 -cpu max -smp 8 -m 8G \
	  -nographic -no-reboot -kernel out/qemu/Image -initrd out/qemu/tk-payload.bin \
	  -append "$(CMDLINE)" -monitor stdio -serial none ) >/dev/null
	$(PYTHON) -I ../tools/fb2png.py out/qemu/fb.raw 1080 2400 out/qemu/tk.png

# QEMU: shim + an XNU payload (e.g. ios-sweet's mkpayload.py output) as -initrd.
# Dumps the framebuffer every SNAP seconds for SECS seconds to out/qemu/xnu-<t>.png
# and logs guest exceptions to out/qemu/xnu-qemu.log.
XNU_PAYLOAD ?=
SECS        ?= 60
SNAP        ?= 15
QEMU_CPU    ?= cortex-a76
QEMU_MEM    ?= 4G
qemu-xnu:
	@if [ -z "$(XNU_PAYLOAD)" ]; then echo "error: set XNU_PAYLOAD=<payload>" >&2; exit 1; fi
	$(MAKE) -B BOARD=qemu QEMU_FB_BASE=$(QEMU_FB_BASE) out/qemu/Image
	( for t in $$(seq $(SNAP) $(SNAP) $(SECS)); do sleep $(SNAP); \
	    printf 'pmemsave $(QEMU_FB_BASE) $(QEMU_FB_SIZE) out/qemu/xnu-%03d.raw\n' $$t; done; printf 'quit\n' ) | \
	  qemu-system-aarch64 -M virt,gic-version=3 -cpu $(QEMU_CPU) -smp 1 -m $(QEMU_MEM) \
	  -nographic -no-reboot -kernel out/qemu/Image -initrd $(XNU_PAYLOAD) \
	  -append "$(CMDLINE)" -monitor stdio -serial none \
	  -d int,guest_errors -D out/qemu/xnu-qemu.log >/dev/null
	for f in out/qemu/xnu-*.raw; do $(PYTHON) -I ../tools/fb2png.py $$f 1080 2400 $${f%.raw}.png; done

clean:
	rm -rf out
