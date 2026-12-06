<#
  deploy.ps1 - Pack .\out into an ISO and insert it into the VM's DVD drive.
  XP has no integration services, so a CD image is the easiest way to copy files.
  Works while the VM is running. Run in an elevated PowerShell on the host:

    powershell -ExecutionPolicy Bypass -File .\host\deploy.ps1 -VMName "WinXP"
#>
param(
    [Parameter(Mandatory = $true)][string]$VMName,
    [string]$SourceDir = "",
    [string]$IsoPath   = ""
)
$ErrorActionPreference = "Stop"

# $PSScriptRoot is empty inside param() defaults on Windows PowerShell 5.1,
# so compute the defaults here instead.
$ProjectRoot = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
if (-not $SourceDir) { $SourceDir = Join-Path $ProjectRoot "out" }
if (-not $IsoPath)   { $IsoPath   = Join-Path $ProjectRoot "hvxp.iso" }
if (-not (Test-Path $SourceDir)) { throw "Folder not found: $SourceDir  (run build.cmd first)" }
$SourceDir = (Resolve-Path $SourceDir).Path
$IsoPath   = [System.IO.Path]::GetFullPath($IsoPath)

if (-not ("HvxpIsoWriter" -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Runtime.InteropServices.ComTypes;
public static class HvxpIsoWriter {
    public static void Write(string path, object comStream, int blockSize, int totalBlocks) {
        IStream src = (IStream)comStream;
        byte[] buf = new byte[blockSize];
        using (FileStream dst = File.Open(path, FileMode.Create, FileAccess.Write)) {
            for (int i = 0; i < totalBlocks; i++) {
                src.Read(buf, blockSize, IntPtr.Zero);
                dst.Write(buf, 0, blockSize);
            }
        }
    }
}
'@
}

# Use the first DVD drive explicitly (by controller/location).
$dvd = Get-VMDvdDrive -VMName $VMName | Select-Object -First 1
if (-not $dvd) { throw "VM '$VMName' has no DVD drive. Run host\setup-vm.ps1 first." }
$ctl = $dvd.ControllerNumber
$loc = $dvd.ControllerLocation

# Eject first so the old ISO file is not locked.
Set-VMDvdDrive -VMName $VMName -ControllerNumber $ctl -ControllerLocation $loc -Path $null
Start-Sleep -Seconds 2

$fsi = New-Object -ComObject IMAPI2FS.MsftFileSystemImage
$fsi.FileSystemsToCreate = 3          # ISO9660 + Joliet (readable by XP)
$fsi.VolumeName = "HVXP"
$fsi.Root.AddTree($SourceDir, $false)
$img = $fsi.CreateResultImage()
[HvxpIsoWriter]::Write($IsoPath, $img.ImageStream, $img.BlockSize, $img.TotalBlocks)
Write-Host "[OK] ISO written: $IsoPath"

# Hyper-V sometimes reports "object not found" right after an eject; retry.
$ok = $false
for ($i = 1; $i -le 5 -and -not $ok; $i++) {
    try {
        Set-VMDvdDrive -VMName $VMName -ControllerNumber $ctl -ControllerLocation $loc -Path $IsoPath
        $ok = $true
    } catch {
        Write-Host "  insert failed (try $i/5), retrying..."
        Start-Sleep -Seconds 2
    }
}
if (-not $ok) { throw "Could not insert $IsoPath. Insert it from Hyper-V Manager (Media > DVD Drive > Insert Disk)." }
Write-Host "[OK] inserted into '$VMName'. Open the CD drive in XP."
