# Builds the WASM module with wasi-sdk's clang. WASI_SDK is wasi-sdk's
# directory.
WASI_SDK ?= /opt/wasi-sdk
CC := $(WASI_SDK)/bin/clang
OUT := {{build_output}}

CFLAGS := --target=wasm32 -mcpu=mvp -ffreestanding -O2 -std=c11 -Wall -Wextra -Iinclude
LDFLAGS := -nostdlib -Wl,--no-entry -Wl,-z,stack-size=8192 \
	-Wl,--initial-memory=65536 -Wl,--max-memory=65536 \
	-Wl,--export=__heap_base -Wl,--export=__data_end

$(OUT): src/main.c $(wildcard include/*.h)
	mkdir -p $(@D)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ src/main.c

clean:
	rm -f $(OUT)

.PHONY: clean
