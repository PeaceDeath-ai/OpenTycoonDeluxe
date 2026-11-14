# Start the OpenTTD native-AI builder on the SECONDARY monitor.
#
# Brain: DeepSeek Web Proxy (AI Proxy Toolbox, 127.0.0.1:9655) through the
# local bridge on 127.0.0.1:8085. Gemini is no longer used for the game.
#
# Usage:  powershell -ExecutionPolicy Bypass -File tools\start_game_secondary.ps1

$ErrorActionPreference = 'Stop'
& (Join-Path $PSScriptRoot 'start_brain_game.ps1') -Monitor 2
