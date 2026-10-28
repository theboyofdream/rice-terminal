# rice-terminal

A terminal emulator written in C.

**Status: working command router, in the host terminal or its own window.** Type
a command and rice runs it in the shell that understands it — `dir` goes to
`cmd.exe`, `Get-ChildItem` goes to PowerShell — and streams the output back.
REPLs like `node`, `python` and `cmd` take over until you exit them.

Two front ends share the same classifier and dispatcher:

| binary         | what it is                                                        |
|----------------|-------------------------------------------------------------------|
| `rice.exe`     | runs inside the terminal you already use (Windows Terminal, conhost) |
| `rice-gui.exe` | owns a window: GDI renderer, cell grid, VT parser, ConPTY children |

```
D:\rice-terminal> dir | findstr Makefile
29-10-2026  12.32 AM             1,435 Makefile
D:\rice-terminal> Get-Date -Format yyyy-MM-dd
2026-10-29
D:\rice-terminal> node
Welcome to Node.js v24.22.1.
> 1 + 1
2
> .exit
D:\rice-terminal>
```

## Goals

- **Size** — both binaries together under 1 MiB, checked by `make size`
  (~86 KiB today).
- **Speed** — direct pipes, no per-command terminal teardown, no copies.
- **Memory** — fixed buffers; nothing allocated per key or per line.
- **Customization** — themes, shell paths and rules (next).
- **Experience** — one prompt, real exit codes, correct cleanup.

## Requirements

- Clang 16+ and `lld`.
- Windows 10 1809+ (ConPTY).
- MinGW-w64 headers/import libraries for `--target=x86_64-w64-mingw32`.
- PowerShell 7 (`pwsh`) for PowerShell routing; falls back to
  `powershell.exe` when 7 is not installed.

## Build

```sh
make            # build/rice.exe and build/rice-gui.exe
make run        # build and start the router in this terminal
make gui        # build and start the window
make size       # report both binaries against the 1 MiB budget
make clean
```

## Usage

Console front end:

```sh
rice                        # router prompt
rice -x "Get-ChildItem"     # route one command and exit
rice -s pwsh                # pin PowerShell for the whole session
rice -s cmd                 # pin cmd
rice -c "dir"               # one command in the pinned shell
```

Window:

```sh
rice-gui                    # same router, own window
```

The window has its own line editor (arrows, Home/End/Delete, history with
Up/Down, Ctrl+A/E/U/K/W, paste with Ctrl+V, Ctrl+L to clear, Ctrl+D to close)
and renders ANSI colour, 256-colour and truecolour SGR, bold, dim, italic,
underline and reverse video. Interactive programs run under ConPTY, so their
prompts, colours, cursor addressing and alt screen work; resizing the window
resizes the child, and Ctrl+C goes to the program. Ctrl+C also interrupts a
running piped command by terminating its process tree.

Router commands:

| input            | where it runs | why                                  |
|------------------|---------------|--------------------------------------|
| `dir`, `copy`, `set`, `where` | cmd  | known cmd builtins / executables     |
| `Get-Date`, `Write-Host`      | pwsh | `Verb-Noun` cmdlet                   |
| `echo $env:USERNAME`          | pwsh | PowerShell variable syntax           |
| `echo %USERNAME%`             | cmd  | cmd variable syntax                  |
| `dir \| findstr x`            | cmd  | pipeline target is not a cmdlet      |
| `ls`, `cat`, `pwd`            | pwsh | PowerShell aliases for Unix habits   |
| anything else                 | cmd  | safe default                         |

Force a shell when the guess is wrong:

```
cmd: <command>     run in cmd.exe
ps: <command>      run in PowerShell
pwsh: <command>    run in PowerShell
tty: <command>     give the command the real terminal
```

Builtins handled by rice itself:

- `cd`, `chdir`, `sl`, `Set-Location` — the working directory persists across
  both shells and is shown in the prompt.
- `cls`, `clear` — clear the screen.
- `exit`, `quit` — leave rice (in the window, close it).

Each routed command is a fresh process, so shell variables, functions and
aliases do **not** survive between commands. The working directory does,
because rice tracks it and passes it to every child.

## Interactive programs

Piped commands get an empty stdin, so a REPL would see EOF and exit
silently. Rice knows the usual suspects — `node`, `python`, `irb`, `sqlite3`,
`ssh`, `vim`, `less`, `cmd`, `pwsh`, `wsl`, and friends — and runs them on a
real terminal. In the console build they attach to the console; in the window
they get a ConPTY. Either way they keep their own prompt, line editing,
colours and Ctrl+C, and rice's prompt returns when they exit.

```
node                # JS REPL, .exit to leave
python              # Python REPL, Ctrl+Z or exit() to leave
cmd                 # nested shell, exit to come back
tty: some-tool      # force a terminal for anything not in the list
```

Output is routed per command; interactivity is not mixed with it. `-x`
never hands over the terminal, so scripts and redirection keep working.

## Layout

```
include/rice/
  rice.h          version and helpers
  pty.h           pseudo terminal
  console.h       host terminal: modes, UTF-8 output, line input
  router.h        command router and host I/O contract
  term.h          cell grid + VT parser (renderer-agnostic)
src/
  main.c          CLI and mode selection
  router_win32.c  classifier, dispatcher, prompt, cwd tracking, PTY relay
  pty_win32.c     ConPTY spawn, reader thread, resize
  console_win32.c raw/line modes, VT output, UTF-8 <-> UTF-16, ConPTY adoption
  term.c          UTF-8 VT parser, cursor, colours, alt screen
  gui_win32.c     window, GDI renderer, line editor, ConPTY bridge
Makefile          clang + lld, two binaries, combined 1 MiB size gate
```

The GUI talks to the router through `rice_router_io` (`write`, `read`,
`size`, `tty`, `attach`, `child`), so routing rules exist in exactly one
place. `term.c` has no Windows dependency; it turns bytes into cells and the
renderer decides how to draw them.

## Notes on encoding

- `cmd.exe` writes redirected output in the active output codepage (437 by
  default); rice converts it to UTF-8. If something ran `chcp`, the live
  codepage is used, and rice restores it after every child so one command
  cannot corrupt the next one's text. The window has no console, so cmd
  output there uses the OEM codepage; use `pwsh:` for Unicode when you need
  it.
- PowerShell is told to emit UTF-8 (`[Console]::OutputEncoding`, restored by
  rice afterwards) and the script is passed as a quoted `-Command`
  argument, so quotes, backslashes and Unicode survive. `-EncodedCommand`
  is deliberately avoided: with redirected output it turns every error into
  CLIXML garbage.
- Console input is pinned to UTF-8 while rice runs and restored on exit.
- Under ConPTY (Windows Terminal, VS Code, this sandbox) the standard
  handles are pty pipes rather than console handles. rice reopens
  `CONIN$`/`CONOUT$` when running interactively so echo, line editing and
  interactive children behave like in a native console; `-x`/`-c` never do
  this, so redirection still works.
- The window is DPI aware: it scales its initial size and font with the
  monitor, and re-creates fonts on `WM_DPICHANGED`.

## Unsupported commands

rice routes to cmd and PowerShell; it does not translate Unix commands.
`ls`, `ps` and `cat` work because PowerShell aliases them, but Unix flags
and third-party tools are not emulated. `ls -la`, `ps aux` and `env` fail
with the shell's own error message and a non-zero exit code, which is the
honest result. Use `Get-ChildItem -Force`, `Get-Process` and
`Get-ChildItem Env:` for those.

## Size

| build           | size    |
|-----------------|---------|
| `rice.exe`      | ~34 KiB |
| `rice-gui.exe`  | ~52 KiB |
| both (`-Os -flto -s`) | ~86 KiB |

## Roadmap

1. Persistent PowerShell session to cut the ~700 ms startup per command.
2. Environment variable tracking between commands (`set`, `$env:`).
3. Config file: shell paths, routing rules, theme.
4. Scrollback, selection and copy in the window.
5. POSIX backend behind the same `pty`/`console` interfaces.

## License

MIT — see [LICENSE](LICENSE).
