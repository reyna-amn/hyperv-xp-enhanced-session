@echo off
rem Show the state of the driver and the relay service.
echo hvxp driver:
sc query hvxp | find "STATE"
echo hvrelay service:
sc query hvrelay | find "STATE"
echo.
echo Relay log: %SystemRoot%\hvrelay.log  (opening in Notepad)
if exist "%SystemRoot%\hvrelay.log" start notepad "%SystemRoot%\hvrelay.log"
pause
