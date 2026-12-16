CXX ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra
LDFLAGS ?= -pthread

# Build hardening (always on, on top of whatever CXXFLAGS/LDFLAGS the user
# passes):
#   -fstack-protector-strong  stack canaries against buffer overflows
#   -D_FORTIFY_SOURCE=2       checked libc string/buffer functions (needs -O2,
#                             which CXXFLAGS already sets)
#   -Wl,-z,relro,-z,now       full RELRO: GOT read-only + bind-now, so the
#                             loader cannot be tricked into late relocations
HARDENING_CXX := -fstack-protector-strong -D_FORTIFY_SOURCE=2
HARDENING_LD  := -Wl,-z,relro,-z,now

# Shared libraries (identical for both binaries - no code duplication).
LIB_SRC := src/http.cpp
LIB_HDR := src/http.hpp src/json.hpp

# llama-tui: chat client
TUI_SRC := src/main.cpp
# llama-stats: read-only dashboard (uses the shared http/json libs)
STATS_SRC := src/stats_main.cpp src/prom.cpp src/stats.cpp src/render.cpp src/tui.cpp
STATS_HDR := src/prom.hpp src/stats.hpp src/render.hpp src/tui.hpp

# Statically linked: the binary has no runtime dependencies and therefore runs
# on any Linux distribution (not just Alpine/musl).
#
# Note: build against musl (Alpine). musl has no NSS modules, so getaddrinfo()
# works in a static binary - a known problem of statically linked glibc
# binaries does not apply here. With glibc the link prints a getaddrinfo
# warning and name resolution needs the matching glibc at runtime (numeric IPs
# and /etc/hosts-only setups usually still work); on glibc older than 2.34
# std::thread in a static binary may additionally need
#   -Wl,--whole-archive -lpthread -Wl,--no-whole-archive
# (pass it via LDFLAGS). Use `make dynamic` for glibc systems.
#
# -static-pie: statically linked AND position-independent, so the kernel can
# still apply ASLR to the binary (a plain -static -no-pie ELF is loaded at a
# fixed address). musl and modern glibc/binutils support it. If your toolchain
# lacks static-PIE support, fall back to the classic (non-ASLR) static ELF:
#   make STATIC_FLAGS="-static -no-pie"
STATIC_FLAGS := -static-pie

all: llama-tui llama-stats

llama-tui: $(TUI_SRC) $(LIB_SRC) $(LIB_HDR)
	$(CXX) $(CXXFLAGS) $(HARDENING_CXX) $(STATIC_FLAGS) $(LDFLAGS) $(HARDENING_LD) -o $@ $(TUI_SRC) $(LIB_SRC)

# Standalone static binary for the dashboard; shares http/json with llama-tui.
llama-stats: $(STATS_SRC) $(LIB_SRC) $(LIB_HDR) $(STATS_HDR)
	$(CXX) $(CXXFLAGS) $(HARDENING_CXX) $(STATIC_FLAGS) $(LDFLAGS) $(HARDENING_LD) -o $@ $(STATS_SRC) $(LIB_SRC)

# Release build: static + stripped (smaller)
release: all
	strip llama-tui llama-stats

# Dynamically linked builds (development/debugging, or glibc systems).
# Each has its own output name so it never shadows the static binary in make's
# up-to-date check.
llama-tui-dynamic: $(TUI_SRC) $(LIB_SRC) $(LIB_HDR)
	$(CXX) $(CXXFLAGS) $(HARDENING_CXX) $(LDFLAGS) $(HARDENING_LD) -o $@ $(TUI_SRC) $(LIB_SRC)

llama-stats-dynamic: $(STATS_SRC) $(LIB_SRC) $(LIB_HDR) $(STATS_HDR)
	$(CXX) $(CXXFLAGS) $(HARDENING_CXX) $(LDFLAGS) $(HARDENING_LD) -o $@ $(STATS_SRC) $(LIB_SRC)

dynamic: llama-tui-dynamic llama-stats-dynamic

clean:
	rm -f llama-tui llama-tui-dynamic llama-stats llama-stats-dynamic

# Run the whole test suite (builds first, then every suite; see
# test/run_tests.py). Each suite is self-contained - it starts the mock
# servers it needs on free ports.
test:
	python3 test/run_tests.py

# Regenerate the README screenshots (docs/screenshots/*.png). Needs the
# dynamic build and Pillow (pip install pillow). Uses the mock servers;
# screenshots-live does the same against a real llama-server instead
# (LLAMA_LIVE_URL, default http://llama:8080).
screenshots: llama-tui-dynamic
	python3 test/tools/capture_screenshots.py

screenshots-live: llama-tui-dynamic
	python3 test/tools/capture_screenshots.py --live

.PHONY: all release dynamic clean test screenshots screenshots-live