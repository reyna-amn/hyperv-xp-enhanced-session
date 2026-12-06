@echo off
rem Double-click to start the XP VM and connect with an enhanced session.
rem Change the VM name here if yours is different.
set VMNAME=HyperV-XP
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0start-xp.ps1" -VMName "%VMNAME%"
