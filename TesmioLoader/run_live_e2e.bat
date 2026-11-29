@echo off
setlocal
cd /d "%~dp0"

echo ================================================================
echo  [E2E 1/2] Live Two-States FULL Matrix + Resync (Strict Mode)
echo ================================================================
python "%~dp0run_live_smoke.py" --profile full --resync --strict-actions --ticks 1200 --timeout 600
if errorlevel 1 (
    echo [FAIL] Live E2E Pass 1 - Two-States FULL failed!
    exit /b 1
)

echo ================================================================
echo  [E2E 2/2] Live One-State Matrix (Strict Mode)
echo ================================================================
python "%~dp0run_live_smoke.py" --profile one_state --mode 0 --strict-actions --ticks 650 --timeout 420
if errorlevel 1 (
    echo [FAIL] Live E2E Pass 2 - One-State failed!
    exit /b 1
)

echo ================================================================
echo  ALL LIVE E2E GAMEPLAY MATRICES PASSED (0 SKIPPED, 100%% PARITY)
echo ================================================================
endlocal
exit /b 0
