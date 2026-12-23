# rice-terminal
#
# Clang, size first. Builds the console router and the GUI; `make size`
# fails when the two binaries together exceed 1 MiB.

CC          := clang
SIZE_LIMIT  ?= 1048576

WARN        := -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes
CFLAGS      ?= -std=c11 -Os -flto -ffunction-sections -fdata-sections \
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
               src/main.c src/pty_win32.c src/router_win32.c \
               src/session_cli_win32.c src/session_win32.c
GUI_SRC     := src/config_win32.c src/console_win32.c src/cursor_win32.c \
               src/gui_win32.c src/pty_win32.c src/router_win32.c src/term.c

.PHONY: all run gui size check clean

all: $(BIN) $(GUI)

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

size: $(BIN) $(GUI)
ifeq ($(OS),Windows_NT)
	@powershell -NoProfile -Command \
	  "$$a=(Get-Item '$(BIN)').Length; $$b=(Get-Item '$(GUI)').Length; $$t=$$a+$$b; \
	   'rice.exe     {0,10:N0} bytes ({1,6:N1} KiB)' -f $$a,($$a/1KB); \
	   'rice-gui.exe {0,10:N0} bytes ({1,6:N1} KiB)' -f $$b,($$b/1KB); \
	   'total        {0,10:N0} bytes ({1,6:N1} KiB) / {2:N0} KiB budget' -f $$t,($$t/1KB),($(SIZE_LIMIT)/1KB); \
	   if ($$t -gt $(SIZE_LIMIT)) { Write-Error 'binaries exceed size budget'; exit 1 }"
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

clean:
ifeq ($(OS),Windows_NT)
	@if exist build rmdir /s /q build
else
	@rm -rf build
endif
