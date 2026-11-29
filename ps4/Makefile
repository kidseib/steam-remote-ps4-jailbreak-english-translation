# OpenOrbis entry points for GNU make on Linux/WSL.
# Node drives the same staged linker layout and checks as the Windows build.
ifndef OO_PS4_TOOLCHAIN
$(error Set OO_PS4_TOOLCHAIN to an installed OpenOrbis release)
endif
SDK := $(OO_PS4_TOOLCHAIN)
CC := clang
LD := ld.lld
.PHONY: all pkg boot verify clean
all:
	OO_PS4_TOOLCHAIN="$(SDK)" CLANG="$(CC)" LLD="$(LD)" node ../scripts/build-ps4.mjs
pkg:
	OO_PS4_TOOLCHAIN="$(SDK)" CLANG="$(CC)" LLD="$(LD)" node ../scripts/build-ps4.mjs --pkg
boot:
	OO_PS4_TOOLCHAIN="$(SDK)" CLANG="$(CC)" LLD="$(LD)" node ../scripts/build-ps4.mjs --pkg --boot
verify:
	OO_PS4_TOOLCHAIN="$(SDK)" node ../scripts/verify-ps4.mjs
clean:
	rm -rf build/v004 build/v1.0.41
