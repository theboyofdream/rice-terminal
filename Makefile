# rice-terminal
#
# Clang, size first. Builds the CLI router; the window front end is
# archived for now and builds on demand with `make gui`. `make size`
# fails when rice.exe exceeds 200 KiB. `make` (all) also installs the
# fresh binary, so the next test always runs the new version.

CC          := clang
SIZE_LIMIT  ?= 204800

WARN        := -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes
CFLAGS      ?= -std=c11 -Oz -flto -ffunction-sections -fdata-sections \
               -fno-asynchronous-unwind-tables -fomit-frame-pointer $(WARN)
CPPFLAGS    ?= -Iinclude
LDFLAGS     ?= -fuse-ld=lld -Wl,--gc-sections -s

ifdef OS
  TARGET    := --target=x86_64-w64-mingw32
  EXE       := .exe
  BIN       := build/rice$(EXE)
  GUI       := build/rice-gui$(EXE)
  LDLIBS    := -lshell32 -ladvapi32 -lole32 -luuid
  GUILIBS   := -lgdi32
else
  TARGET    :=
  EXE       :=
  BIN       := build/rice
  GUI       :=
  LDLIBS    :=
  GUILIBS   :=
endif

HEADERS     := $(wildcard include/rice/*.h)
CONSOLE_SRC := src/config_win32.c src/console_win32.c src/install_win32.c \
               src/main.c src/path_win32.c src/pty_win32.c src/router_win32.c \
               src/session_cli_win32.c src/session_win32.c
GUI_SRC     := src/config_win32.c src/console_win32.c src/gui/cursor_win32.c \
               src/gui/gui_win32.c src/gui/term.c src/path_win32.c \
               src/pty_win32.c src/router_win32.c

.PHONY: all run gui size check install uninstall rebuild clean

# Build, then refresh the installed copy: testing always runs the new one.
all: $(BIN) install

$(BIN): $(CONSOLE_SRC) $(HEADERS)
ifeq ($(OS),Windows_NT)
	@if not exist build mkdir build
else
	@mkdir -p build
endif
	$(CC) $(TARGET) $(CPPFLAGS) $(CFLAGS) $(CONSOLE_SRC) -o $@ $(LDFLAGS) $(LDLIBS)

$(GUI): $(GUI_SRC) $(HEADERS)
	@if not exist build mkdir build
	$(CC) $(TARGET) $(CPPFLAGS) $(CFLAGS) $(GUI_SRC) -o $@ $(LDFLAGS) -mwindows $(GUILIBS)

run: $(BIN)
	@$(BIN)

gui: $(GUI)
	@$(GUI)

# Per-user install, no admin rights: binaries, PATH, shortcuts and the
# uninstall entry (see docs/install-plan.md). Part of `all`, so a plain
# `make` is enough to test the new build.
install: $(BIN)
	@$(BIN) install

uninstall: $(BIN)
	@$(BIN) uninstall

size: $(BIN)
ifeq ($(OS),Windows_NT)
	@powershell -NoProfile -Command \
	  "$$a=(Get-Item '$(BIN)').Length; \
	   'rice.exe {0,10:N0} bytes ({1,6:N1} KiB) / {2:N0} KiB budget' -f $$a,($$a/1KB),($(SIZE_LIMIT)/1KB); \
	   if ($$a -gt $(SIZE_LIMIT)) { Write-Error 'binary exceeds size budget'; exit 1 }"
else
	@sz=$$(stat -c%s $(BIN)); echo "$$sz bytes / $(SIZE_LIMIT) budget"; \
	 test $$sz -le $(SIZE_LIMIT) || { echo "binary exceeds size budget"; exit 1; }
endif

# Builds to a scratch directory (a running rice locks build/), checks the
# size budget and runs the line editor harness.
check:
ifeq ($(OS),Windows_NT)
	@powershell -NoProfile -ExecutionPolicy Bypass -File scripts/check.ps1 -Budget $(SIZE_LIMIT)
else
	@echo "check needs PowerShell (Windows)" && exit 1
endif

# From scratch (installs too, through all).
rebuild:
	$(MAKE) clean
	$(MAKE) all

clean:
ifeq ($(OS),Windows_NT)
	@if exist build rmdir /s /q build
else
	@rm -rf build
endif
