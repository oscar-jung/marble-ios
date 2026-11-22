# marble bring-up userland: static arm64 Mach-O programs with no libc/dyld.
#   make            out/msh (ad-hoc signed)
#   make root       ../build-local/hfsroot/root.img: 64 MiB HFS+ "SweetRoot",
#                   /sbin/launchd = msh (tools/mkroot.sh)
CC      := xcrun clang
LD      := xcrun ld
CFLAGS  := -target arm64-apple-ios16.0 -isysroot /dev/null -ffreestanding -fno-builtin \
           -fno-stack-protector -fno-stack-check -O2 -Wall -Wextra -Werror -Wno-unused-parameter
LDFLAGS := -arch arm64 -static -e _start -platform_version ios 16.0 16.0

all: out/msh out/gpusubmit

# G5 R1 test tool (dynamic iOS binary: IOKit user client 'marb')
out/gpusubmit: gpusubmit.c Makefile
	@mkdir -p out
	xcrun --sdk iphoneos clang -arch arm64 -miphoneos-version-min=16.0 -Wall -Werror \
		-framework IOKit -framework CoreFoundation -o $@ gpusubmit.c
	codesign -f -s - -i org.marble.gpusubmit $@

out/msh: msh.c Makefile
	@mkdir -p out
	$(CC) $(CFLAGS) -c msh.c -o out/msh.o
	$(LD) $(LDFLAGS) -o $@ out/msh.o
	codesign -f -s - -i org.marble.msh $@
	@otool -l $@ | grep -q LC_UNIXTHREAD || { echo "msh: not a static LC_UNIXTHREAD executable" >&2; exit 1; }

root: out/msh
	../tools/mkroot.sh out/msh

clean:
	rm -rf out

.PHONY: all root clean
