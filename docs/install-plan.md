# install / uninstall

Plan for `rice install` (alias `rice setup`) and `rice uninstall`: put rice
under the user's profile, no administrator rights, no machine-wide changes.

## Layout

Everything lives under one root, `%LOCALAPPDATA%\rice` by default:

| what       | where                          |
|------------|--------------------------------|
| binaries   | `%LOCALAPPDATA%\rice\bin`       |
| cache      | `%LOCALAPPDATA%\rice\cache`     |
| config     | `%LOCALAPPDATA%\rice\config`    |

In `bin` the same binary answers to three names: `rice.exe`, `rt.exe` and
`rice-terminal.exe` (hard links, copied when the file system refuses a
link; recreated on every install so updates reach all names). There is
deliberately no `cmd.exe` alias: it would shadow or recurse into the real
command shell, which rice's router runs itself.

`rice install --dir PATH` overrides the root (tests, portable copies). The
root is created recursively; existing files are kept.

## Command surface

| command                     | effect                                            |
|-----------------------------|---------------------------------------------------|
| `rice install`              | copy binaries, add `bin` to PATH, Start menu shortcuts, register uninstall |
| `rice install --no-path`     | same, but leave PATH alone                         |
| `rice install --dir PATH`    | install under PATH instead of `%LOCALAPPDATA%\rice` |
| `rice uninstall`            | remove PATH entry, shortcuts and uninstall entry, delete binaries |
| `rice uninstall --purge`    | also delete cache and config                      |

Running `install` again updates the binaries in place (idempotent: PATH is
not added twice).

## Start menu

Two shortcuts in `%APPDATA%\Microsoft\Windows\Start Menu\Programs` so rice is
findable by typing "rice" in the Start menu search:

| shortcut                  | target                          |
|---------------------------|---------------------------------|
| `rice terminal.lnk`       | `bin\\rice.exe` (router prompt)   |
| `rice terminal (window).lnk` | `bin\\rice-gui.exe` (only if present) |

They are `.lnk` files made with `IShellLinkW`/`IPersistFile` and removed by
`uninstall`.

## Registry footprint (HKEY_CURRENT_USER only)

- `Environment\\Path` - the bin directory is appended if it is not already
  there (environment variables in the value are expanded when comparing, the
  original value text and type are preserved).
- `Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\rice-terminal` -
  `DisplayName`, `DisplayVersion`, `Publisher`, `InstallLocation`,
  `DisplayIcon`, `UninstallString` (`bin\\rice.exe uninstall`),
  `EstimatedSize`, `NoModify`, `NoRepair`, so rice shows up in Settings >
  Apps.

After changing PATH, `WM_SETTINGCHANGE` is broadcast so new shells pick it
up. Already running shells keep the old PATH until restarted.

## Uninstall

1. Read `InstallLocation` from the uninstall entry (falls back to the
   default root) so it works even when installed with `--dir`.
2. Remove the bin directory from the user PATH.
3. Delete the uninstall entry.
4. Delete the binaries. The running `rice.exe` cannot delete itself: it is
   removed by a detached `cmd` after rice exits.
5. `--purge` also removes cache and config; without it they are kept (user
   data).

## Out of scope for v1

- Desktop shortcut, pinning, jump lists.
- MSI, winget, scoop or chocolatey packaging.
- Auto-update and version pinning.
- Code signing.
- Machine-wide install (would need elevation).

## Testing

1. Snapshot `HKCU\\Environment\\Path`.
2. `rice install --dir <temp>`: binaries, cache and config exist; PATH has
   the directory once (install twice); uninstall entry exists.
3. `rice uninstall --purge`: PATH is byte-identical to the snapshot, the
   entry and the directory are gone.
4. Then a real `rice install` into `%LOCALAPPDATA%\\rice`.
