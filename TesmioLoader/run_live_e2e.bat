@echo off
setlocal
set PYTHONUTF8=1
set PYTHONUNBUFFERED=1

echo ================================================================
echo  [E2E 1/4] Live Two-States HARDENED Matrix + Poison + 2x Resync
echo ================================================================
python "%~dp0run_live_smoke.py" --minimize --profile full --poison --resync --resync-count 2 --strict-actions --strict-perf --ticks 1500 --timeout 780 %*
if errorlevel 1 exit /b %ERRORLEVEL%

echo ================================================================
echo  [E2E 2/4] Live One-State Matrix + Poison + Capture Roundtrips
echo ================================================================
python "%~dp0run_live_smoke.py" --minimize --profile one_state --mode 0 --poison --strict-actions --strict-perf --ticks 650 --timeout 420 %*
if errorlevel 1 exit /b %ERRORLEVEL%

echo ================================================================
echo  [E2E 3/4] Live Lifecycle: UDP LAN Discovery + Live Reconnect
echo ================================================================
python "%~dp0run_live_smoke.py" --minimize --profile lifecycle --poison --lan-discovery --reconnect-at 220 --strict-actions --strict-perf --ticks 500 --timeout 480 %*
if errorlevel 1 exit /b %ERRORLEVEL%

echo ================================================================
echo  [E2E 4/4] Live Foreign-DLL Conflict Guard Probe
echo ================================================================
python "%~dp0run_live_smoke.py" --minimize --conflict-probe --profile lifecycle --ticks 60 --timeout 120 %*
if errorlevel 1 exit /b %ERRORLEVEL%

echo ================================================================
echo  ALL 4 LIVE E2E GAMEPLAY MATRICES PASSED (0 SKIPPED, 100%% PARITY)
echo ================================================================
exit /b 0
