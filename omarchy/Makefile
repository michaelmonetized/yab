# Qi for Omarchy / Hyprland
PREFIX ?= $(HOME)/.local
NPROC  ?= $(shell nproc)
CLEAN_ENV := env -u LD_LIBRARY_PATH -u APPDIR -u APPIMAGE -u OWD

.PHONY: all cef ui build test install default-browser clean

all: build

cef:
	@if [ ! -f third_party/cef/cmake/FindCEF.cmake ]; then ./fetch-cef.sh; fi

ui:
	@bun run ui/build.mjs
	@if [ -d build/Release ]; then rm -rf build/Release/ui && cp -a ui/dist build/Release/ui; fi

build: cef ui
	$(CLEAN_ENV) cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
	$(CLEAN_ENV) cmake --build build -j$(NPROC)

test: build
	./build/Release/qi-tests

install: build
	PREFIX="$(PREFIX)" ./install.sh

default-browser: install
	xdg-settings set default-web-browser qi.desktop
	xdg-mime default qi.desktop x-scheme-handler/http x-scheme-handler/https text/html

clean:
	rm -rf build ui/dist
