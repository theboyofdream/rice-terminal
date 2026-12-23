# Builds both binaries into a scratch directory (never touching build/, which
# a running rice may lock), enforces the size budget and runs the line editor
# harness. Stops at the first failure with a non-zero exit code.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts/check.ps1
#   make check
param([int]$Budget = 1048576)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

$scratch = Join-Path $env:TEMP 'rice-check'
New-Item -ItemType Directory -Force -Path $scratch | Out-Null

$target = '--target=x86_64-w64-mingw32'
$warn = @('-Wall', '-Wextra', '-Wpedantic', '-Wshadow', '-Wstrict-prototypes')
$cflags = @('-std=c11', '-Os', '-flto', '-ffunction-sections',
            '-fdata-sections', '-fno-asynchronous-unwind-tables',
            '-fomit-frame-pointer', '-Iinclude') + $warn
$ldflags = @('-fuse-ld=lld', '-Wl,--gc-sections', '-s')

$console = @('src/config_win32.c', 'src/console_win32.c', 'src/install_win32.c',
             'src/main.c', 'src/pty_win32.c', 'src/router_win32.c',
             'src/session_cli_win32.c', 'src/session_win32.c')
$gui = @('src/config_win32.c', 'src/console_win32.c', 'src/cursor_win32.c',
         'src/gui_win32.c', 'src/pty_win32.c', 'src/router_win32.c',
         'src/term.c')

function Invoke-Clang([string[]]$arguments) {
    & clang @arguments
    if ($LASTEXITCODE -ne 0) {
        throw "clang failed: clang $($arguments -join ' ')"
    }
}

Write-Host '== syntax check' -ForegroundColor Cyan
Invoke-Clang (@($target, '-fsyntax-only') + $cflags + $console + $gui)

Write-Host '== build to scratch' -ForegroundColor Cyan
Invoke-Clang (@($target) + $cflags + $ldflags + $console +
              @('-o', "$scratch\rice.exe", '-lshell32', '-ladvapi32',
                '-lole32', '-luuid'))
Invoke-Clang (@($target) + $cflags + $ldflags + $gui +
              @('-o', "$scratch\rice-gui.exe", '-mwindows', '-lgdi32'))

Write-Host '== size budget' -ForegroundColor Cyan
$rice = (Get-Item "$scratch\rice.exe").Length
$guiBytes = (Get-Item "$scratch\rice-gui.exe").Length
$total = $rice + $guiBytes
'{0,-14} {1,10:N0} bytes ({2,6:N1} KiB)' -f 'rice.exe', $rice, ($rice / 1KB)
'{0,-14} {1,10:N0} bytes ({2,6:N1} KiB)' -f 'rice-gui.exe', $guiBytes, ($guiBytes / 1KB)
'{0,-14} {1,10:N0} bytes ({2,6:N1} KiB) / {3:N0} KiB budget' -f 'total', $total,
    ($total / 1KB), ($Budget / 1KB)
if ($total -gt $Budget) {
    throw 'binaries exceed size budget'
}

Write-Host '== line editor harness' -ForegroundColor Cyan
Invoke-Clang (@($target, '-std=c11', '-Os', '-ffunction-sections',
                '-fdata-sections', '-Iinclude', '-Isrc',
                'tests/line_editor_test.c', 'src/config_win32.c', '-o',
                "$scratch\line_editor_test.exe", '-fuse-ld=lld',
                '-Wl,--gc-sections', '-lshell32'))
& "$scratch\line_editor_test.exe"
if ($LASTEXITCODE -ne 0) {
    throw "line editor harness failed (exit $LASTEXITCODE)"
}

Write-Host '== session harness' -ForegroundColor Cyan
Invoke-Clang (@($target, '-std=c11', '-Os', '-ffunction-sections',
                '-fdata-sections', '-Iinclude', '-Isrc',
                'tests/session_test.c', 'src/session_win32.c',
                'src/config_win32.c', '-o',
                "$scratch\session_test.exe", '-fuse-ld=lld',
                '-Wl,--gc-sections', '-lshell32', '-lole32', '-ladvapi32',
                '-luuid'))
& "$scratch\session_test.exe"
if ($LASTEXITCODE -ne 0) {
    throw "session harness failed (exit $LASTEXITCODE)"
}

Write-Host '== ok' -ForegroundColor Green
