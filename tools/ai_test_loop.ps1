# Autonomous test loop for the OpenTTD native AI builder.
#
# The game can hang in its presentation loop when its window loses focus
# (DX12 waits for vsync and stops pumping messages). The log then stops
# growing while the process stays alive. The loop watches the log, restarts
# the game when it stalls, and prints a summary of the collected telemetry.

param(
    [int]$Seconds = 600,
    [string]$Log = 'E:\OpenTycoonDeluxe\build_ninja\ai_debug_console.log'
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
    foreach ($f in @('ai_debug_console.log', 'openttd_run.log')) {
        $p = Join-Path $build $f
        if (Test-Path $p) { Remove-Item $p -Force -ErrorAction SilentlyContinue }
    }
    $env:OTT_OPEN_AI_CHALLENGE = '1'
    $env:OTT_MONITOR = '2'
    # The null video driver keeps the run headless: the DX12 window stalls
    # its present loop when it loses focus and the game stops ticking.
    Start-Process -FilePath 'cmd.exe' `
        -ArgumentList "/c `".\openttd.exe -v null -g > `"$outLog`" 2>&1`"" `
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

Write-Output "=== SUMMARY ==="
if (Test-Path $Log) {
    $c = Get-Content $Log
    Write-Output ("log lines: {0}" -f $c.Count)
    foreach ($k in @('TRAIN_REVERSE', 'TRAIN_STUCK', 'TRAIN_LOAD_WAIT', 'FLEET_OK', 'Ring closed',
                     'CROSS_GUARD', 'ROLLBACK', 'STATION_FAIL', 'REJECT', 'PLAN_FAIL', 'PLAN_WIDEN',
                     'RING_INCOMPLETE', 'BRIDGE_FAIL', 'DECISION', 'HOLD', 'DEPOT_GEOM', 'FLEET_FAIL')) {
        Write-Output ("{0,-18} {1}" -f $k, ($c | Select-String -Pattern $k -SimpleMatch).Count)
    }
}
Write-Output ("restarts: {0}" -f $restarts)
Stop-Game
