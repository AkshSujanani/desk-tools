CXX      ?= g++
CXXFLAGS ?= -O2 -Wall -Wextra
PREFIX   ?= $(HOME)/.local

NCURSES_CFLAGS := $(shell pkg-config --cflags ncursesw 2>/dev/null)
NCURSES_LIBS   := $(shell pkg-config --libs ncursesw 2>/dev/null || echo -lncursesw)

SRC := $(wildcard src/*.cpp)
OBJ := $(SRC:src/%.cpp=build/%.o)

all: cli-swarm

cli-swarm: $(OBJ)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $(OBJ) $(NCURSES_LIBS)

build/%.o: src/%.cpp
	@mkdir -p build
	$(CXX) -std=c++20 $(CXXFLAGS) $(NCURSES_CFLAGS) -MMD -MP -c -o $@ $<

-include $(OBJ:.o=.d)

install: all
	install -Dm755 cli-swarm $(DESTDIR)$(PREFIX)/bin/cli-swarm

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/cli-swarm

test: all
	./tests/test.sh

clean:
	rm -rf build cli-swarm

.PHONY: all install uninstall test clean
