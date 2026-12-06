@echo off
rem Remove the hvrelay service, the mouse filter and the hvxp driver.
rem Restore the mouse class filters FIRST, so the mouse keeps working.
reg add "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4D36E96F-E325-11CE-BFC1-08002BE10318}" /v UpperFilters /t REG_MULTI_SZ /d "mouclass" /f
sc config hvxpmou start= disabled >nul 2>&1
sc stop hvrelay >nul 2>&1
ping -n 3 127.0.0.1 >nul
if exist "%SystemRoot%\system32\hvrelay.exe" "%SystemRoot%\system32\hvrelay.exe" -remove
sc stop hvxp >nul 2>&1
sc delete hvxp
del "%SystemRoot%\system32\drivers\hvxp.sys"
del "%SystemRoot%\system32\hvrelay.exe"
rem hvxpmou.sys is still loaded until restart; delete the service now, the file next time
sc delete hvxpmou >nul 2>&1
echo.
echo Removed. Restart XP to finish.
pause
