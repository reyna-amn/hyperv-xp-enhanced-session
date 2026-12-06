@echo off
rem Milestone 0: relay port 13389 -> 127.0.0.1:3389 (XP's own RDP server).
rem Opens port 13389 in Windows Firewall first.
netsh firewall add portopening TCP 13389 hvxp-relay-test
ipconfig | find "IP"
echo.
echo From the HOST run:  mstsc /v:THIS_VM_IP:13389
echo.
"%~dp0tcprelay.exe" 13389 127.0.0.1 3389
