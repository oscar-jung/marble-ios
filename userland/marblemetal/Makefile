# MarbleMetal probe bundle (docs/gpu-plan.md G3): out/MarbleMetal.bundle
OUT := out/MarbleMetal.bundle
all: $(OUT)/MarbleMetal $(OUT)/Info.plist
$(OUT)/MarbleMetal: MarbleMetal.m ../gpusubmit.c Makefile
	mkdir -p $(OUT)
	xcrun --sdk iphoneos clang -arch arm64 -miphoneos-version-min=16.0 -bundle -fno-objc-arc \
		-Wall -Wextra -Werror -Wno-unused-parameter -framework Foundation -framework Metal -framework IOKit \
		-DGPUSUBMIT_NO_MAIN -o $@ MarbleMetal.m ../gpusubmit.c
$(OUT)/Info.plist: Info.plist
	mkdir -p $(OUT)
	plutil -convert binary1 -o $@ Info.plist
	codesign -f -s - -i org.marble.MarbleMetal $(OUT)/MarbleMetal
clean:
	rm -rf out
.PHONY: all clean
