# rice-terminal

A terminal emulator written in C.

**Status: working command router with interactive programs.** Run `rice`,
type a command, and rice runs it in the shell that understands it — `dir`
goes to `cmd.exe`, `Get-ChildItem` goes to PowerShell — and streams the
output into the same window. REPLs like `node`, `python` and `cmd` take
over the terminal until you exit them.

```
D:\rice-terminal> dir | findstr Makefile
29-10-2026  12.32 AM             1,435 Makefile
D:\rice-terminal> node
Welcome to Node.js v24.22.1.
> 1 + 1
2
> .exit
D:\rice-terminal>
```

## Goals

- **Size** — under 1 MiB, checked by `make size` (~33 KiB today).
- **Speed** — direct pipes, no per-command terminal teardown, no copies.
- **Memory** — fixed buffers; nothing allocated per key or per line.
- **Customization** — themes, shell paths and rules (next).
- **Experience** — one prompt, real exit codes, correct cleanup.

## Requirements

- Clang 16+ and `lld`.
- Windows 10 1809+.
- MinGW-w64 headers/import libraries for `--target=x86_64-w64-mingw32`.
- PowerShell 7 (`pwsh`) for PowerShell routing; falls back to
  `powershell.exe` when 7 is not installed.

## Build

```sh
make            # build build/rice.exe
make run        # build and start the router
make size       # report size against the 1 MiB budget
make clean
```

## Usage

```sh
rice                        # router prompt
rice -x "Get-ChildItem"     # route one command and exit
rice -s pwsh                # pin PowerShell for the whole session
rice -s cmd                 # pin cmd
rice -c "dir"               # one command in the pinned shell
```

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
- `exit`, `quit` — leave rice.

Each routed command is a fresh process, so shell variables, functions and
aliases do **not** survive between commands. The working directory does,
because rice tracks it and passes it to every child.

## Interactive programs

Piped commands get an empty stdin, so a REPL would see EOF and exit
silently. Rice knows the usual suspects — `node`, `python`, `irb`, `sqlite3`,
`ssh`, `vim`, `less`, `cmd`, `pwsh`, `wsl`, and friends — and runs them
attached to the real console instead. They keep their own prompt, line
editing, colours and Ctrl+C; when they exit, rice's prompt returns.

```
node                # JS REPL, .exit to leave
python              # Python REPL, Ctrl+Z or exit() to leave
cmd                 # nested shell, exit to come back
tty: some-tool      # force the terminal for anything not in the list
```

Output is routed per command; interactivity is not mixed with it. `-x`
never hands over the terminal, so scripts and redirection keep working.

## Layout

```
include/rice/
  rice.h          version and helpers
  pty.h           pseudo terminal (pinned shell mode)
  console.h       host terminal: modes, UTF-8 output, line input
  router.h        command router entry points
src/
  main.c          CLI and mode selection
  router_win32.c  classifier, dispatcher, prompt, cwd tracking
  pty_win32.c     ConPTY spawn, reader thread, resize
  console_win32.c raw/line modes, VT output, UTF-8 <-> UTF-16, ConPTY adoption
Makefile          clang + lld, 1 MiB size gate
```

## Notes on encoding

- `cmd.exe` writes redirected output in the console's active output
  codepage (437 by default); rice converts it to UTF-8. If something ran
  `chcp`, the live codepage is used, and rice restores it after every child
  so one command cannot corrupt the next one's text.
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

## Unsupported commands

rice routes to cmd and PowerShell; it does not translate Unix commands.
`ls`, `ps` and `cat` work because PowerShell aliases them, but Unix flags
and third-party tools are not emulated. `ls -la`, `ps aux` and `env` fail
with the shell's own error message and a non-zero exit code, which is the
honest result. Use `Get-ChildItem -Force`, `Get-Process` and
`Get-ChildItem Env:` for those.

## Size

| build          | size    |
|----------------|---------|
| `-Os -flto -s` | ~33 KiB |

## Roadmap

1. Persistent PowerShell session to cut the ~700 ms startup per command.
2. Environment variable tracking between commands (`set`, `$env:`).
3. Config file: shell paths, routing rules, theme.
4. Cell grid renderer and scrollback.
5. POSIX backend behind the same `pty`/`console` interfaces.

## License

MIT — see [LICENSE](LICENSE).
