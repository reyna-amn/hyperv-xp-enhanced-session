' rdp-autologon.vbs - Make the RDP-Tcp connection log on automatically with a fixed
' user, so VMConnect's enhanced session goes straight to the desktop.
' Uses Win32_TSLogonSetting.ExplicitLogon (stores the password in the format
' termsrv expects; writing it to the registry directly does not work).
'
'   cscript rdp-autologon.vbs <user> <password>
'
' Undo:
'   reg add "HKLM\SYSTEM\CurrentControlSet\Control\Terminal Server\WinStations\RDP-Tcp" /v fInheritAutoLogon /t REG_DWORD /d 1 /f
Option Explicit
On Error Resume Next
Dim args, svc, list, o, r, found, k, sh
Set args = WScript.Arguments
If args.Count < 2 Then
  WScript.Echo "usage: cscript rdp-autologon.vbs <user> <password>"
  WScript.Quit 1
End If

Set sh = CreateObject("WScript.Shell")
k = "HKLM\SYSTEM\CurrentControlSet\Control\Terminal Server\WinStations\RDP-Tcp\"
sh.RegWrite k & "fInheritAutoLogon", 0, "REG_DWORD"
sh.RegWrite k & "fPromptForPassword", 0, "REG_DWORD"

found = False
Set svc = GetObject("winmgmts:{impersonationLevel=impersonate,authenticationLevel=pktPrivacy}!\\.\root\cimv2")
Set list = svc.ExecQuery("SELECT * FROM Win32_TSLogonSetting WHERE TerminalName='RDP-Tcp'")
For Each o In list
  found = True
  r = o.ExplicitLogon(args(0), CreateObject("WScript.Network").ComputerName, args(1))
  WScript.Echo "ExplicitLogon = " & r & " (0 = OK)"
Next
If Not found Then WScript.Echo "Win32_TSLogonSetting was not found."
WScript.Echo "Restart XP to apply."
