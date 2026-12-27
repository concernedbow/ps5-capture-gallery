# make deps ps5            capture-gallery.elf (needs PS5_PAYLOAD_SDK)
# make send PS5_HOST=...   builds it and sends it to an ELF loader
# make deps-host host      build/capture-gallery, the same server on a Linux PC
# make test                runs the tests against the PC build

PS5_HOST ?= ps5
PS5_PORT ?= 9021
VERSION  := $(shell cat VERSION)
ELF      := capture-gallery.elf

SRC  := $(wildcard src/*.c)
WEB  := $(wildcard web/*)
LIBS := -lavformat -lavcodec -lswscale -lswresample -lavutil -lx264 -lz -ljxr \
        -lmbedtls -lmbedx509 -lmbedcrypto

# Certificates never start before this, whatever the console's clock says.
BUILD_TIME := $(shell git log -1 --format=%ct 2>/dev/null || date +%s)

CFLAGS := -std=gnu11 -O2 -g -Wall -Wextra -DVERSION='"$(VERSION)"' -DBUILD_TIME=$(BUILD_TIME) \
          -DMBEDTLS_USER_CONFIG_FILE='<mbedtls_user_config.h>' -D__ANSI__ -Isrc
inc = -isystem build/$(1)/deps/include -isystem build/$(1)/deps/include/jxr

.PHONY: ps5 host deps deps-host send test clean

ps5: $(ELF)
host: build/capture-gallery

deps:
	scripts/build-deps.sh ps5
deps-host:
	scripts/build-deps.sh host

build/assets.c: scripts/embed.py $(WEB)
	python3 $< web $@

build/capture-gallery: $(SRC) src/app.h build/assets.c VERSION
	$(CC) $(CFLAGS) $(HOST_FLAGS) $(call inc,host) -o $@ $(SRC) build/assets.c \
		-Lbuild/host/deps/lib $(LIBS) -lpthread -lm

$(ELF): $(SRC) src/app.h build/assets.c VERSION
	@test -n "$(PS5_PAYLOAD_SDK)" || { echo "Set PS5_PAYLOAD_SDK"; exit 1; }
	$(PS5_PAYLOAD_SDK)/bin/prospero-clang $(CFLAGS) $(call inc,ps5) -o build/$@ $(SRC) build/assets.c \
		-Lbuild/ps5/deps/lib $(LIBS) -Wl,--wrap=pthread_create
	$(PS5_PAYLOAD_SDK)/bin/prospero-strip -o $@ build/$@

send: $(ELF)
	$(PS5_PAYLOAD_SDK)/bin/prospero-deploy -h $(PS5_HOST) -p $(PS5_PORT) $(ELF)

test: host
	python3 tests/test_server.py

clean:
	rm -rf $(ELF) build/$(ELF) build/capture-gallery build/assets.c
