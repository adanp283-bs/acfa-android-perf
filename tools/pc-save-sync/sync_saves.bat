@echo off
chcp 65001 >nul
setlocal
cd /d "%~dp0"
set "PYTHONUTF8=1"
set "PYTHONIOENCODING=utf-8"
py -3 -c "import zipfile, hashlib, http.client" >nul 2>&1
if not errorlevel 1 (
    py -3 "sync_saves.py" %*
    goto done
)
python -c "import zipfile, hashlib, http.client" >nul 2>&1
if not errorlevel 1 (
    python "sync_saves.py" %*
    goto done
)
echo 未找到 Python 3，请安装后重试。
pause
exit /b 1
:done
set "result=%errorlevel%"
echo.
pause
exit /b %result%
