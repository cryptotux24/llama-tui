CXX ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra
LDFLAGS ?= -pthread

SRC := src/main.cpp src/http.cpp
HDR := src/http.hpp src/json.hpp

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
# -no-pie gives the classic, most universal "statically linked" ELF.
STATIC_FLAGS := -static -no-pie

llama-tui: $(SRC) $(HDR)
	$(CXX) $(CXXFLAGS) $(STATIC_FLAGS) $(LDFLAGS) -o $@ $(SRC)

# Release build: static + stripped (smaller)
release: llama-tui
	strip llama-tui

# Dynamically linked build (development/debugging, or glibc systems).
# Has its own output name so it never shadows the static binary in make's
# up-to-date check.
llama-tui-dynamic: $(SRC) $(HDR)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $(SRC)

dynamic: llama-tui-dynamic

clean:
	rm -f llama-tui llama-tui-dynamic

.PHONY: release dynamic clean
