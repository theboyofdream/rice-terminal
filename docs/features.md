# rice features and behavior

Current inventory of what rice does, as of version 0.6.0 (2026-12-23).
Planned work is listed at the end; it is not implemented yet.

## Two front ends

| binary         | what it is                                                          |
|----------------|---------------------------------------------------------------------|
| `rice.exe`     | runs inside the terminal you already use (Windows Terminal, conhost) |
| `rice-gui.exe` | archived for now: own window, GDI renderer, cell grid, VT parser, ConPTY children |

The CLI is the product. The window front end is archived (`make gui` builds
it on demand) and, when it returns, should sit on top of the CLI like
`git-gui` on `git` instead of sharing the router's internals.

Both share the same router today. The router prompt owns the terminal in raw
mode and runs its own line editor on top of it.

## Router prompt

- One prompt (default `cwd> `, cyan; the format is configurable) routes each
  line to the shell that understands it: cmd syntax to `cmd.exe`, PowerShell
  cmdlets to `pwsh`.
- Explicit prefixes override the guess: `cmd:`, `pwsh:`, `ps:`, and `tty:`
  (force a real terminal for the command).
- Classification is heuristic: `Verb-Noun` cmdlets, `$`, `::`, backticks,
  `@{}`, `@(`, PowerShell operators, pipelines whose target is a cmdlet,
  PowerShell aliases (`ls`, `cat`, `pwd`, ...), known cmd words, else cmd.
- Builtins handled by rice itself:
  - `cd`, `chdir`, `sl`, `Set-Location` - the working directory persists
    across both shells and is shown in the prompt.
  - drive change (`D:`).
  - `cls`, `clear`.
  - `set NAME=VALUE`, `set "NAME=VALUE"`, `set NAME=` - applied to rice and
    forwarded to the PowerShell session.
  - `exit`, `quit`.
- Output is routed per command: simple commands run attached to the terminal
  (progress bars, colours, pagers, password prompts); lines with pipes or
  redirection keep the captured path.
- Exit codes are real and printed when non-zero (`(exit N)`).
- On exit, a moved working directory is printed as the line that applies it
  (`cd /d ...` or `Set-Location ...`); the installed wrappers apply it to the
  calling shell for you.

## Line editor

- Movement and editing: arrows, Home/End, Delete, Backspace, word motion
  (`Ctrl+Left/Right`), and the readline keys `Ctrl+A/E/B/F`, `Ctrl+P/N`
  (history or list), `Ctrl+U/K/W` (kill line/word), `Ctrl+D` (delete at
  cursor), `Ctrl+T` (transpose), `Ctrl+L` (clear screen), `Ctrl+V` (paste),
  `Ctrl+C` (cancel).
- Unbound control keys are shown in caret form (`^X`) like the shells do,
  instead of being swallowed.
- Key bindings are configurable: `[keys]` in `config.ini` maps an action to
  a key (`history-search = ctrl-s`) on top of the defaults above. Unknown
  actions and keys are ignored.
- Inline ghost suggestion from history: the most recent entry extending the
  line is drawn dim after the cursor; Right at the end of the line accepts
  it; Esc dismisses it.
- Up/Down recall history; it is persisted across runs and shared between
  rice instances. Failed commands are recalled but never suggested.
- Reverse history search (`Ctrl+R`): the query sits on the prompt line
  under a `(reverse-i-search)` label, caret right after the query, and the
  matching commands are listed under it, newest first with the selection
  highlighted. Typing narrows the
  list, Up/Down (or `Ctrl+R` for older) move the selection, Backspace edits
  the query, Tab (or `Ctrl+F`) accepts the match for editing, Enter accepts
  and runs it, and Esc or `Ctrl+G` cancels and keeps the line.
- Tab completion: files and directories relative to the working directory,
  plus PATH executables for the first word. A unique match is inserted
  (directories get `\`), several matches extend to the longest common
  prefix, a second Tab lists them.
- Fuzzy matching for commands: `fkone` finds `fakeone`; exact names rank
  first, then prefixes, then fuzzy quality, then usage. Toggle with
  `[prompt] fuzzy`.
- Command dropdown: while the first word is typed, matching PATH commands
  are listed under the prompt (ranked by usage) together with matching
  files and directories. Up/Down highlights; Right takes the most explicit
  target (a highlighted entry, then the inline suggestion, then the first
  entry); Left backs out one path segment when an entry is highlighted;
  Enter runs the highlighted command, Tab/Space complete it, Esc closes.
  `[prompt] menu_arrows` turns the Left/Right part off.
- Argument completion past the command word: cached options (`--verb` from
  the command's help) and words that followed the same text in history
  (`git ch` offers `checkout`).
- Spec-driven argument completion: `config\specs` maps a command path to
  candidate words (`git checkout = -b --detach`), so `git ch` offers
  `checkout` and `git checkout -` offers its options. The longest matching
  path wins.
- Implicit directory list: while the line is a single path token, matching
  entries are listed under the prompt. Enter navigates into the selection,
  Tab completes it, Space completes only an entry highlighted with Up/Down,
  Esc closes the list.
- Completion candidates are ranked by usage: exact prefix first, then use
  count, then recency. Usage counters persist in `config\usage`.
- Syntax hint: the usage line of the first command word is shown dim under
  the prompt, under a `Syntax:` header when a second row is free, from a
  cache in `config\syntax`. Entries are filled
  automatically in the background the first time a command runs; `cmd` and
  the available `pwsh` are seeded at startup. Sources: `-h`, `--help`, `/?`
  for programs; `/?` and `help` for cmd words; `Get-Command -Syntax` and
  `Get-Help` for PowerShell words. Options found in the help are cached too.
- `help` builtin: no argument lists every cached command, `help <command>`
  shows its usage line, options and cached help text, any other text
  searches names, usage lines, options and the full cached help text (every
  word must match, case does not). `cmd: help <x>` still reaches cmd's own
  help.
- Next-command suggestion: on an empty line the ghost text offers what
  usually followed the last command, learned from command pairs in
  `config\transitions`. Opt in with `[prompt] transitions = on` (off by
  default, so an untouched line shows no hint).
- Prompt format with segments: `%cwd%`, `%exit%` (last exit code), `%dur%`
  (last duration), `%time%` (clock), `%git%` (branch); default `%cwd%> `.
- History toggles: ring size, dedupe, and whether failed commands may be
  suggested (`[history]`).
- Multi-line paste can ask before running (`confirm_multiline`): the next
  pasted line is prefilled for editing instead of executed.
- Hidden and system files stay out of the lists unless `[completion] hidden
  = on`.
- Ctrl+C prints `^C` after the prompt and text, clears the line and starts a
  fresh one; each press in a burst gets its own prompt.
- Clipboard: `Ctrl+V` pastes (multi-line text runs its lines in order), and
  QuickEdit stays enabled so mouse selection and right-click copy/paste work
  like in cmd.
- Multi-line paste is stashed and served line by line. The line buffer holds
  up to 4096 bytes.

## Interrupting commands

- The prompt tracks the foreground child and its job object.
- Piped and session children are stopped on Ctrl+C; attached non-interactive
  children (dev servers, builds) get the first Ctrl+C and are stopped on the
  second; interactive programs (editors, REPLs, ssh) keep Ctrl+C for
  themselves.
- Also works when the child holds the console in raw mode: pending `^C` key
  records are peeked (never consumed) and a second press stops the tree.
- Terminating the job stops the whole tree (e.g. `pnpm` and the node it
  spawned), not only the wrapper.

## Interactive programs

- REPLs, pagers, shells and full-screen tools (`node`, `python`, `ssh`,
  `vim`, `less`, `cmd`, `pwsh`, `wsl`, `yazi`, ...) always get a real
  terminal: attached in the console build, ConPTY in the window.
- `tty: <command>` forces the same for anything not in the list.

## Persistent PowerShell session

- The first PowerShell command starts one `pwsh` that stays alive for the
  rest of the session; later commands skip its startup cost.
- rice talks to it over a named pipe; output streams as usual.
- Environment variables and `Set-Location` flow back to rice, so cmd sees
  them too. Session-only state (functions, aliases) is per command.
- If the session dies (Ctrl+C kill, crash, `exit`), the next PowerShell
  command starts a new one.

## Sessions

- Every console run is recorded under
  `%LOCALAPPDATA%\rice\sessions\<id>` unless `--no-session`: an append-only
  journal (input, output, lifecycle), an atomically replaced metadata
  snapshot, an exclusive lock, and an optional name.
- `rice sessions` manages them: `list`/`ls`, `show`/`info`, `preview`
  (`--raw`, `--text`, `--follow`), `rename`, `delete`/`rm`, `prune`/`clean`.
- Limits from `config.ini` under `[session]`: `journal`, `retention`,
  `max_total`, `max_session`. Truncation is marked in the journal.
- Crashed sessions are recovered lazily; read-only commands never take the
  lock; delete/prune skip sessions in use.

## Command line

- `rice` - router prompt (default).
- `rice -x CMD` - auto-route one command and exit.
- `rice -s SHELL` - pin one shell instead of routing.
- `rice -c CMD` - run one command in the pinned shell.
- `rice -n NAME` - label the session record.
- `rice --no-session` - do not record a session.
- `rice --banner` - version banner at the prompt.
- `rice -h`, `rice -v`.

## Window front end (archived)

`rice-gui` is archived while the CLI work continues; `make gui` still builds
it. What it does:

- Own window with a VT terminal grid: ANSI colour, 256-colour and true
  colour, bold/dim/italic/underline/reverse, alt screen, cursor addressing.
- Line editor with history, paste, clear and close keys; Ctrl+C goes to the
  program and also interrupts a running piped command by terminating its
  process tree.
- Clipboard: drag to select, Ctrl+Shift+C copies, right-click copies a
  selection or pastes without one, Esc clears.
- Text zoom (`Ctrl+=`, `Ctrl+-`, `Ctrl+0`, Ctrl+wheel), DPI aware.
- Cursor shape and blink from `config.ini` (`[cursor] shape`, `blink_ms`;
  `0` = steady): drawn as block, underline or bar. In `rice.exe` the shape
  is requested from the host terminal with DECSCUSR - blink rate, colour and
  custom shapes there belong to the terminal.
- Mouse cursor themes for rice's own window (`[cursor] enabled`, `theme`,
  `scale` and `[cursor.overrides]`): native `.cur`/`.ani` files from
  `%LOCALAPPDATA%\rice\themes\<theme>\` (arrow, ibeam, hand, resize), with
  per-role overrides and system fallback for missing assets. Themes apply at
  startup and are reloaded when the window is re-activated; cursor hot spots
  and animation stay native, and nothing system-wide is changed, so exiting
  needs no restore. `rice.exe` never touches the terminal's cursor.
- Scrollback: 2,000 lines (bounded at 262,144 cells); wheel and
  Shift+PageUp/PageDown/Home/End scroll; selection and copy work on the
  scrolled-back view.
- Resizing the window resizes the child; interactive programs run under
  ConPTY.

## Install

- `rice install` (alias `setup`) is per-user, no admin rights:
  `%LOCALAPPDATA%\rice` with `bin`, `cache`, `config`, `shell` and
  `sessions`.
- Binaries are `rice.exe`, `rt.exe` and `rice-terminal.exe` (hard links or
  copies), the `bin` directory is added to the user PATH, Start menu
  shortcuts are created, and an uninstall entry is registered.
- `rice.cmd` and the PowerShell `rice` function keep the caller's
  directory on exit.
- `--no-path` skips the PATH change, `--dir PATH` installs elsewhere.
- `rice uninstall` removes it; `--purge` also drops cache and config.
- Reinstalling is idempotent and updates the binaries in place.

## Encoding

- cmd writes the active output codepage; rice converts it to UTF-8 and
  restores the codepage after every child.
- The window has no console, so the stream is sniffed: the first non-ASCII
  bytes decide UTF-8 vs OEM, and split sequences are carried over.
- PowerShell emits UTF-8; one-shot commands travel as a quoted `-Command`
  (never `-EncodedCommand`, which turns errors into CLIXML).
- The persistent session uses base64 over the named pipe and an
  RS-delimited marker for exit code, cwd and environment diff.
- Console input is pinned to UTF-8 while rice runs and restored on exit.
- Under ConPTY, `CONIN$`/`CONOUT$` are adopted for the interactive prompt.

## Config

`config.ini` in `%LOCALAPPDATA%\rice\config` (all keys optional, comments
with `#` or `;`):

```ini
[prompt]
suggestion  = on    ; inline history ghost
syntax      = on    ; usage hint under the line
fuzzy       = on    ; fuzzy command matching
transitions = off   ; next-command ghost on an empty line (opt-in)
menu_rows   = 8     ; rows the suggestion list shows
menu_arrows = on    ; left/right navigate the open list (yazi-style)
format      = %cwd%> ; segments: %cwd% %exit% %dur% %time% %git%
line_max    = 4096  ; editor buffer size (256..65536)
confirm_multiline = off ; pasted lines are prefilled, not run
kill_presses = 2    ; Ctrl+C presses that stop a child

[history]
max    = 256        ; ring and file entries
dedupe = on         ; skip a repeated line
failed = off        ; failed commands may be suggested too

[syntax]
timeout_ms = 400    ; help probe deadline
skip       = foo,bar ; commands never probed

[completion]
hidden = off        ; hidden and system files in the lists

[keys]              ; line editor bindings: action = key
history-search = ctrl-s

[theme]             ; SGR parameters, e.g. 36 = cyan; empty or "default"
prompt     = 36     ; keeps the terminal's own colour
suggestion = 90
menu       = 90
hint       = 90

[shell]             ; overrides COMSPEC / PATH lookup
cmd  = C:\Windows\System32\cmd.exe
pwsh = C:\Program Files\PowerShell\7\pwsh.exe

[routing]           # extra first words, comma separated
cmd_extra  = mytool
pwsh_extra = deploy

[window]
zoom = 100          ; rice-gui text zoom percentage

[cursor]
shape    = block    ; caret: block, underline or bar
blink_ms = 530      ; caret: 0 = steady; rice-gui blinks at this rate, the
                    ; host terminal chooses its own for rice.exe
enabled  = on       ; mouse cursor theme for rice-gui's window
theme    = default  ; %LOCALAPPDATA%\rice\themes\<theme>\
scale    = 1.0      ; where the platform allows it

[cursor.overrides]  ; individual cursors; .cur or .ani, relative paths
default = my.cur    ; are under %LOCALAPPDATA%\rice\
text    = ibeam.ani
link    = hand.cur
resize  = resize.cur

[session]           ; see Sessions
journal = on
```

`config\specs` (next to `config.ini`) teaches argument completion commands
the help probes cannot describe. One entry per line:

```text
# <command path> = <candidate words>
git = add branch checkout commit push
git checkout = -b --detach --force
npm run = build test dev
```

`#` or `;` starts a comment line and blank lines are skipped. Left of the
first `=` is the command path (one or more whitespace-separated words),
right is the candidate list for it. Matching is case-insensitive, the
longest matching path wins (so `git checkout` entries beat `git`), and
multiple spaces do not matter. At most 64 entries are kept, 128 bytes per
path and 256 bytes of candidates per entry; a line that does not fit is
skipped or truncated safely.

## Build and tests

- C11, Clang, `-Os -flto`, lld; `rice.exe` must stay under 200 KiB
  (`make size`).
- `make all|run|gui|size|check|clean` (`gui` builds the archived window on
  demand).
- `make check` builds to a scratch directory, enforces the size budget and
  runs the line editor and session harnesses.

## Limits

- Display width counts codepoints: CJK and combining characters can
  misplace the cursor.
- Terminal size is read once per prompt; a mid-line resize is not tracked.
- Tokens are whitespace-delimited: quoted paths with spaces are not
  completed.
- Syntax hints cover the command word, not subcommands.

## Not implemented yet

- A POSIX backend behind the same `pty`/`console` interfaces (the router
  targets cmd and pwsh; there is no POSIX pty/console layer yet).
- Tab width (no prompt surface uses it yet).
- Relocating the data directories beyond `RICE_SESSION_DIR`.
