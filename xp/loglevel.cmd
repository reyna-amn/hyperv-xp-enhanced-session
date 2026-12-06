@echo off
rem Set the driver's debug output level: 0 = errors, 1 = connections (default), 2 = everything
rem Usage: loglevel 2      (takes effect after restarting XP or the driver)
if "%1"=="" (
  echo usage: loglevel 0^|1^|2
  exit /b 1
)
reg add "HKLM\SYSTEM\CurrentControlSet\Services\hvxp" /v LogLevel /t REG_DWORD /d %1 /f
