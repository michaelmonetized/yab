# Qi for Omarchy / Hyprland
PREFIX ?= $(HOME)/.local
# Cap default parallelism on <= 8 GiB hosts so GCC C++20 builds never OOM.
# Override explicitly with NPROC=<n>.
NPROC  ?= $(shell awk '/^MemTotal:/ { if ($$2 <= 8388608) print 2; else exit 1 }' /proc/meminfo 2>/dev/null | xargs -I{} sh -c 'n=$$(nproc); [ $$n -lt {} ] && echo $$n || echo {}' || nproc)
CLEAN_ENV := env -u LD_LIBRARY_PATH -u APPDIR -u APPIMAGE -u OWD

.PHONY: all cef ui build unit-tests test install default-browser clean

all: build

cef:
	@if [ ! -f third_party/cef/cmake/FindCEF.cmake ]; then ./fetch-cef.sh; fi

ui:
	@bun run ui/build.mjs
	@if [ -d build/Release ]; then rm -rf build/Release/ui && cp -a ui/dist build/Release/ui; fi

build: cef ui
	$(CLEAN_ENV) cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
	$(CLEAN_ENV) cmake --build build -j$(NPROC)

unit-tests: cef
	$(CLEAN_ENV) cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
	$(CLEAN_ENV) cmake --build build --target qi-tests -j$(NPROC)
	$(CLEAN_ENV) ./build/Release/qi-tests

test: build
	$(CLEAN_ENV) ./build/Release/qi-tests
	./core/tests/test_elf_binding.sh ./build/Release
	./core/tests/test_qi_sh.sh ./build/Release/qi

install: build
	PREFIX="$(PREFIX)" ./install.sh

default-browser: install
	xdg-settings set default-web-browser qi.desktop
	xdg-mime default qi.desktop x-scheme-handler/http x-scheme-handler/https text/html

clean:
	rm -rf build ui/dist
