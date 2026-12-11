@echo off
rem Сборка Spread Scanner (нужен GCC/MinGW: winget install BrechtSanders.WinLibs.POSIX.UCRT)
chcp 65001 >nul
cd /d "%~dp0"

where g++ >nul 2>nul
if errorlevel 1 set "PATH=%LOCALAPPDATA%\Microsoft\WinGet\Packages\BrechtSanders.WinLibs.POSIX.UCRT_Microsoft.Winget.Source_8wekyb3d8bbwe\mingw64\bin;%PATH%"
where g++ >nul 2>nul
if errorlevel 1 (
  echo Не найден компилятор g++.
  echo Установи его командой:  winget install BrechtSanders.WinLibs.POSIX.UCRT
  pause
  exit /b 1
)

if not exist build mkdir build
echo [1/2] Ресурсы...
windres app.rc -O coff -o build\app.res.o || goto :fail
echo [2/2] Компиляция...
g++ -std=c++17 -O2 -Wall -Wno-unused-parameter -municode -mwindows -static -s ^
  src\main.cpp src\ui.cpp src\net.cpp src\arb_common.cpp src\page_arb.cpp src\page_arbsim.cpp ^
  src\api_keys.cpp src\api_trade.cpp src\page_api.cpp ^
  src\page_funding.cpp src\page_ruff.cpp ^
  src\page_help.cpp src\pairchart.cpp src\history.cpp build\app.res.o ^
  -o SpreadApp.exe -lwinhttp -lcomctl32 -luxtheme -ldwmapi -lcomdlg32 -lgdi32 -lshell32 -lcrypt32 || goto :fail
echo.
echo Готово: %~dp0SpreadApp.exe
exit /b 0

:fail
echo.
echo Сборка не удалась — смотри ошибки выше.
pause
exit /b 1
