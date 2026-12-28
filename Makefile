# make         list targets
# make run     build and launch the Metal GUI (debug)
# make cli     build and launch the CLI/TUI (ARGS='-p "hello"')
# make app     assemble build/GreenCode.app from release build (macOS)
.DEFAULT_GOAL := help
ARGS ?=
VERSION := 0.2.0

help: ## list the targets
	@grep -E '^[a-z-]+:.*##' $(MAKEFILE_LIST) | sed -E 's/:.*## /\t/' | expand -t 12

configure-debug:
	@cmake -S . -B build/debug -G Ninja -DCMAKE_BUILD_TYPE=Debug

configure-release:
	@cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release

check: configure-debug ## fast compile check for all C++20 targets
	cmake --build build/debug

run: configure-debug ## build and start the Synara-style Metal GUI (debug)
	cmake --build build/debug --target greencode
	./build/debug/greencode $(ARGS)

cli: configure-debug ## build and run the native CLI/TUI
	cmake --build build/debug --target greencode-cli
	./build/debug/greencode-cli $(ARGS)

test: configure-debug ## build and run all C++20 tests
	cmake --build build/debug --target greencode_tests
	ctest --test-dir build/debug -j4 --output-on-failure

release: configure-release ## build optimized release binaries (greencode, greencode-cli)
	cmake --build build/release --target greencode greencode-cli
	@ls -lh build/release/greencode build/release/greencode-cli

app: release ## assemble build/GreenCode.app from release binaries (macOS)
	rm -rf build/GreenCode.app
	mkdir -p build/GreenCode.app/Contents/MacOS build/GreenCode.app/Contents/Resources/harness build/GreenCode.app/Contents/Resources/fonts
	cp build/release/greencode build/release/greencode-cli build/GreenCode.app/Contents/MacOS/
	cp packaging/macos/AppIcon.icns build/GreenCode.app/Contents/Resources/
	cp -R assets/harness/. build/GreenCode.app/Contents/Resources/harness/
	cp -R assets/fonts/. build/GreenCode.app/Contents/Resources/fonts/
	strip -x build/GreenCode.app/Contents/MacOS/greencode build/GreenCode.app/Contents/MacOS/greencode-cli
	sed "s/@VERSION@/$(VERSION)/g" packaging/macos/Info.plist > build/GreenCode.app/Contents/Info.plist

bundle: app ## assemble build/GreenCode.app and register greencode:// URL scheme (macOS)
	/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -f build/GreenCode.app

clean: ## delete build directory
	rm -rf build

.PHONY: help configure-debug configure-release check run cli test release app bundle clean
