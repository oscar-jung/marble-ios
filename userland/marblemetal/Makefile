# MarbleMetal probe bundle (docs/gpu-plan.md G3): out/MarbleMetal.bundle
OUT := out/MarbleMetal.bundle
# G5 R2: Mesa freedreno (tools/mesa-ios) linked in when built
MESA_B := ../../build-local/mesa-ios/build
MESA_LIBS := $(addprefix $(MESA_B)/,src/gallium/drivers/freedreno/marble/libmarblegpu.a \
	src/gallium/drivers/freedreno/libfreedreno.a src/gallium/winsys/freedreno/drm/libfreedrenowinsys.a \
	src/freedreno/drm/libfreedreno_drm.a src/gallium/auxiliary/libgallium.a src/freedreno/ir3/libfreedreno_ir3.a \
	src/freedreno/isa/libir3decode.a src/freedreno/isa/libir3encode.a src/freedreno/fdl/libfreedreno_layout.a \
	src/freedreno/common/libfreedreno_common.a src/compiler/isaspec/libisaspec.a src/compiler/nir/libnir.a \
	src/compiler/libcompiler.a src/util/libmesa_util.a src/util/libmesa_util_simd.a src/util/blake3/libblake3.a \
	src/c11/impl/libmesa_util_c11.a src/freedreno/ir2/libfreedreno_ir2.a \
	src/freedreno/perfcntrs/libfreedreno_perfcntrs.a src/util/libxmlconfig.a)
HAVE_MESA := $(wildcard $(MESA_B)/src/gallium/drivers/freedreno/marble/libmarblegpu.a)
MESA_FLAGS := $(if $(HAVE_MESA),-DMARBLE_MESA $(MESA_LIBS) -lc++ -lz,)
all: $(OUT)/MarbleMetal $(OUT)/Info.plist
$(OUT)/MarbleMetal: MarbleMetal.m MarbleGallium.m ../../tools/mesa-ios/marble/mgpu.h $(if $(HAVE_MESA),$(MESA_LIBS)) ../gpusubmit.c Makefile
	mkdir -p $(OUT)
	xcrun --sdk iphoneos clang -arch arm64 -miphoneos-version-min=16.0 -bundle -fno-objc-arc \
		-Wall -Wextra -Werror -Wno-unused-parameter -framework Foundation -framework Metal -framework IOKit -framework IOSurface \
		-DGPUSUBMIT_NO_MAIN $(EXTRA_CFLAGS) -I../../tools/mesa-ios/marble -o $@ MarbleMetal.m ../gpusubmit.c $(MESA_FLAGS)
$(OUT)/Info.plist: Info.plist
	mkdir -p $(OUT)
	plutil -convert binary1 -o $@ Info.plist
	codesign -f -s - -i org.marble.MarbleMetal $(OUT)/MarbleMetal
clean:
	rm -rf out
.PHONY: all clean
