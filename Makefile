# Builds kyt33-real-unlock with the Android NDK. See "Build" in README.md.

# Another NDK: make NDK=/path/to/android-ndk
NDK ?= $(or $(ANDROID_NDK_HOME),$(ANDROID_NDK_ROOT),$(lastword $(sort $(wildcard $(HOME)/Android/Sdk/ndk/[0-9]*))))
HOST ?= linux-x86_64

# 24 is Android 7.0, the oldest version the tool is built for
API := 24

CC := $(NDK)/toolchains/llvm/prebuilt/$(HOST)/bin/aarch64-linux-android$(API)-clang
CFLAGS := -O2 -Wall
LDFLAGS := -s
LDLIBS := -ldl

BIN := kyt33-real-unlock

all: $(BIN)

# Built every time, so that another NDK= or API= takes effect
$(BIN): $(BIN).c drop-pie-flag.py FORCE
	@test -x "$(CC)" || { echo "NDK not found. Use: make NDK=/path/to/android-ndk"; exit 1; }
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@.tmp $< $(LDLIBS)
	python3 -I drop-pie-flag.py $@.tmp
	mv $@.tmp $@

clean:
	rm -f $(BIN) $(BIN).tmp

FORCE:

.PHONY: all clean FORCE
