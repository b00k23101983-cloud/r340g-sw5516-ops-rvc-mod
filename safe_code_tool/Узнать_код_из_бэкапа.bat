@echo off
chcp 65001 >nul

where pythonw >nul 2>&1
if %errorlevel%==0 (
    pythonw -c "import sys" >nul 2>&1
    if %errorlevel%==0 (
        start "" pythonw "%~dp0get_safe_code_gui.pyw" %*
        exit /b 0
    )
)

where pyw >nul 2>&1
if %errorlevel%==0 (
    pyw -3 -c "import sys" >nul 2>&1
    if %errorlevel%==0 (
        start "" pyw -3 "%~dp0get_safe_code_gui.pyw" %*
        exit /b 0
    )
)

echo Не найден интерпретатор Python для GUI (pythonw / pyw).
echo Установите Python 3 и повторите запуск.
echo.
pause
