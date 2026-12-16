CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -Werror -std=gnu11
SANFLAGS = -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Wall -Wextra -Werror -std=gnu11

HAS_SAN := $(shell printf 'int main(void){return 0;}\n' | $(CC) -x c - -fsanitize=address,undefined -o /dev/null 2>/dev/null && echo 1 || echo 0)

TARGETS = test_core
ifeq ($(HAS_SAN),1)
TARGETS += test_core_san
endif

HAS_CLI_SRC := $(shell [ -f ../powertune.c ] && grep -q -- '--root' ../powertune.c && echo 1 || echo 0)
ifeq ($(HAS_CLI_SRC),1)
TARGETS += powertune_cli
endif

all: $(TARGETS)

test_core: test_core.c ../core.c ../core.h
	$(CC) $(CFLAGS) -I.. -o $@ test_core.c ../core.c

test_core_san: test_core.c ../core.c ../core.h
	$(CC) $(SANFLAGS) -I.. -o $@ test_core.c ../core.c

powertune_cli: ../powertune.c ../core.c ../core.h
	$(CC) $(CFLAGS) -I.. -o $@ ../powertune.c ../core.c

test: $(TARGETS)
	./test_core
ifeq ($(HAS_SAN),1)
	./test_core_san
else
	@echo "NOTE: ASan/UBSan not supported by $(CC), skipping sanitized run"
endif
ifeq ($(HAS_CLI_SRC),1)
	POWERTUNE_BIN=./powertune_cli bash ./test_cli.sh
else ifneq ($(wildcard ../powertune),)
	@if ../powertune --help 2>&1 | grep -q -- '--root'; then \
		POWERTUNE_BIN=../powertune bash ./test_cli.sh; \
	else \
		echo "SKIP: ../powertune not built with --root CLI support yet"; \
	fi
else
	@echo "SKIP: ../powertune not present yet"
endif

clean:
	rm -f test_core test_core_san powertune_cli

.PHONY: all test clean
