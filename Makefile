# rice-terminal
#
# Clang, size first. Fails the `size` target above 1 MiB.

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
  LDLIBS    := -lshell32
else
  TARGET    :=
  EXE       :=
  BIN       := build/rice
  LDLIBS    :=
endif

SRC         := $(wildcard src/*.c)

.PHONY: all run size clean

all: $(BIN)

$(BIN): $(SRC)
ifeq ($(OS),Windows_NT)
	@if not exist build mkdir build
else
	@mkdir -p build
endif
	$(CC) $(TARGET) $(CPPFLAGS) $(CFLAGS) $(SRC) -o $@ $(LDFLAGS) $(LDLIBS)

run: $(BIN)
	@$(BIN)

size: $(BIN)
ifeq ($(OS),Windows_NT)
	@powershell -NoProfile -Command \
	  "$$s=(Get-Item '$(BIN)').Length; '{0:N0} bytes ({1:N1} KiB) / {2:N0} KiB budget' -f $$s,($$s/1KB),($(SIZE_LIMIT)/1KB); \
	   if ($$s -gt $(SIZE_LIMIT)) { Write-Error 'binary exceeds size budget'; exit 1 }"
else
	@sz=$$(stat -c%s $(BIN)); echo "$$sz bytes / $(SIZE_LIMIT) budget"; \
	 test $$sz -le $(SIZE_LIMIT) || { echo "binary exceeds size budget"; exit 1; }
endif

clean:
ifeq ($(OS),Windows_NT)
	@if exist build rmdir /s /q build
else
	@rm -rf build
endif
