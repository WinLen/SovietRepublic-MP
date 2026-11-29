@echo off
setlocal
set PYTHONUTF8=1
python "%~dp0run_live_smoke.py" %*
exit /b %ERRORLEVEL%
