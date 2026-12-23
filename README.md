# rice-terminal

A terminal emulator written in C.

**Status: working command router, in the host terminal or its own window.** Type
a command and rice runs it in the shell that understands it — `dir` goes to
`cmd.exe`, `Get-ChildItem` goes to PowerShell — and streams the output back.
REPLs like `node`, `python` and `cmd` take over until you exit them.

The CLI is the focus: the window front end (`rice-gui`) is archived for now
and builds on demand with `make gui`. When it comes back it should sit on top
of the CLI, like `git-gui` sits on `git`, not share its router internals.

Two front ends share the same classifier and dispatcher:

| binary         | what it is                                                        |
|----------------|-------------------------------------------------------------------|
| `rice.exe`     | runs inside the terminal you already use (Windows Terminal, conhost) |
| `rice-gui.exe` | archived: owns a window - GDI renderer, cell grid, VT parser, ConPTY children |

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

- **Size** — the CLI binary under 200 KiB, checked by `make size`
  (~114 KiB today).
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
make            # build/rice.exe
make gui        # the archived window front end, on demand
make run        # build and start the router in this terminal
make size       # rice.exe against the 200 KiB budget
make check      # syntax check, scratch build, size gate and editor tests
make clean
```

## Install

```sh
rice install            # per-user install, no admin rights
rice uninstall          # remove it again (--purge also drops cache/config)
```

`install` (alias `setup`) copies the binaries to `%LOCALAPPDATA%\rice\bin`,
adds that directory to your user `PATH`, creates Start menu shortcuts (so
"rice" is searchable), and registers an uninstall entry. The same binary is
reachable as `rice`, `rt` and `rice-terminal` (`cmd` is not aliased on
purpose: it would shadow the real command shell). Cache and config
live next to it under `%LOCALAPPDATA%\rice`. Open a new terminal afterwards
to pick up the PATH. See [docs/install-plan.md](docs/install-plan.md) for the
layout and registry footprint.

## Usage

Console front end:

```sh
rice                        # router prompt
rice -x "Get-ChildItem"     # route one command and exit
rice -s pwsh                # pin PowerShell for the whole session
rice -s cmd                 # pin cmd
rice -c "dir"               # one command in the pinned shell
rice -n "build server"      # label the recorded session
rice --no-session           # run without recording anything
```

The router prompt has its own line editor: arrows (Ctrl+Left/Right by word),
Home/End, Delete, Ctrl+A/E/B/F/U/K/W/P/N/T/D/L, Ctrl+R for reverse history
search, Ctrl+C to cancel the line, Ctrl+V to paste, and Tab completes file and
directory paths relative to the working directory plus PATH commands for the
first word. A unique match is
inserted (directories get a trailing `\`), several matches first extend to
their longest common prefix, and a second Tab with no typing in between
lists the candidates, ranked by how often you use them. Matching entries of
a path token are listed under the prompt as you type (Enter navigates, Tab
completes, Space completes a highlighted entry, Right walks in and Left
backs out, Esc closes). Executed lines
feed a session history, and the rest of the most recent entry that extends
the line is shown after the cursor as dim ghost text: Right at the end of
the line accepts it, Esc dismisses it. The usage line of the command word is
shown dim under the prompt, cached from background help probes. Unbound
control keys show as `^X` instead of vanishing. `-x` keeps the host
terminal's own line editing. See [docs/features.md](docs/features.md) for
the full inventory.

At the prompt, a command with no pipes or redirection runs attached to the
terminal, so progress bars, colours, pagers and password prompts render as
in a normal console; `a | b`, `> file` and friends keep the captured path.
REPLs and other interactive programs (node, ssh, vim, less...) are always
attached.

On exit, if `cd` moved the working directory, rice prints the line that
applies it (`cd /d` for cmd, `Set-Location` for PowerShell, told from the
process tree); it never starts a nested shell. The installed wrappers do
this for you: `rice.cmd` and the PowerShell `rice` function change the
calling shell's directory after rice exits, so you land where you left off.

Window (archived - `make gui` builds it):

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

Select text by dragging with the mouse. Ctrl+Shift+C copies it (Ctrl+C also
works at the prompt), right-click copies a selection or pastes when there is
none, and Esc clears it. Text zoom works like a browser: Ctrl+= or Ctrl++ to
zoom in, Ctrl+- to zoom out, Ctrl+0 to reset, and Ctrl+wheel for the same
without the keyboard.

Scrollback keeps up to 2,000 lines that scrolled off the top of the window
(bounded at 262,144 cells, about 4 MiB). Scroll with the mouse wheel, or
Shift+PageUp / Shift+PageDown to move most of a screen at a time and
Shift+Home / Shift+End to jump to the oldest kept line or back to the live
screen. Selection and copy work on the scrolled-back view. Typing snaps back
to the bottom, and incoming output does not move a view that is already
scrolled back. A full-screen clear (ED 2, as sent by `cls` and on child
start) preserves the screen in scrollback; ED 3 clears it.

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

`set NAME=VALUE` is applied by rice itself so the variable lasts longer than
the command; everything else follows the table.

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
- `set NAME=VALUE`, `set "NAME=VALUE"`, `set NAME=` — change or remove an
  environment variable for the rest of the session.
- `cls`, `clear` — clear the screen.
- `help [word]` — list, show or search the cached command usage lines,
  options and help text (`cmd: help x` reaches cmd's own help).
- `exit`, `quit` — leave rice (in the window, close it).

## Sessions

Every console run is recorded as a session under
`%LOCALAPPDATA%\rice\sessions\<id>` unless you pass `--no-session`. A session
has an append-only journal (input, output, lifecycle), an atomically replaced
metadata snapshot and an exclusive OS lock held by the rice process that owns
it. Crashed sessions are recovered lazily: the next writer discards only an
incomplete trailing record, marks the orphaned run as exited and keeps the
history. Disposable runs (`-x`, `-c`) close when they finish; interactive
ones stay readable. (The GUI front end will record its own sessions when tabs
arrive; for now this is the console build.)

```sh
rice sessions                  # list (also: --json, --state, --type)
rice sessions show 01J8        # metadata; unique id prefix or @name
rice sessions preview 01J8     # replay the recorded output
rice sessions preview 01J8 --text --follow
rice sessions rename 01J8 "api server"
rice sessions delete 01J8
rice sessions prune --dry-run  # retention / size limits
```

`preview` replays the journal through the terminal: `--raw` includes input,
`--text` strips ANSI sequences, `--follow` keeps reading while the owner
appends. Read-only commands never take the lock, so they work on a live
session; `delete` and `prune` skip sessions that are in use.

Limits are read from `config.ini` (`%LOCALAPPDATA%\rice\config\`) when a
session starts:

```ini
[session]
journal     = on          ; off records metadata and lifecycle only
retention   = forever     ; or 7d, 12h...
max_total   = 0           ; bytes across all sessions, 0 = unlimited
max_session = 0           ; bytes per journal, 0 = unlimited
```

When `max_session` is reached the journal records a `TRUNCATED` marker and
stops storing output while the session keeps running. `prune` only removes
closed sessions, oldest first.

## Persistent PowerShell session

The first PowerShell command starts one `pwsh` process that stays alive for
the rest of the session, so later commands skip its startup cost. rice talks
to it over a named pipe while stdout is streamed as usual. Environment
variables flow in both directions:

```
D:\rice-terminal> set BUILD=release
D:\rice-terminal> echo %BUILD%
release
D:\rice-terminal> Write-Output $env:BUILD
release
D:\rice-terminal> $env:MODE = 'fast'
D:\rice-terminal> set MODE
MODE=fast
```

`set` without `=`, `set /a`, `set /p` and anything with a pipe or redirection
still goes to `cmd.exe` itself, so its options and query behaviour are
unchanged. `%NAME%` expands inside the value (including `%CD%`), and
`set NAME=` removes the variable. A PowerShell `Set-Location` updates rice's
working directory too.

Shell variables, functions and aliases are still per-command: each line runs
in a fresh script block. If the session is killed — Ctrl+C in the window, a
crash, or a command that calls `exit` — the next PowerShell command starts a
new one. Environment changes are already in rice and survive; session-only
state does not. The first PowerShell command pays the startup once; after
that, short commands return immediately.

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
  config.h        config.ini keys and loader
  path.h          shared path joins
  pty.h           pseudo terminal
  console.h       host terminal: modes, UTF-8 output, line input
  router.h        command router and host I/O contract
  session.h       file-backed session records and their CLI
  install.h       per-user install and uninstall
  cursor.h        mouse cursor themes (platform seam)
  term.h          cell grid + VT parser (renderer-agnostic)
src/
  main.c          CLI and mode selection
  router_win32.c  classifier, dispatcher, prompt, line editor, completion,
                  syntax hints, history, Ctrl+C handling
  config_win32.c  config.ini parser
  path_win32.c    path joins
  pty_win32.c     ConPTY spawn, reader thread, resize
  console_win32.c raw/line modes, VT output, UTF-8 <-> UTF-16, ConPTY adoption
  session_win32.c session directories, journal, lock, replay, pruning
  session_cli_win32.c  `rice sessions` commands
  install_win32.c per-user install, PATH, shortcuts, uninstall entry
  gui/            archived window front end (make gui)
    gui_win32.c   window, GDI renderer, line editor, ConPTY bridge
    term.c        UTF-8 VT parser, cursor, colours, alt screen
    cursor_win32.c mouse cursor themes
Makefile          clang + lld, CLI by default, 200 KiB size gate
```

The GUI talks to the router through `rice_router_io` (`write`, `read`,
`size`, `tty`, `attach`, `child`), so routing rules exist in exactly one
place. `term.c` has no Windows dependency; it turns bytes into cells and the
renderer decides how to draw them.

## Notes on encoding

- `cmd.exe` writes redirected output in the active output codepage (437 by
  default); rice converts it to UTF-8. If something ran `chcp`, the live
  codepage is used, and rice restores it after every child so one command
  cannot corrupt the next one's text. The window has no console to ask, so it
  sniffs instead: the first non-ASCII bytes of a child's output decide between
  UTF-8 (node, git, Go, Rust) and the OEM codepage (cmd builtins), and a
  sequence split across reads is carried over rather than mangled.
- PowerShell is told to emit UTF-8 (`[Console]::OutputEncoding`) and, for
  one-shot commands, the script is passed as a quoted `-Command` argument so
  quotes, backslashes and Unicode survive. `-EncodedCommand` is deliberately
  avoided: with redirected output it turns every error into CLIXML garbage.
- The persistent session gets commands base64-encoded over a named pipe and
  reports its exit code, working directory and environment diff in a
  RS-delimited marker that rice strips from the output. UTF-8 and ANSI colour
  pass through unchanged. Its stdin is `NUL`, so a command that insists on
  reading stdin (`Read-Host`, a bare REPL) fails instead of hanging.
- Console input is pinned to UTF-8 while rice runs and restored on exit.
- Under ConPTY (Windows Terminal, VS Code, this sandbox) the standard
  handles are pty pipes rather than console handles. rice reopens
  `CONIN$`/`CONOUT$` when running interactively so echo, line editing and
  interactive children behave like in a native console; `-x`/`-c` never do
  this, so redirection still works.
- The window is DPI aware: it scales its initial size and font with the
  monitor, and re-creates fonts on `WM_DPICHANGED`. Zoom multiplies the point
  size on top of that, so it survives a monitor change; the grid is re-shaped
  around the new cell size and the child is told about the resize.

## Unsupported commands

rice routes to cmd and PowerShell; it does not translate Unix commands.
`ls`, `ps` and `cat` work because PowerShell aliases them, but Unix flags
and third-party tools are not emulated. `ls -la`, `ps aux` and `env` fail
with the shell's own error message and a non-zero exit code, which is the
honest result. Use `Get-ChildItem -Force`, `Get-Process` and
`Get-ChildItem Env:` for those.

## Size

| build           | size      |
|-----------------|-----------|
| `rice.exe` (`-Oz -flto -s`) | ~114 KiB |

## Roadmap

1. POSIX backend behind the same `pty`/`console` interfaces.

Settings (prompt toggles, theme colours, shell paths, routing words, GUI
zoom, session limits) live in `config.ini` under
`%LOCALAPPDATA%\rice\config`; see [docs/features.md](docs/features.md).

## License

MIT — see [LICENSE](LICENSE).
