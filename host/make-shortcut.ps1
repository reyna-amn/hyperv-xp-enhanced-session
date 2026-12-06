<#
  make-shortcut.ps1 - ショートカットを作ります。
    ・デスクトップ「Windows XP」 : ダブルクリックで XP を起動して拡張セッションで接続
    ・デスクトップ「XP へ送る」   : ファイルやフォルダーをドロップすると XP にコピー
    ・右クリックの「送る」→「XP へ送る」
    ・デスクトップの「XPから」フォルダー : XP の「ホストへ送る」にドロップしたファイルの届き先
      （XP が届き先を知るためのファイル xp-dest.txt もここで作ります）

    powershell -ExecutionPolicy Bypass -File .\host\make-shortcut.ps1 -VMName "HyperV-XP" -XPUser "user"
#>
param(
    [string]$VMName = "HyperV-XP",
    [string]$XPUser = "user"
)
$dir = $PSScriptRoot
if (-not $dir) { $dir = Split-Path -Parent $MyInvocation.MyCommand.Path }
$ps = Join-Path $env:SystemRoot "System32\WindowsPowerShell\v1.0\powershell.exe"
$shell = New-Object -ComObject WScript.Shell

function New-Shortcut($path, $script, $extraArgs, $icon, $desc) {
    $lnk = $shell.CreateShortcut($path)
    $lnk.TargetPath       = $ps
    $lnk.Arguments        = "-NoProfile -ExecutionPolicy Bypass -File `"$(Join-Path $dir $script)`" $extraArgs"
    $lnk.WorkingDirectory = $dir
    $lnk.IconLocation     = $icon
    $lnk.Description      = $desc
    $lnk.Save()
    Write-Host "作りました: $path"
}

$desktop = [Environment]::GetFolderPath("Desktop")
$sendTo  = [Environment]::GetFolderPath("SendTo")
$xpDest  = "C:\Documents and Settings\$XPUser\デスクトップ\ホストから"

New-Shortcut (Join-Path $desktop "Windows XP.lnk") "start-xp.ps1" "-VMName `"$VMName`"" `
    ((Join-Path $env:SystemRoot "System32\vmconnect.exe") + ",0") "$VMName を起動して拡張セッションで接続"

$sendArgs = "-VMName `"$VMName`" -Dest `"$xpDest`""
New-Shortcut (Join-Path $desktop "XP へ送る.lnk") "send-to-xp.ps1" $sendArgs `
    ((Join-Path $env:SystemRoot "System32\shell32.dll") + ",146") "ドロップしたファイルを XP のデスクトップ「ホストから」へコピー"
New-Shortcut (Join-Path $sendTo "XP へ送る.lnk") "send-to-xp.ps1" $sendArgs `
    ((Join-Path $env:SystemRoot "System32\shell32.dll") + ",146") "XP のデスクトップ「ホストから」へコピー"

# XP -> ホスト用：届き先フォルダーと、XP が読む設定ファイル（XP のバッチが読めるよう Shift_JIS）
$fromXp = Join-Path $desktop "XPから"
New-Item -ItemType Directory -Force -Path $fromXp | Out-Null
$full = (Get-Item -LiteralPath $fromXp).FullName
$unc  = "\\tsclient\" + $full.Substring(0, 1) + $full.Substring(2)    # C:\Users\... -> \\tsclient\C\Users\...
[IO.File]::WriteAllText((Join-Path $dir "xp-dest.txt"), $unc + "`r`n", [Text.Encoding]::GetEncoding(932))
Write-Host "作りました: $full （XP からは $unc ）"
if ($dir -notlike "C:\hvxp\host*") {
    Write-Host "注意: XP 側は \\tsclient\C\hvxp\host\xp-dest.txt を読みます。hvxp フォルダーは C:\hvxp に置いてください。" -ForegroundColor Yellow
}
