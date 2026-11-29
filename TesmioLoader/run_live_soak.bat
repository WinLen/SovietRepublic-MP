@echo off
setlocal
set PYTHONUTF8=1
set PYTHONUNBUFFERED=1
python "%~dp0run_live_smoke.py" --ticks 3600 --actions --resync --timeout 900 %*
exit /b %ERRORLEVEL%
