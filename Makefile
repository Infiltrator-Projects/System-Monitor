# SPDX-License-Identifier: GPL-3.0-or-later
# System-Monitor build
# Author and maintainer: Shannon Smith

CC ?= cc
CXX ?= c++
AR ?= ar
PKG_CONFIG ?= pkg-config
DOXYGEN ?= doxygen
CLANG ?= clang
VERSION_FILE := support/VERSION
VERSION := $(shell tr -d '[:space:]' < $(VERSION_FILE))
INSTALL_BOOTSTRAP := support/installer/bootstrap.sh
ENABLE_LTO ?= 1
BUILD_PROFILE ?= generic

BUILD_DIR := build
INFILTRATR_COMMON_DIR := src/infiltratr-common
INFILTRATR_COMMON_VERSION = $(shell tr -d '[:space:]' < "$(INFILTRATR_COMMON_DIR)/VERSION" 2>/dev/null)
INFILTRATR_COMMON_BUILD_DIR := $(abspath $(BUILD_DIR)/infiltratr-common-build)
INFILTRATR_COMMON_ARCHIVE := $(INFILTRATR_COMMON_BUILD_DIR)/libinfiltratr-common.a
TARGET := $(BUILD_DIR)/system-monitor
FONT_STAMP := $(BUILD_DIR)/fonts/.verified
STYLE_CHECKER := $(BUILD_DIR)/source-style-checker
NATIVE_INSTALLER_BUILDER := $(BUILD_DIR)/build-native-installer
NATIVE_INSTALLER := $(BUILD_DIR)/native-installer
DEB_PACKAGE_BUILDER := $(BUILD_DIR)/build-deb-package
DEB_ARCH ?= $(shell dpkg --print-architecture 2>/dev/null || echo amd64)
DEB_OUTPUT ?= system-monitor_$(VERSION)_$(DEB_ARCH).deb
SOURCE_ZIP := System-Monitor-$(VERSION)-source.zip
DIST_SOURCE_DATE_EPOCH ?= 315532800
BUILD_CONFIG := $(BUILD_DIR)/build-config.txt
BUILD_INFO := $(BUILD_DIR)/BUILD-INFO
LSM_PLATFORM ?= linux
ALL_SOURCE_NAMES := $(shell sed -e '/^[[:space:]]*#/d' -e '/^[[:space:]]*$$/d' support/sources.txt)
PLATFORM_BACKEND_NAMES := monitor_backend_$(LSM_PLATFORM).c process_backend_$(LSM_PLATFORM).c service_backend_$(LSM_PLATFORM).c user_backend_$(LSM_PLATFORM).c startup_backend_$(LSM_PLATFORM).c
SOURCE_NAMES := $(filter-out main_windows.c windows_%.c monitor_backend_%.c process_backend_%.c service_backend_%.c user_backend_%.c startup_backend_%.c,$(ALL_SOURCE_NAMES)) \
	$(PLATFORM_BACKEND_NAMES)
SOURCES := $(addprefix src/,$(SOURCE_NAMES))
C_SOURCES := $(filter %.c,$(SOURCES))
CXX_SOURCES := $(filter %.cpp,$(SOURCES))
C_OBJECTS := $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(C_SOURCES))
CXX_OBJECTS := $(patsubst src/%.cpp,$(BUILD_DIR)/%.o,$(CXX_SOURCES))
OBJECTS := $(C_OBJECTS) $(CXX_OBJECTS)
APP_LINKER := $(if $(strip $(CXX_SOURCES)),$(CXX),$(CC))

SOURCE_GROUP_DIR := support/source-groups
SOURCE_GROUP_READ = $(shell sed -e '/^[[:space:]]*#/d' -e '/^[[:space:]]*$$/d' $(1))
HARDWARE_MONITOR_SOURCES := $(addprefix src/,$(call SOURCE_GROUP_READ,$(SOURCE_GROUP_DIR)/hardware-monitor-linux.txt))
MONITOR_SOURCES := $(addprefix src/,$(call SOURCE_GROUP_READ,$(SOURCE_GROUP_DIR)/monitor-linux.txt))
PROCESS_SOURCES := $(addprefix src/,$(call SOURCE_GROUP_READ,$(SOURCE_GROUP_DIR)/process-linux.txt))

BASE_WARNINGS := -Wall -Wextra -Wpedantic
STRICT_WARNINGS := $(BASE_WARNINGS) -Werror -Wshadow -Wformat=2 -Wundef \
	-Wstrict-prototypes -Wmissing-prototypes -Wcast-qual -Wwrite-strings \
	-Wswitch-enum -Wnull-dereference
CXX_STRICT_WARNINGS := $(BASE_WARNINGS) -Werror -Wshadow -Wformat=2 -Wundef \
	-Wcast-qual -Wswitch-enum -Wnull-dereference

ifeq ($(ENABLE_LTO),1)
LTO_FLAGS := $(shell tmp=$$(mktemp); \
	printf 'int main(void){return 0;}\n' | $(CC) -x c - -flto -o $$tmp >/dev/null 2>&1 \
	&& echo -flto; rm -f $$tmp)
endif

# These flags improve calls within the executable and calls through the ELF
# linkage table, but are never assumed. Each compiler proves support before a
# flag enters the build, preserving compatibility with older distro toolchains.
PORTABLE_OPT_FLAGS := $(shell for flag in -fno-semantic-interposition -fno-plt; do \
	tmp=$$(mktemp); printf 'int f(void){return 1;}\n' | \
	$(CC) -std=c17 -x c -c -o $$tmp $$flag - >/dev/null 2>&1 && \
	printf '%s ' $$flag; rm -f $$tmp; done)

# Security hardening is also capability-tested.  The stack protector has a
# negligible cost outside functions with vulnerable stack objects, while full
# RELRO resolves the small GUI import table at startup and then makes it
# read-only.  Unsupported compiler/linker combinations receive no such flags.
PORTABLE_HARDENING_CFLAGS := $(shell tmp=$$(mktemp); \
	printf 'int main(void){char b[16] = {0}; return b[0];}\n' | \
	$(CC) -std=c17 -x c -c -o $$tmp -fstack-protector-strong - \
	>/dev/null 2>&1 && echo -fstack-protector-strong; rm -f $$tmp)
PORTABLE_HARDENING_LDFLAGS := $(shell tmp=$$(mktemp); \
	printf 'int main(void){return 0;}\n' | \
	$(CC) -std=c17 -x c -o $$tmp -Wl,-z,relro -Wl,-z,now - \
	>/dev/null 2>&1 && echo '-Wl,-z,relro -Wl,-z,now'; rm -f $$tmp)

# Strip the checkout location from file names and debug metadata when the
# compiler supports the standard GCC/Clang prefix-map options. This also keeps
# the retained ELF build ID stable across otherwise identical source trees.
REPRODUCIBLE_PATH_FLAGS := $(shell tmp=$$(mktemp); \
	printf 'int main(void){return 0;}\n' | $(CC) -std=c17 -x c -c -o $$tmp \
	-ffile-prefix-map='$(CURDIR)'=. -fdebug-prefix-map='$(CURDIR)'=. - \
	>/dev/null 2>&1 && echo "-ffile-prefix-map='$(CURDIR)'=. -fdebug-prefix-map='$(CURDIR)'=."; \
	rm -f $$tmp)

ANALYZER_FLAG := $(shell tmp=$$(mktemp); \
	printf 'int main(void){return 0;}\n' | $(CC) -std=c17 -fanalyzer -x c -c -o $$tmp - \
	>/dev/null 2>&1 && echo -fanalyzer; rm -f $$tmp)

GTK_REQUIREMENT := gtk+-3.0 >= 3.22
GTK_CFLAGS = $(shell $(PKG_CONFIG) --cflags '$(GTK_REQUIREMENT)')
GTK_LIBS = $(shell $(PKG_CONFIG) --libs '$(GTK_REQUIREMENT)')

# glibc 2.34 and other current libcs support 64-bit time_t on i386 through
# _TIME_BITS=64. Probe rather than requiring it so the source can still build
# on older 32-bit Linux installations; large-file offsets remain unconditional.
TIME64_FLAG := $(shell tmp=$$(mktemp); \
	printf '#include <time.h>\nint main(void){return 0;}\n' | \
	$(CC) -std=c17 -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 -x c -c -o $$tmp - \
	>/dev/null 2>&1 && echo -D_TIME_BITS=64; rm -f $$tmp)

CPPFLAGS += -Isrc -I$(INFILTRATR_COMMON_DIR)/include \
	-DLSM_VERSION=\"$(VERSION)\" -DLSM_BUILD_PROFILE=\"$(BUILD_PROFILE)\" \
	-D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 $(TIME64_FLAG) \
	-include src/glibc_compat.h

# Documentation diagnostics belong to the source that owns the declaration.
# Keep Common visible to Clang while treating its pinned public headers as
# external for System Monitor's documentation-only gate; Common validates its
# own headers in its own repository.
DOC_CPPFLAGS = $(filter-out -I$(INFILTRATR_COMMON_DIR)/include,$(CPPFLAGS)) \
	-isystem $(INFILTRATR_COMMON_DIR)/include
CFLAGS ?= -O2 -g
override CFLAGS += -std=c17 $(BASE_WARNINGS) -ffunction-sections -fdata-sections \
	$(PORTABLE_OPT_FLAGS) $(PORTABLE_HARDENING_CFLAGS) $(LTO_FLAGS) \
	$(REPRODUCIBLE_PATH_FLAGS) $(GTK_CFLAGS) -pthread
CXXFLAGS ?= -O2 -g
override CXXFLAGS += -std=c++17 $(BASE_WARNINGS) -ffunction-sections -fdata-sections \
	$(PORTABLE_OPT_FLAGS) $(PORTABLE_HARDENING_CFLAGS) $(LTO_FLAGS) \
	$(REPRODUCIBLE_PATH_FLAGS) $(GTK_CFLAGS) -pthread
NATIVE_PROFILE_LDFLAGS ?=
LDFLAGS += -Wl,--gc-sections -Wl,--as-needed \
	$(PORTABLE_HARDENING_LDFLAGS) $(LTO_FLAGS) \
	$(REPRODUCIBLE_PATH_FLAGS) $(NATIVE_PROFILE_LDFLAGS) -pthread
LDLIBS += $(GTK_LIBS) -lm -ldl

.PHONY: all clean run install install-built uninstall check build-check check-deps cxx-check common-bootstrap common-check common-library strict-check style-check FORCE \
	native-command-audit portability-check sanitizer-check analyzer-check clang-doc-check doxygen-check docs-check docs installer-check native-installer dist deb coverage-check release qualification-complete

all: $(TARGET)

# Dependency preparation is an explicit operation. Verification and normal
# builds never mutate the checkout or access the network behind the caller's
# back; they only validate the exact parent-repository gitlink.
common-bootstrap:
	@test -e .git || { \
		echo "common-bootstrap is only available from a Git checkout." >&2; \
		exit 1; \
	}
	@command -v git >/dev/null 2>&1 || { \
		echo "git is required to initialise the pinned Libraries submodule." >&2; \
		exit 1; \
	}
	git submodule update --init --depth 1 -- "$(INFILTRATR_COMMON_DIR)"
	@$(MAKE) --no-print-directory common-check

# The parent gitlink is the sole Common revision authority in a Git checkout.
# Complete source archives already carry that exact Common tree and therefore
# never fetch a second copy or depend on repository metadata that is not there.
common-check:
	@if test -e .git; then \
		command -v git >/dev/null 2>&1 || { \
			echo "git is required to verify the pinned Libraries submodule." >&2; \
			exit 1; \
		}; \
		expected_commit=$$(git rev-parse HEAD:"$(INFILTRATR_COMMON_DIR)" 2>/dev/null) || { \
			echo "Unable to read the Libraries gitlink from the parent repository." >&2; \
			exit 1; \
		}; \
		test -f "$(INFILTRATR_COMMON_DIR)/VERSION" || { \
			echo "Libraries is not initialised; run 'make common-bootstrap' or clone with --recurse-submodules." >&2; \
			exit 1; \
		}; \
		actual_commit=$$(git -C "$(INFILTRATR_COMMON_DIR)" rev-parse HEAD 2>/dev/null) || { \
			echo "Unable to read the checked-out Libraries revision." >&2; \
			exit 1; \
		}; \
		if test "$$actual_commit" != "$$expected_commit"; then \
			echo "Libraries is not at the parent repository gitlink $$expected_commit; found $$actual_commit." >&2; \
			exit 1; \
		fi; \
	else \
		test -f "$(INFILTRATR_COMMON_DIR)/VERSION" || { \
			echo "src/infiltratr-common is missing; use a complete System Monitor source archive." >&2; \
			exit 1; \
		}; \
	fi
check-deps: common-check
	@for source in $(PLATFORM_BACKEND_NAMES); do \
		test -f "src/$$source" || { \
			echo "Unsupported platform backend: $(LSM_PLATFORM) (missing src/$$source)" >&2; \
			exit 1; \
		}; \
	done
	@$(PKG_CONFIG) --exists '$(GTK_REQUIREMENT)' || { \
		echo "Missing GTK 3.22 or newer development files."; \
		echo "Debian/Ubuntu/Mint/MX/Pop/Zorin: sudo apt install build-essential pkg-config libgtk-3-dev"; \
		echo "Fedora: sudo dnf install gcc make pkgconf-pkg-config gtk3-devel"; \
		echo "Arch/Manjaro: sudo pacman -S --needed base-devel pkgconf gtk3"; \
		echo "openSUSE: sudo zypper install gcc make pkg-config gtk3-devel"; \
		exit 1; \
	}

$(BUILD_DIR):
	mkdir -p $@

FORCE:

$(BUILD_CONFIG): FORCE | $(BUILD_DIR)
	@{ \
		printf 'CC=%s\n' '$(CC)'; \
		printf 'CXX=%s\n' '$(CXX)'; \
		printf 'CPPFLAGS=%s\n' '$(CPPFLAGS)'; \
		printf 'CFLAGS=%s\n' '$(CFLAGS)'; \
		printf 'CXXFLAGS=%s\n' '$(CXXFLAGS)'; \
		printf 'LDFLAGS=%s\n' '$(LDFLAGS)'; \
		printf 'LDLIBS=%s\n' '$(LDLIBS)'; \
	} > $@.tmp
	@if ! cmp -s $@.tmp $@; then mv -f $@.tmp $@; else rm -f $@.tmp; fi

$(BUILD_INFO): $(VERSION_FILE) $(INFILTRATR_COMMON_DIR)/VERSION | $(BUILD_DIR)
	@printf 'Version: %s\nProfile: %s\nShared C library: Libraries %s\nLicense: GPL-3.0-or-later\nInstallation model: generic Debian package\nPackage ownership: system-monitor\n' \
		'$(VERSION)' '$(BUILD_PROFILE)' '$(INFILTRATR_COMMON_VERSION)' > $@

$(BUILD_DIR)/%.o: src/%.c src/glibc_compat.h $(VERSION_FILE) $(BUILD_CONFIG) | $(BUILD_DIR) check-deps
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(BUILD_DIR)/%.o: src/%.cpp src/glibc_compat.h $(VERSION_FILE) $(BUILD_CONFIG) | $(BUILD_DIR) check-deps cxx-check
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@

common-library: common-check
	$(MAKE) -C "$(INFILTRATR_COMMON_DIR)" \
		BUILD_DIR="$(INFILTRATR_COMMON_BUILD_DIR)" \
		CC="$(CC)" AR="$(AR)" CFLAGS="$(CFLAGS)" all

$(INFILTRATR_COMMON_ARCHIVE): common-library
	@test -f "$@"

$(FONT_STAMP): support/resources/fonts/mb_corpo_a_title_cond_regular.ttf \
	support/resources/fonts/mb_corpo_s_title_regular.ttf \
	support/resources/fonts/mb_corpo_s_title_bold.ttf \
	support/tools/prepare_typography.cmake \
	$(INFILTRATR_COMMON_DIR)/cmake/InfiltratrTypographyAssets.cmake | common-check $(BUILD_DIR)
	cmake -DLSM_FONT_OUTPUT_DIR="$(abspath $(BUILD_DIR)/fonts)" \
		-P support/tools/prepare_typography.cmake
	touch $@

$(TARGET): $(OBJECTS) $(INFILTRATR_COMMON_ARCHIVE) $(FONT_STAMP)
	$(APP_LINKER) $(OBJECTS) $(INFILTRATR_COMMON_ARCHIVE) $(LDFLAGS) $(LDLIBS) -o $@

-include $(OBJECTS:.o=.d)

run: $(TARGET)
	./$(TARGET)

cxx-check:
	@printf 'int main(){return 0;}\n' | \
		$(CXX) -std=c++17 -x c++ -fsyntax-only - >/dev/null 2>&1 || { \
		echo "A C++17 compiler is required for C++ project sources and the developer source auditor."; \
		echo "Debian/Ubuntu/Mint: sudo apt install build-essential"; \
		echo "Fedora: sudo dnf install gcc-c++"; \
		echo "Arch/Manjaro: sudo pacman -S --needed base-devel"; \
		echo "openSUSE: sudo zypper install gcc-c++"; \
		exit 1; \
	}

check: docs-check installer-check build-check
	@echo "All executed source, native and graphical qualification checks passed."

build-check: check-deps strict-check portability-check native-command-audit analyzer-check qualification-check qualification-gui
	@echo "Executed production contracts passed; full qualification is a separate release gate."

$(STYLE_CHECKER): support/tools/check_source_style.cpp | $(BUILD_DIR) cxx-check
	$(CXX) -std=c++17 $(CXX_STRICT_WARNINGS) $< -o $@

$(NATIVE_INSTALLER_BUILDER): support/tools/build_native_installer.c | $(BUILD_DIR)
	$(CC) -std=c17 $(STRICT_WARNINGS) $< -o $@

$(NATIVE_INSTALLER): support/tools/native_installer.c | $(BUILD_DIR)
	$(CC) -std=c17 $(STRICT_WARNINGS) $< -o $@

$(DEB_PACKAGE_BUILDER): support/tools/build_deb_package.c support/tools/glibc_abi.c support/tools/glibc_abi.h | $(BUILD_DIR)
	$(CC) -Isrc -Isupport/tools -std=c17 $(STRICT_WARNINGS) \
		support/tools/build_deb_package.c support/tools/glibc_abi.c -o $@

style-check: cxx-check $(STYLE_CHECKER)
	./$(STYLE_CHECKER)

clang-doc-check: | $(BUILD_DIR)
	@command -v $(CLANG) >/dev/null 2>&1 || { \
		echo "Clang is required for the authoritative documentation syntax gate." >&2; \
		exit 1; \
	}
	@set -e; \
	doc_flags="-Wdocumentation"; \
	tmp=$$(mktemp); \
	printf '/** test */\nint value;\n' | $(CLANG) -x c -c -o $$tmp \
		-Werror -Wdocumentation-pedantic - >/dev/null 2>&1 && \
		doc_flags="$$doc_flags -Wdocumentation-pedantic"; \
	rm -f $$tmp; \
	if [ -n "$(strip $(C_SOURCES))" ]; then \
		$(CLANG) $(DOC_CPPFLAGS) $(patsubst -I%,-isystem %,$(GTK_CFLAGS)) -std=c17 -Wall -Wextra \
			-Wpedantic -Werror $$doc_flags -fsyntax-only $(C_SOURCES); \
	fi; \
	if [ -n "$(strip $(CXX_SOURCES))" ]; then \
		$(CLANG) $(DOC_CPPFLAGS) $(patsubst -I%,-isystem %,$(GTK_CFLAGS)) -std=c++17 -Wall -Wextra \
			-Wpedantic -Werror $$doc_flags -fsyntax-only $(CXX_SOURCES); \
	fi; \
	echo "Clang documentation syntax pass completed."

doxygen-check:
	@test -f support/Doxyfile
	@command -v $(DOXYGEN) >/dev/null 2>&1 || { \
		echo "Doxygen is required for the authoritative generated-reference gate." >&2; \
		exit 1; \
	}
	@$(DOXYGEN) support/Doxyfile
	@echo "Doxygen generated-reference contract passed."

docs-check: style-check clang-doc-check doxygen-check
	@echo "Maintained documentation and source contracts passed."

docs: docs-check
	@echo "Documentation generated in build/docs/html/index.html"

# Compile every translation unit under the project's strongest portable GCC
# warning policy against real platform headers.
strict-check: | $(BUILD_DIR)
	@if [ -n "$(strip $(C_SOURCES))" ]; then \
		$(CC) $(CPPFLAGS) $(GTK_CFLAGS) \
			-std=c17 $(STRICT_WARNINGS) -fsyntax-only $(C_SOURCES); \
	fi
	@if [ -n "$(strip $(CXX_SOURCES))" ]; then \
		$(CXX) $(CPPFLAGS) $(GTK_CFLAGS) \
			-std=c++17 $(CXX_STRICT_WARNINGS) -fsyntax-only $(CXX_SOURCES); \
	fi

# GCC's static analyser needs a real compilation pass; -fsyntax-only suppresses
# the dataflow analysis on supported GCC releases. Objects are disposable, and
# a known-bad fixture proves the gate still detects an analyser diagnostic.
analyzer-check: check-deps | $(BUILD_DIR)
	@set -e; \
	if [ -n "$(ANALYZER_FLAG)" ]; then \
		dir="$(BUILD_DIR)/analyzer"; \
		rm -rf "$$dir"; mkdir -p "$$dir"; \
		for source in \
			src/process_backend_linux.c src/refresh_policy.c src/process_gpu.c \
			src/cpu_accounting.c src/memory_accounting.c src/pressure.c src/disk_accounting.c \
			src/mountinfo.c src/storage_metadata.c src/smbios_memory.c \
			src/logitech_hidpp_protocol.c src/application_catalog.c \
			src/process_grouping.c; do \
			stem=$$(basename "$$source" .c); \
			$(CC) $(CPPFLAGS) $(GTK_CFLAGS) -std=c17 $(STRICT_WARNINGS) \
				$(ANALYZER_FLAG) -c "$$source" -o "$$dir/$$stem.o"; \
		done; \
		printf '%s\n' '#include <stdlib.h>' 'int main(void) { int *p = malloc(sizeof(*p)); if (!p) return 1; free(p); return *p; }' > "$$dir/negative.c"; \
		if $(CC) -std=c17 $(ANALYZER_FLAG) -Werror=analyzer-use-after-free \
			-c "$$dir/negative.c" -o "$$dir/negative.o" > "$$dir/negative.log" 2>&1; then \
			echo "Static analysis failed to reject a generated use-after-free." >&2; exit 1; \
		fi; \
		grep -q 'analyzer-use-after-free' "$$dir/negative.log"; \
		echo "GCC static-analyser pass completed."; \
	else \
		echo "Compiler has no -fanalyzer support; static-analyser gate skipped."; \
	fi

installer-check: $(NATIVE_INSTALLER_BUILDER) $(NATIVE_INSTALLER)
	bash -n $(INSTALL_BOOTSTRAP)
	/bin/bash $(INSTALL_BOOTSTRAP) --help >/dev/null
	./$(NATIVE_INSTALLER) --help >/dev/null
	@set -eu; root=$$(mktemp -d); trap 'rm -rf "$$root"' EXIT; \
		builder="$(abspath $(NATIVE_INSTALLER_BUILDER))"; \
		mkdir -p "$$root/support" "$$root/bin" "$$root/payload"; \
		printf '9.8.7\n' > "$$root/support/VERSION"; \
		git -C "$$root" init -q; git -C "$$root" add support/VERSION; \
		git -C "$$root" update-index --add --cacheinfo 160000,1111111111111111111111111111111111111111,src/infiltratr-common; \
		git -C "$$root" -c user.name=Qualification -c user.email=qualification@example.invalid commit -qm fixture; \
		printf 'invalid source payload\n' > "$$root/payload/VERSION"; \
		tar -czf "$$root/other.tar.gz" -C "$$root" payload; \
		digest=$$(printf 'expected content' | sha256sum | cut -d ' ' -f1); \
		(cd "$$root"; if env -u LSM_SOURCE_ARCHIVE_SHA256 -u LSM_COMMON_ARCHIVE_SHA256 "$$builder" missing.run; then exit 1; fi; \
		test ! -e missing.run; \
		LSM_SOURCE_ARCHIVE_SHA256="$$digest" LSM_COMMON_ARCHIVE_SHA256="$$digest" "$$builder" first.run; \
		LSM_SOURCE_ARCHIVE_SHA256="$$digest" LSM_COMMON_ARCHIVE_SHA256="$$digest" "$$builder" second.run; \
		cmp first.run second.run; bash -n first.run; \
		PATH=/nonexistent /bin/bash first.run --help >/dev/null); \
		printf '%s\n' '#!/bin/sh' 'while [ "$$#" -gt 0 ]; do' \
			'if [ "$$1" = --output ]; then shift; exec /bin/cp "$$QUALIFICATION_ARCHIVE" "$$1"; fi' \
			'shift; done; exit 1' > "$$root/bin/curl"; \
		chmod +x "$$root/bin/curl"; \
		mode=; if [ "$$(id -u)" = 0 ]; then mode=--system-package-mode; fi; \
		if QUALIFICATION_ARCHIVE="$$root/other.tar.gz" PATH="$$root/bin:$$PATH" \
			/bin/bash "$$root/first.run" $$mode > "$$root/result.log" 2>&1; then \
			echo "FAIL: installer accepted a wrong archive"; exit 1; \
		fi; \
		grep -Fq 'Unable to download the release source' "$$root/result.log"; \
		echo "PASS: deterministic installer, required digests and corrupt-source rejection"

portability-check:
	@set -eu; probe=$$(mktemp --suffix=.c); trap 'rm -f "$$probe" "$$probe.o"' EXIT; \
		printf '%s\n' '#include <stdint.h>' '#include <sys/types.h>' '#include <time.h>' \
			'_Static_assert(sizeof(off_t)>=8,"large file offsets");' \
			'_Static_assert(sizeof(time_t)>=8,"64-bit time");' 'int main(void){return 0;}' > "$$probe"; \
		$(CC) -std=c17 -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 -c "$$probe" -o "$$probe.o"; \
		if $(CC) -m32 -std=c17 -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 -c "$$probe" -o "$$probe.o"; then \
			echo "PASS: native and i386 large-file/time ABI"; \
		elif [ "$(REQUIRE_I386)" = 1 ]; then exit 1; \
		else echo "NOT QUALIFIED: i386 toolchain unavailable"; fi

sanitizer-check:
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		$(MAKE) BUILD_DIR=build-qualification-asan ENABLE_LTO=0 CFLAGS='-O1 -g' \
		CC='gcc -fsanitize=address,undefined -fno-omit-frame-pointer' qualification-check
	ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		$(MAKE) BUILD_DIR=build-qualification-asan ENABLE_LTO=0 CFLAGS='-O1 -g' \
		CC='gcc -fsanitize=address,undefined -fno-omit-frame-pointer' qualification-gui

coverage-check:
	$(MAKE) BUILD_DIR=build-qualification-coverage ENABLE_LTO=0 CFLAGS='-O0 -g' \
		CC='gcc --coverage' qualification-check qualification-gui
	@echo "Coverage data recorded for actual product translation units."

qualification-complete:
	@awk -F'|' 'NF!=2 || ($$2!="OPEN" && $$2!="QUALIFIED") {bad++} $$2=="OPEN" {print "NOT QUALIFIED: " $$1; missing++} END {if(missing || bad || NR!=15) {print missing+0 " outstanding domains, " bad+0 " invalid entries"; exit 1}}' support/qualification-scope.txt

native-installer: common-check $(NATIVE_INSTALLER_BUILDER)
	@set -eu; work=$$(mktemp -d); trap 'rm -rf "$$work"' EXIT; \
		source_revision=$$(git rev-parse --verify HEAD); \
		common_revision=$$(git rev-parse --verify HEAD:src/infiltratr-common); \
		for item in "System-Monitor:$$source_revision:source" "Libraries:$$common_revision:common"; do \
			repo=$${item%%:*}; rest=$${item#*:}; revision=$${rest%%:*}; name=$${rest#*:}; \
			curl --fail --show-error --location --proto '=https' --proto-redir '=https' \
				--connect-timeout 20 --max-time 180 --retry 3 \
				"https://codeload.github.com/Infiltrator-Projects/$$repo/tar.gz/$$revision" \
				--output "$$work/$$name.tar.gz"; \
			tar -tzf "$$work/$$name.tar.gz" >/dev/null; \
		done; \
		LSM_SOURCE_ARCHIVE_SHA256=$$(sha256sum "$$work/source.tar.gz" | cut -d ' ' -f1) \
		LSM_COMMON_ARCHIVE_SHA256=$$(sha256sum "$$work/common.tar.gz" | cut -d ' ' -f1) \
		SOURCE_DATE_EPOCH=$(DIST_SOURCE_DATE_EPOCH) ./$(NATIVE_INSTALLER_BUILDER)

native-command-audit:
	@matches=$$(grep -REn --include='*.c' --include='*.cpp' \
		--exclude='task_launcher.c' \
		'(^|[^[:alnum:]_])(popen|system|wordexp|g_spawn_[[:alnum:]_]*)[[:space:]]*[(]' src || true); \
	if [ -n "$$matches" ]; then \
		echo "Disallowed shell/command execution API found:"; echo "$$matches"; exit 1; \
	fi
	@matches=$$(grep -REn --include='*.c' --include='*.cpp' \
		'"/(usr/)?(bin|sbin)/(lspci|lshw|lsblk|systemctl|loginctl|nmcli|dmidecode|nvidia-smi|intel_gpu_top)"' src || true); \
	if [ -n "$$matches" ]; then \
		echo "Disallowed command-line telemetry path found:"; echo "$$matches"; exit 1; \
	fi
	@if grep -REn --include='*.c' --include='*.cpp' \
		'lib(udev|mount|sensors)\.so|udev_[[:alnum:]_]*[[:space:]]*[(]|sensors_[[:alnum:]_]*[[:space:]]*[(]' src; then \
		echo "Removed external hardware-library dependency found."; exit 1; \
	fi
	@if grep -REn --include='*.c' --include='*.h' \
		'#include[[:space:]]*<(bluetooth/(bluetooth|hci)|sys/capability)\.h>' src; then \
		echo "Removed BlueZ/libcap development-header dependency found."; exit 1; \
	fi
	@matches=$$(grep -REn --include='*.c' --include='*.cpp' \
		'(^|[^[:alnum:]_])(execv|execve|execl|execlp|execvp|posix_spawn|g_subprocess_[[:alnum:]_]*)[[:space:]]*[(]' src --exclude='temporal-packages.cpp' --exclude='check-published-temporal.cpp' || true); \
	if [ -n "$$matches" ]; then \
		echo "GUI application source must not launch executables:"; echo "$$matches"; exit 1; \
	fi
	@grep -q 'g_shell_parse_argv' src/task_launcher.c
	@grep -q 'g_spawn_async' src/task_launcher.c
	@! grep -En \
		'/(usr/)?bin/(ba)?sh|(^|[^[:alnum:]_])(popen|system|wordexp|execv|execve|execl|execlp|execvp|posix_spawn)[[:space:]]*[(]' \
		src/task_launcher.c
	@echo "Native command, dependency and executable-boundary audit passed."


install install-built uninstall:
	@echo "Use the Debian package or hardware-native .run installer." >&2
	@echo "Direct Make installation is intentionally disabled." >&2
	@exit 1

# Debian-family pure-GUI release package.
deb: $(TARGET) $(DEB_PACKAGE_BUILDER) $(BUILD_INFO) $(FONT_STAMP)
	./$(DEB_PACKAGE_BUILDER) $(VERSION) $(DEB_ARCH) $(DEB_OUTPUT)
	dpkg-deb --info $(DEB_OUTPUT) >/dev/null
	dpkg-deb --contents $(DEB_OUTPUT) > $(BUILD_DIR)/deb-contents.txt
	grep -q 'Programs/System Monitor$$' $(BUILD_DIR)/deb-contents.txt
	grep -q 'etc/profile.d/91-infiltrator-system-monitor-path.sh$$' $(BUILD_DIR)/deb-contents.txt
	grep -q 'usr/lib/system-monitor/ensure-extended-fonts$$' $(BUILD_DIR)/deb-contents.txt
	grep -q 'usr/lib/system-monitor/font-seed.tar.xz$$' $(BUILD_DIR)/deb-contents.txt
	@for dir in Programs System/Commands System/Libraries System/Devices System/Libraries/Filesystems System/Kernel System/Installation System/Kernel/Firmware System/Libraries/Calendars System/Libraries/Clocks System/Resources/Fonts System/Resources/Locales System/Resources/Icons System/Resources/Themes System/Preferences Users Volumes Temporary; do \
		grep -q "$$dir/$$" $(BUILD_DIR)/deb-contents.txt || exit 1; \
	done
	@! grep -q 'usr/bin/system-monitor$$' $(BUILD_DIR)/deb-contents.txt
	@! grep -q 'System/Programs/' $(BUILD_DIR)/deb-contents.txt
	@! grep -q 'usr/share/fonts/truetype/system-monitor/' $(BUILD_DIR)/deb-contents.txt
	@depends="$$(dpkg-deb -f $(DEB_OUTPUT) Depends)"; \
		printf '%s\n' "$$depends" | grep -Fq 'ca-certificates'; \
		printf '%s\n' "$$depends" | grep -Fq 'fontconfig'; \
		printf '%s\n' "$$depends" | grep -Fq 'xz-utils'; \
		printf '%s\n' "$$depends" | grep -Eq 'curl[[:space:]]*\|[[:space:]]*wget'
	grep -q 'usr/share/doc/system-monitor/copyright$$' $(BUILD_DIR)/deb-contents.txt
	grep -q 'usr/share/icons/hicolor/96x96/apps/system-monitor.png$$' \
		$(BUILD_DIR)/deb-contents.txt
	grep -q 'usr/share/app-install/icons/system-monitor.png$$' \
		$(BUILD_DIR)/deb-contents.txt
	@test "$$(awk '$$1 ~ /^-/ && $$1 ~ /x/ {sub(/^[^ ]+ +[^ ]+ +[^ ]+ +[^ ]+ +[^ ]+ +/, "");print}' \
		$(BUILD_DIR)/deb-contents.txt | \
		grep -Ev '^\./(Programs/System Monitor|usr/lib/system-monitor/ensure-extended-fonts)$$' | wc -l)" -eq 0
	@! grep -Eq '(libexec|polkit|rules\.d|Configure-Hardware|Run-Linux)' \
		$(BUILD_DIR)/deb-contents.txt
	@repro='$(BUILD_DIR)/deb-reproducibility-check.deb'; \
		rm -f "$$repro"; sleep 1; \
		./$(DEB_PACKAGE_BUILDER) $(VERSION) $(DEB_ARCH) "$$repro" >/dev/null; \
		cmp -s $(DEB_OUTPUT) "$$repro" || { \
			echo "Debian package reproducibility check failed." >&2; \
			rm -f "$$repro"; exit 1; \
		}; \
		rm -f "$$repro"
	@echo "Pure-GUI and byte-reproducible Debian package validation passed: $(DEB_OUTPUT)"

clean:
	rm -rf $(BUILD_DIR)

dist: common-check clean
	@command -v zip >/dev/null 2>&1 || { \
		echo "zip is required to create the optional source archive." >&2; exit 1; \
	}
	@tmp=$$(mktemp -d); root="$$tmp/System-Monitor-$(VERSION)-source"; \
		mkdir -p "$$root"; \
		tar --exclude-vcs --exclude='./build' --exclude='./build-*' \
			--exclude='*.deb' --exclude='*.run' --exclude='*.exe' --exclude='*.tar.gz' --exclude='*.zip' \
			-cf - . | tar -xf - -C "$$root"; \
		find "$$root" -exec touch -h -d '@$(DIST_SOURCE_DATE_EPOCH)' {} +; \
		rm -f "$(CURDIR)/$(SOURCE_ZIP)"; \
		(cd "$$tmp" && find "System-Monitor-$(VERSION)-source" -print | \
			LC_ALL=C sort | zip -X -q "$(CURDIR)/$(SOURCE_ZIP)" -@); \
		rm -rf "$$tmp"
	@echo "Created deterministic optional source archive: $(SOURCE_ZIP)"

release: deb native-installer
	@echo "Release artifacts created: $(DEB_OUTPUT), system-monitor-$(VERSION)-native-installer.run"


# New outcome-oriented qualification; link exactly the production objects,
# excluding only the executable entry point. No substitute GTK headers.
QUALIFICATION_OBJECTS := $(filter-out $(BUILD_DIR)/main.o,$(OBJECTS))
.PHONY: qualification-check qualification-workers qualification-gui qualification-temporal qualification-network qualification-workers-sustained
$(BUILD_DIR)/qualification-linux: support/tests/qualification_linux.c $(QUALIFICATION_OBJECTS) $(INFILTRATR_COMMON_ARCHIVE) $(FONT_STAMP)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_WARNINGS) -c $< -o $(BUILD_DIR)/qualification-linux.o
	$(APP_LINKER) $(BUILD_DIR)/qualification-linux.o $(QUALIFICATION_OBJECTS) $(INFILTRATR_COMMON_ARCHIVE) $(LDFLAGS) $(LDLIBS) -o $@
qualification-check: $(BUILD_DIR)/qualification-linux
	timeout 90s ./$(BUILD_DIR)/qualification-linux
qualification-workers: $(BUILD_DIR)/qualification-linux
	timeout 90s ./$(BUILD_DIR)/qualification-linux --workers
qualification-gui: $(BUILD_DIR)/qualification-linux
	timeout 90s xvfb-run -a -s '-screen 0 1024x768x24' ./$(BUILD_DIR)/qualification-linux --gui
qualification-temporal: $(BUILD_DIR)/qualification-linux
	timeout 90s ./$(BUILD_DIR)/qualification-linux --temporal
qualification-network: $(BUILD_DIR)/qualification-linux
	timeout 90s sudo unshare --mount --net --propagation private bash -ec 'mount -t sysfs -o ro,nosuid,nodev,noexec sysfs /sys; ip link add lsmqa0 address 02:00:00:00:00:11 type veth peer name lsmqa1 address 02:00:00:00:00:22; ip link set lsmqa0 up; ip link set lsmqa1 up; exec env ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 "$(abspath $(BUILD_DIR)/qualification-linux)" --network-workload'
qualification-workers-sustained: $(BUILD_DIR)/qualification-linux
	timeout 90s ./$(BUILD_DIR)/qualification-linux --workers-sustained
