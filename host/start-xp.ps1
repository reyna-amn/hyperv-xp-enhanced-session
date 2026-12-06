<#
  start-xp.ps1 - XP の VM を起動して、準備ができたら拡張セッションで接続します。
  Start-XP.cmd かデスクトップのショートカットから実行されます。

  1. VM が停止・保存・一時停止中なら起動（再開）する
  2. ハートビートが OK になるのを待つ
     （hvxp は hvrelay が接続を受け付け始めてからハートビートを開始するので、
       OK ＝ 拡張セッションの準備完了）
  3. VMConnect を開く（拡張セッションのダイアログが出る）
#>
param(
    [string]$VMName = "HyperV-XP",
    [int]$TimeoutSec = 300
)

$Host.UI.RawUI.WindowTitle = "$VMName を起動しています"

function Test-IsAdmin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    return (New-Object Security.Principal.WindowsPrincipal $id).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)
}

# Hyper-V を操作する権限がなければ、管理者として起動し直す
try {
    $vm = Get-VM -Name $VMName -ErrorAction Stop
} catch {
    if (-not (Test-IsAdmin)) {
        Start-Process powershell.exe -Verb RunAs -ArgumentList @(
            "-NoProfile", "-ExecutionPolicy", "Bypass",
            "-File", "`"$PSCommandPath`"", "-VMName", "`"$VMName`"", "-TimeoutSec", $TimeoutSec)
        exit
    }
    Write-Host "VM '$VMName' が見つかりません: $($_.Exception.Message)" -ForegroundColor Red
    Read-Host "Enter キーで閉じます"
    exit 1
}

$vmconnect = Join-Path $env:SystemRoot "System32\vmconnect.exe"
$vmId = $vm.Id.Guid

function Get-VmConnectProcesses {
    Get-CimInstance Win32_Process -Filter "Name='vmconnect.exe'" |
        Where-Object { $_.CommandLine -and
                       ($_.CommandLine -match [regex]::Escape($vmId) -or
                        $_.CommandLine -match ('"' + [regex]::Escape($VMName) + '"')) }
}

function Test-Ready {
    return ((Get-VM -Name $VMName).Heartbeat.ToString() -like "Ok*")
}

# 1. 起動
switch ($vm.State.ToString()) {
    "Running" { Write-Host "XP はすでに動いています。" }
    "Paused"  { Write-Host "一時停止中の XP を再開します..."; Resume-VM -Name $VMName -ErrorAction SilentlyContinue }
    default   { Write-Host "XP を起動します..."; Start-VM -Name $VMName -ErrorAction SilentlyContinue }
}

# 2. 準備完了を待つ
$ready = Test-Ready
if (-not $ready) {
    Write-Host "拡張セッションの準備ができるまで待っています（最大 $TimeoutSec 秒）" -NoNewline
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while (-not $ready -and $sw.Elapsed.TotalSeconds -lt $TimeoutSec) {
        Start-Sleep -Seconds 2
        Write-Host "." -NoNewline
        $ready = Test-Ready
    }
    Write-Host ""
    if ($ready) {
        Start-Sleep -Seconds 3      # ホストの接続チェックが終わるのを待つ
    }
}

# 3. VMConnect を開く（古いウィンドウは閉じる）
foreach ($p in @(Get-VmConnectProcesses)) {
    Stop-Process -Id $p.ProcessId -Force -ErrorAction SilentlyContinue
}
Start-Process -FilePath $vmconnect -ArgumentList @("localhost", "`"$VMName`"")

if ($ready) {
    Write-Host "準備ができました。拡張セッションで接続します。"
    Start-Sleep -Seconds 2
} else {
    Write-Host "時間内に準備ができなかったので、基本セッションで開きました。" -ForegroundColor Yellow
    Write-Host "XP の中で hvrelay サービスが動いているか確認してください（status.cmd）。"
    Read-Host "Enter キーで閉じます"
}
