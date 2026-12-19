@echo off
setlocal
pushd "%~dp0"
py -3 -c "import sys; sys.exit(sys.version_info < (3, 8))" >nul 2>&1
if not errorlevel 1 goto use_launcher
python -c "import sys; sys.exit(sys.version_info < (3, 8))" >nul 2>&1
if not errorlevel 1 goto use_python
echo DESK-01 requires Python 3.8 or later on this Windows PC.
echo Install Python 3 from python.org/downloads/windows/ and reopen this file.
goto finish
:use_launcher
py -3 "%~dp0windows\desk01_pc.py"
goto finish
:use_python
python "%~dp0windows\desk01_pc.py"
:finish
popd
pause
