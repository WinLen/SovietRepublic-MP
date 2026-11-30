@echo off
setlocal
set PYTHONUTF8=1
set PYTHONUNBUFFERED=1
echo ================================================================
echo  Live Chaos Fuzzer + Largest Save + Poison + 3x Resync + Reconnect
echo ================================================================
python "%~dp0run_live_smoke.py" --profile chaos --save auto-heavy --poison --real-input --resync --resync-count 3 --reconnect-at 2300 --strict-actions --ticks 3000 --timeout 1800 %*
exit /b %ERRORLEVEL%
