<#
  auto-enhanced.ps1 - Reopen VMConnect in enhanced session mode when the XP VM
  becomes ready after a (re)boot.

  How it knows: hvxp.sys opens the heartbeat integration service only after
  the hvrelay service is accepting connections (XP's RDP server is up).
  So the VM's heartbeat changing from "no contact" to "OK" means
  "the enhanced session is ready now".

  Run in an elevated PowerShell on the host and leave the window open:

    powershell -ExecutionPolicy Bypass -File .\host\auto-enhanced.ps1 -VMName "HyperV-XP"

  -OpenIfClosed : also open a VMConnect window if none is open for this VM.
#>
param(
    [Parameter(Mandatory = $true)][string]$VMName,
    [int]$IntervalSec = 2,
    [switch]$OpenIfClosed
)
$ErrorActionPreference = "Stop"

$vm = Get-VM -Name $VMName
$vmId = $vm.Id.Guid
$vmconnect = Join-Path $env:SystemRoot "System32\vmconnect.exe"

function Get-VmConnectProcesses {
    Get-CimInstance Win32_Process -Filter "Name='vmconnect.exe'" |
        Where-Object { $_.CommandLine -and
                       ($_.CommandLine -match [regex]::Escape($vmId) -or
                        $_.CommandLine -match ('"' + [regex]::Escape($VMName) + '"')) }
}

function Test-Ready {
    $hb = (Get-VM -Name $VMName).Heartbeat.ToString()
    return ($hb -like "Ok*")
}

Write-Host "Watching '$VMName' (Ctrl+C to stop)..."
$wasReady = Test-Ready
Write-Host ("{0:HH:mm:ss} ready = {1}" -f (Get-Date), $wasReady)

while ($true) {
    Start-Sleep -Seconds $IntervalSec
    try {
        $ready = Test-Ready
    } catch {
        continue
    }
    if ($ready -ne $wasReady) {
        Write-Host ("{0:HH:mm:ss} ready = {1}" -f (Get-Date), $ready)
    }
    if ($ready -and -not $wasReady) {
        $procs = @(Get-VmConnectProcesses)
        if ($procs.Count -gt 0 -or $OpenIfClosed) {
            Start-Sleep -Seconds 2      # let the host finish its probe
            foreach ($p in $procs) {
                Stop-Process -Id $p.ProcessId -Force -ErrorAction SilentlyContinue
            }
            Start-Sleep -Seconds 1
            Start-Process -FilePath $vmconnect -ArgumentList @("localhost", "`"$VMName`"")
            Write-Host ("{0:HH:mm:ss} VMConnect reopened (enhanced session)" -f (Get-Date))
        }
    }
    $wasReady = $ready
}
