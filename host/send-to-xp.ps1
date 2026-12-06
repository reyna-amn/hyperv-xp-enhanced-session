<#
  send-to-xp.ps1 - ホストのファイルやフォルダーを XP にコピーします（Copy-VMFile）。

  使い方：
    ・デスクトップの「XP へ送る」アイコンにファイルやフォルダーをドラッグ＆ドロップ
    ・エクスプローラーで右クリック →「送る」→「XP へ送る」
    ・PowerShell から:  .\send-to-xp.ps1 -VMName "HyperV-XP" C:\path\file.txt

  コピー先（XP 側）は -Dest で変えられます。既定は XP のデスクトップの「ホストから」フォルダーです。
  XP 側では hvxp.sys v0.9 以降（ゲスト サービス インターフェイス対応）が必要です。
#>
param(
    [string]$VMName = "HyperV-XP",
    [string]$Dest = "C:\Documents and Settings\user\デスクトップ\ホストから",
    [Parameter(ValueFromRemainingArguments = $true)][string[]]$Paths
)

$Host.UI.RawUI.WindowTitle = "XP へ送る"

function Pause-Exit([int]$code) {
    Read-Host "Enter キーで閉じます"
    exit $code
}

if (-not $Paths -or $Paths.Count -eq 0) {
    Write-Host "送るファイルやフォルダーを、このアイコンにドラッグ＆ドロップしてください。"
    Pause-Exit 1
}

try {
    $vm = Get-VM -Name $VMName -ErrorAction Stop
} catch {
    Write-Host "VM '$VMName' を操作できません: $($_.Exception.Message)" -ForegroundColor Red
    Pause-Exit 1
}
if ($vm.State.ToString() -ne "Running") {
    Write-Host "XP が起動していません。先に XP を起動してください。" -ForegroundColor Red
    Pause-Exit 1
}

# 「ゲスト サービス インターフェイス」が無効なら有効にする
$gsi = Get-VMIntegrationService -VM $vm | Where-Object { $_.Id -match "6C09BB55-D683-4DA0-8931-C9BF705F6480" }
if ($gsi -and -not $gsi.Enabled) {
    Write-Host "ゲスト サービス インターフェイスを有効にします..."
    Enable-VMIntegrationService -VMIntegrationService $gsi
    Start-Sleep -Seconds 3
}

# コピーするファイルの一覧を作る（フォルダーは中身ごと）
$items = @()
foreach ($p in $Paths) {
    if (Test-Path -LiteralPath $p -PathType Container) {
        $root = (Get-Item -LiteralPath $p).FullName.TrimEnd('\')
        $base = Split-Path -Leaf $root
        Get-ChildItem -LiteralPath $root -Recurse -File | ForEach-Object {
            $rel = $_.FullName.Substring($root.Length + 1)
            $items += [pscustomobject]@{ Src = $_.FullName; Dst = (Join-Path (Join-Path $Dest $base) $rel); Size = $_.Length }
        }
    } elseif (Test-Path -LiteralPath $p -PathType Leaf) {
        $f = Get-Item -LiteralPath $p
        $items += [pscustomobject]@{ Src = $f.FullName; Dst = (Join-Path $Dest $f.Name); Size = $f.Length }
    }
}
if ($items.Count -eq 0) {
    Write-Host "コピーするファイルがありません。"
    Pause-Exit 1
}

$total = ($items | Measure-Object -Property Size -Sum).Sum
Write-Host ("{0} 個のファイル（{1:N1} MB）を XP の「{2}」へ送ります。" -f $items.Count, ($total / 1MB), $Dest)
$sw = [Diagnostics.Stopwatch]::StartNew()
$failed = 0
$i = 0
foreach ($it in $items) {
    $i++
    Write-Progress -Activity "XP へ送っています" -Status ("{0} / {1}: {2}" -f $i, $items.Count, (Split-Path -Leaf $it.Src)) -PercentComplete (100 * $i / $items.Count)
    try {
        Copy-VMFile -VM $vm -SourcePath $it.Src -DestinationPath $it.Dst -FileSource Host -CreateFullPath -Force -ErrorAction Stop
    } catch {
        $failed++
        Write-Host ("失敗: {0}  ({1})" -f $it.Src, $_.Exception.Message) -ForegroundColor Red
    }
}
Write-Progress -Activity "XP へ送っています" -Completed
$sec = [Math]::Max($sw.Elapsed.TotalSeconds, 0.1)
if ($failed -eq 0) {
    Write-Host ("完了しました（{0:N1} 秒、{1:N1} MB/秒）。" -f $sec, ($total / 1MB / $sec)) -ForegroundColor Green
    Start-Sleep -Seconds 2
} else {
    Write-Host ("{0} 個のファイルを送れませんでした。" -f $failed) -ForegroundColor Yellow
    Pause-Exit 1
}
