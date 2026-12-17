@echo off
rem hvxp installer for Windows XP (run as Administrator from the CD drive).
rem Installs the hvxp driver (auto start) and the hvrelay service (auto start),
rem and turns on Remote Desktop, which the enhanced session uses.
setlocal

echo === stopping old versions ===
sc stop hvrelay >nul 2>&1
ping -n 3 127.0.0.1 >nul
sc stop hvxp >nul 2>&1
ping -n 2 127.0.0.1 >nul

echo === copying files ===
copy /y "%~dp0hvxp.sys" "%SystemRoot%\system32\drivers\hvxp.sys"
if errorlevel 1 goto copyfail
copy /y "%~dp0hvrelay.exe" "%SystemRoot%\system32\hvrelay.exe"
if errorlevel 1 goto copyfail
copy /y "%~dp0hvxpmou.sys" "%SystemRoot%\system32\drivers\hvxpmou.sys"
if errorlevel 1 echo [WARN] hvxpmou.sys is in use and was not updated. Restart XP and run install.cmd again.

echo === driver (auto start) ===
rem XP's sc.exe does not set errorlevel reliably: create, then config.
sc create hvxp type= kernel start= auto binPath= system32\drivers\hvxp.sys >nul 2>&1
sc config hvxp start= auto binPath= system32\drivers\hvxp.sys

echo === mouse integration filter (takes effect after restart) ===
sc create hvxpmou type= kernel start= demand binPath= system32\drivers\hvxpmou.sys >nul 2>&1
sc config hvxpmou start= demand binPath= system32\drivers\hvxpmou.sys >nul
rem Mouse class upper filters: hvxpmou below mouclass
reg add "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4D36E96F-E325-11CE-BFC1-08002BE10318}" /v UpperFilters /t REG_MULTI_SZ /d "hvxpmou\0mouclass" /f >nul

echo === relay service (auto start) ===
"%SystemRoot%\system32\hvrelay.exe" -install

echo === Remote Desktop on (and allow sound in the session) ===
reg add "HKLM\SYSTEM\CurrentControlSet\Control\Terminal Server" /v fDenyTSConnections /t REG_DWORD /d 0 /f >nul
reg add "HKLM\SYSTEM\CurrentControlSet\Control\Terminal Server\WinStations\RDP-Tcp" /v fDisableCam /t REG_DWORD /d 0 /f >nul
sc config AudioSrv start= auto >nul
sc start AudioSrv >nul 2>&1

echo === "ホストへ送る" icon (desktop and Send To menu) ===
copy /y "%~dp0hvsend.exe" "%SystemRoot%\system32\hvsend.exe" >nul
if exist "%SystemRoot%\system32\hvxp-send-to-host.cmd" del "%SystemRoot%\system32\hvxp-send-to-host.cmd"
for /f "tokens=2,*" %%A in ('reg query "HKCU\Software\Microsoft\Windows\CurrentVersion\Explorer\Shell Folders" /v Desktop ^| find "REG_SZ"') do set XPDESK=%%B
for /f "tokens=2,*" %%A in ('reg query "HKCU\Software\Microsoft\Windows\CurrentVersion\Explorer\Shell Folders" /v SendTo ^| find "REG_SZ"') do set XPSENDTO=%%B
rem v0.10: the .cmd version is replaced by hvsend.exe (copy dialog with a progress bar)
if defined XPDESK if exist "%XPDESK%\ホストへ送る.cmd" del "%XPDESK%\ホストへ送る.cmd"
if defined XPSENDTO if exist "%XPSENDTO%\ホストへ送る.cmd" del "%XPSENDTO%\ホストへ送る.cmd"
if defined XPDESK copy /y "%~dp0hvsend.exe" "%XPDESK%\ホストへ送る.exe" >nul
if defined XPSENDTO copy /y "%~dp0hvsend.exe" "%XPSENDTO%\ホストへ送る.exe" >nul

echo === starting ===
sc start hvxp >nul
sc start hvrelay >nul
ping -n 2 127.0.0.1 >nul
sc query hvxp | find "STATE"
sc query hvrelay | find "STATE"
echo.
echo Done. Both should be RUNNING. They will also start automatically at boot.
echo RESTART XP once to activate mouse integration (hvxpmou).
echo Reconnect VMConnect to use the enhanced session.
pause
exit /b 0

:copyfail
echo.
echo [ERROR] copy failed. If a file is in use, restart XP and run install.cmd again.
pause
exit /b 1
