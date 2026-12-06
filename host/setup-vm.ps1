<#
  setup-vm.ps1 - Prepare the Windows XP VM for hvxp development (run once).
  Run in an elevated PowerShell on the Hyper-V host, with the VM turned OFF:

    powershell -ExecutionPolicy Bypass -File .\host\setup-vm.ps1 -VMName "WinXP"

  What it does:
    - 1 virtual CPU (the driver assumes a single CPU)
    - COM1 -> named pipe \\.\pipe\xpdbg (for the WinDbg kernel debugger)
    - adds a Legacy Network Adapter on "Default Switch" if there is none
    - creates a checkpoint "before-hvxp" so you can always roll back
#>
param(
    [Parameter(Mandatory = $true)][string]$VMName,
    [string]$PipeName = "xpdbg",
    [string]$SwitchName = "Default Switch"
)
$ErrorActionPreference = "Stop"

$vm = Get-VM -Name $VMName
if ($vm.Generation -ne 1) { throw "VM '$VMName' must be Generation 1." }
if ($vm.State -ne "Off")  { throw "Turn off VM '$VMName' first (current state: $($vm.State))." }

Set-VMProcessor -VMName $VMName -Count 1
Write-Host "[OK] virtual processors = 1"

Set-VMComPort -VMName $VMName -Number 1 -Path "\\.\pipe\$PipeName"
Write-Host "[OK] COM1 -> \\.\pipe\$PipeName"

$legacy = Get-VMNetworkAdapter -VMName $VMName | Where-Object { $_.IsLegacy }
if (-not $legacy) {
    Add-VMNetworkAdapter -VMName $VMName -IsLegacy $true -SwitchName $SwitchName -Name "Legacy"
    Write-Host "[OK] legacy network adapter added on '$SwitchName'"
} else {
    Write-Host "[OK] legacy network adapter already present"
}

if (-not (Get-VMDvdDrive -VMName $VMName)) {
    Add-VMDvdDrive -VMName $VMName -ControllerNumber 1 -ControllerLocation 0
    Write-Host "[OK] DVD drive added (IDE 1:0)"
}

Checkpoint-VM -Name $VMName -SnapshotName "before-hvxp"
Write-Host "[OK] checkpoint 'before-hvxp' created"
Write-Host ""
Write-Host "Done. Next: edit boot.ini inside XP (see docs/01-setup.md)."
