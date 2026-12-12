CXX ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra
LDFLAGS ?= -pthread

SRC := src/main.cpp src/http.cpp
HDR := src/http.hpp src/json.hpp

# Statisch gelinkt: Das Binary hat keine Laufzeitabhaengigkeiten und laeuft
# damit auf jeder Linux-Distribution (nicht nur Alpine/musl).
#
# Hinweis: Gebaut wird gegen musl (Alpine). musl hat keine NSS-Module,
# deshalb funktioniert getaddrinfo() auch im statischen Binary - ein
# bekanntes Problem statisch gelinkter glibc-Binaries faellt hier weg.
# -no-pie ergibt das klassische, universalste "statically linked"-ELF.
STATIC_FLAGS := -static -no-pie

llama-tui: $(SRC) $(HDR)
	$(CXX) $(CXXFLAGS) $(STATIC_FLAGS) $(LDFLAGS) -o $@ $(SRC)

# Release-Build: statisch + gestrippt (kleiner)
release: llama-tui
	strip llama-tui

# Dynamisch gelinkter Build (nur fuer Entwicklung/Debugging);
# ueberschreibt llama-tui.
dynamic: $(SRC) $(HDR)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o llama-tui $(SRC)

clean:
	rm -f llama-tui

.PHONY: release dynamic clean