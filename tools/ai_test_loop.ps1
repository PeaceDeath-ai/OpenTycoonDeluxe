# Autonomous test loop for the OpenTTD native AI builder.
#
# The game can hang in its presentation loop when its window loses focus
# (DX12 waits for vsync and stops pumping messages). The log then stops
# growing while the process stays alive. The loop watches the log, restarts
# the game when it stalls, keeps every run in its own file and prints a
# summary of the collected telemetry.
#
# Usage: powershell -ExecutionPolicy Bypass -File tools\ai_test_loop.ps1 -Seconds 600

param(
    [int]$Seconds = 600,
    [string]$Log = 'E:\OpenTycoonDeluxe\build_ninja\ai_debug_console.log',
    [string]$RunsDir = 'E:\OpenTycoonDeluxe\build_ninja\runs'
)

$build = 'E:\OpenTycoonDeluxe\build_ninja'
$outLog = Join-Path $build 'openttd_run.log'
$stallLimit = 45   # seconds without a log growth -> restart

function Stop-Game {
    Get-Process openttd -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Seconds 2
}

function Start-Game {
    Stop-Game
    # Keep the previous run: its telemetry is the whole point of the loop.
    if (Test-Path $Log) {
        if (-not (Test-Path $RunsDir)) { New-Item -ItemType Directory -Path $RunsDir -Force | Out-Null }
        $n = (Get-ChildItem $RunsDir -Filter 'run_*.log' -ErrorAction SilentlyContinue).Count
        Move-Item $Log (Join-Path $RunsDir ('run_{0:D3}.log' -f $n)) -Force
    }
    $rp = Join-Path $build 'openttd_run.log'
    if (Test-Path $rp) { Remove-Item $rp -Force -ErrorAction SilentlyContinue }
    $env:OTT_OPEN_AI_CHALLENGE = '1'
    # The DX12 window stalls its present loop when it loses focus and the
    # game stops ticking (the log stops growing while the process lives).
    # The plain GDI driver keeps running headless-ish and never stalls.
    Start-Process -FilePath 'cmd.exe' `
        -ArgumentList "/c `".\openttd.exe -v win32 -g > `"$rp`" 2>&1`"" `
        -WorkingDirectory $build -WindowStyle Hidden
    Start-Sleep -Seconds 10
    (Get-Process openttd -ErrorAction SilentlyContinue | Select-Object -First 1).Id
}

$pid_game = Start-Game
Write-Output "started pid=$pid_game"

$deadline = (Get-Date).AddSeconds($Seconds)
$lastLen = -1
$lastGrow = Get-Date
$restarts = 0

while ((Get-Date) -lt $deadline) {
    Start-Sleep -Seconds 15
    if (-not (Test-Path $Log)) { continue }
    $len = (Get-Item $Log).Length
    if ($len -ne $lastLen) {
        $lastLen = $len
        $lastGrow = Get-Date
    }
    $idle = ((Get-Date) - $lastGrow).TotalSeconds
    if ($idle -gt $stallLimit) {
        Write-Output ("STALLED for {0:N0}s -> restart" -f $idle)
        $pid_game = Start-Game
        $restarts++
        $lastGrow = Get-Date
        $lastLen = -1
    }
}

Stop-Game

# --- Summary over every run of this session -------------------------------
$files = @()
if (Test-Path $RunsDir) { $files += Get-ChildItem $RunsDir -Filter 'run_*.log' | Sort-Object Name }
if (Test-Path $Log) { $files += Get-Item $Log }
$all = @()
foreach ($f in $files) { $all += Get-Content $f.FullName }

Write-Output "=== SUMMARY ($($files.Count) runs, $($all.Count) lines) ==="
foreach ($k in @('TRAIN_REVERSE', 'TRAIN_STUCK', 'TRAIN_LOAD_WAIT', 'FLEET_OK', 'Ring closed',
                 'CROSS_GUARD', 'ROLLBACK', 'STATION_FAIL', 'REJECT', 'PLAN_FAIL', 'PLAN_WIDEN',
                 'RING_INCOMPLETE', 'BRIDGE_FAIL', 'DECISION', 'HOLD', 'DEPOT_GEOM', 'FLEET_FAIL',
                 'STATION_RETRY', 'PLAN_CROSS')) {
    Write-Output ("{0,-18} {1}" -f $k, ($all | Select-String -Pattern $k -SimpleMatch).Count)
}
Write-Output ("restarts: {0}" -f $restarts)
