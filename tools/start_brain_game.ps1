# Start the OpenTTD brain bridge (DeepSeek Web) and the game.
#
# The brain is served by the AI Proxy Toolbox (DeepSeek Web) on 127.0.0.1:9655.
# Gemini / antigravity is no longer used for the game: Google blocks the
# account, and the DeepSeek web proxy answers the same JSON request in ~2-6 s.
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File tools\start_brain_game.ps1
#   powershell -ExecutionPolicy Bypass -File tools\start_brain_game.ps1 -NoGame

param(
    [switch]$NoGame,
    [string]$Model = 'deepseek-v4-pro',
    [string]$Upstream = 'http://127.0.0.1:9655/v1/chat/completions',
    [string]$Monitor = '2'
)

$root = 'E:\OpenTycoonDeluxe'
$build = Join-Path $root 'build_ninja'

function Test-Port([int]$Port) {
    try { (Invoke-WebRequest -Uri "http://127.0.0.1:$Port/v1/models" -TimeoutSec 4 -UseBasicParsing `
            -Headers @{Authorization = 'Bearer deepseek-proxy'}) | Out-Null; return $true }
    catch { return $false }
}

if (-not (Test-Port 9655)) {
    Write-Output "AI Proxy Toolbox is not answering on 9655 - starting it."
    Start-Process -FilePath 'E:\AI-Proxy-Toolbox-app\AI Proxy Toolbox.exe' `
        -WorkingDirectory 'E:\AI-Proxy-Toolbox-app' -WindowStyle Minimized
    Start-Sleep -Seconds 15
    if (-not (Test-Port 9655)) { Write-Output "ERROR: DeepSeek proxy did not come up on 9655."; exit 1 }
}

# The bridge talks to the game; it holds the OpenAI-compatible API and the
# deterministic local fallback (iceman-local) when the web model is slow.
$bridge = Get-CimInstance Win32_Process -Filter "Name='python.exe'" |
    Where-Object { $_.CommandLine -like '*gemini_brain*' }
if ($bridge) {
    Write-Output "brain bridge already running (pid $($bridge.ProcessId -join ','))"
} else {
    $env:OTT_BRAIN_MODE = 'auto'
    $env:OTT_BRAIN_BACKEND = 'deepseek-proxy'
    $env:OTT_BRAIN_UPSTREAM = $Upstream
    $env:OTT_BRAIN_MODEL = $Model
    $env:OTT_BRAIN_API_KEY = 'deepseek-proxy'
    $env:OTT_BRAIN_TIMEOUT = '120'
    Start-Process -FilePath 'python' -ArgumentList 'tools\gemini_brain.py' `
        -WorkingDirectory $root -WindowStyle Hidden
    Start-Sleep -Seconds 4
    try { (Invoke-WebRequest -Uri 'http://127.0.0.1:8085/health' -TimeoutSec 5 -UseBasicParsing).Content }
    catch { Write-Output "ERROR: bridge health check failed: $($_.Exception.Message)"; exit 1 }
}

if ($NoGame) { exit 0 }

Get-Process openttd -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Seconds 1
$env:OTT_OPEN_AI_CHALLENGE = '1'
# OTT_MONITOR=2 -> the game opens on the secondary monitor (the main one
# stays free for work).
$env:OTT_MONITOR = $Monitor
Start-Process -FilePath 'cmd.exe' `
    -ArgumentList "/c `".\openttd.exe -v win32 -g > openttd_run.log 2>&1`"" `
    -WorkingDirectory $build -WindowStyle Hidden
Start-Sleep -Seconds 10
Write-Output ("game pid: " + ((Get-Process openttd -ErrorAction SilentlyContinue | Select-Object -First 1).Id))
