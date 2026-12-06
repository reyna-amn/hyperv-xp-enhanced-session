# インストール手順

**[ホスト]** は Hyper-V が動いている Windows、**[XP]** は仮想マシンの中での作業です。
VM 名は例として `HyperV-XP` を使います。自分の VM 名に読み替えてください。

> 作業の前に、必ず VM のチェックポイントを作成してください（`Checkpoint-VM -Name "HyperV-XP" -SnapshotName "before-hvxp"`）。

---

## 1. ビルドする [ホスト]

1. **Windows Driver Kit 7.1.0**（`GRMWDK_EN_7600_1.ISO`）を Microsoft からダウンロードし、`KitSetup.exe` で **Build Environments** だけをインストールします（既定の `C:\WinDDK\7600.16385.1\`）。
   別の場所に入れた場合は `set WDK=インストール先` を実行してからビルドします。
2. このリポジトリを **`C:\hvxp`** に置きます（XP→ホストのファイル転送がこの場所を前提にしています）。
   ```bat
   git clone https://github.com/<you>/hyperv-xp-enhanced-session.git C:\hvxp
   ```
3. コマンドプロンプトで `C:\hvxp\build.cmd` を実行します。`BUILD OK` と出れば成功で、`out\` に成果物ができます。

> テスト署名などは不要です（XP は 32bit なのでドライバー署名の強制がありません）。

## 2. VM を準備する [ホスト]

VM を**シャットダウン**してから、管理者の PowerShell で実行します。

```powershell
Set-VMProcessor -VMName "HyperV-XP" -Count 1                         # 1 CPU 前提
Set-VM -VMName "HyperV-XP" -EnhancedSessionTransportType HvSocket     # 拡張セッションを Hyper-V ソケットで
Set-VMHost -EnableEnhancedSessionMode $true                           # ホスト側で拡張セッションを許可
```

XP 側に Microsoft の **Hyper-V Integration Services** / **Virtual Machine Additions** が入っている場合は、先にアンインストールしてください。

> 開発・デバッグをする場合は `host\setup-vm.ps1`（COM1 をデバッガー用パイプにつなぐ等）も使えます。詳しくは [devlog/01-setup.md](devlog/01-setup.md)。

## 3. XP へファイルを送る [ホスト]

管理者の PowerShell で：

```powershell
powershell -ExecutionPolicy Bypass -File C:\hvxp\host\deploy.ps1 -VMName "HyperV-XP"
```

`out\` の中身が ISO になり、VM の DVD ドライブに入ります（VM は起動していても構いません）。

## 4. インストールする [XP]

1. XP を起動し、管理者ユーザーでログオンします。
2. DVD ドライブを開き、**`install.cmd`** をダブルクリックします。
   次がまとめて行われます。
   - `hvxp.sys`（VMBus ドライバー・自動起動）と `hvxpmou.sys`（マウスフィルター）の登録
   - 中継サービス `hvrelay` の登録
   - リモートデスクトップの有効化、音声のリダイレクトの許可、Windows Audio の自動起動
   - デスクトップと「送る」メニューに「ホストへ送る」を追加
3. XP を再起動します。

インストールの状態は `status.cmd`、中継のログは `C:\WINDOWS\hvrelay.log` で確認できます。
アンインストールは `uninstall.cmd` です。

### 4-1. ユーザーにパスワードを設定する [XP]

XP のリモートデスクトップは、**パスワードが空のユーザーではログオンできません**。
「コントロール パネル」→「ユーザー アカウント」でパスワードを設定してください。

### 4-2. 「不明なデバイス」を消す（任意）[XP]

デバイスマネージャーの「不明なデバイス」（VMBus）を右クリック →「ドライバの更新」→「一覧または特定の場所からインストールする」→ DVD を指定し、`hvxp-vmbus.inf` を選びます。
ドライバーは何も入りません（デバイスを「インストール済み」にするだけです）。

### 4-3. 基本セッションの画面（任意）[XP]

「ビデオ コントローラ (VGA 互換)」のままだと基本セッションの解像度や色数が制限されます。
デバイスマネージャーで「ドライバの更新」→「一覧から選択」→ XP 標準の **S3 Inc. / S3 Trio32/64** を選んでください（第 1 世代 VM のエミュレートされた画面は S3 Trio 互換です）。

## 5. 拡張セッションで接続する [ホスト]

VMConnect で VM を開き、XP の起動後に「拡張セッション」ボタン（または「表示」→「拡張セッション」）を押します。
接続ダイアログで画面サイズやローカルリソース（クリップボード、ドライブ、音声）を選べます。

> XP は NLA / TLS に対応していないため、VMConnect は標準の RDP セキュリティで接続します。

## 6. ログオンの入力を省略する（任意）[XP]

拡張セッションに入るたびにユーザー名とパスワードを入力しなくて済むようにします。
XP で、**管理者としてコマンドプロンプト**を開いて実行します（`<ユーザー名>` `<パスワード>` は自分のものに）。

```bat
cscript //nologo D:\rdp-autologon.vbs <ユーザー名> <パスワード>
```

`ExplicitLogon = 0 (0 = OK)` と出れば成功です。XP を再起動すると反映されます。

- レジストリの `Password` 値を直接書いても動きません。必ずこのスクリプト（WMI の `Win32_TSLogonSetting.ExplicitLogon`）を使ってください。
- パスワードを書いたコマンドやファイルを残さないよう注意してください。
- 元に戻すには：
  ```bat
  reg add "HKLM\SYSTEM\CurrentControlSet\Control\Terminal Server\WinStations\RDP-Tcp" /v fInheritAutoLogon /t REG_DWORD /d 1 /f
  ```

自動ログオン中に VMConnect の接続設定（画面サイズ等）を変えたいときは、ホストで `vmconnect.exe localhost "HyperV-XP" /edit` を実行します。

## 7. ダブルクリックで起動する [ホスト]

### 7-1. 管理者でなくても VM を操作できるようにする（UAC の確認を出さないため）

管理者の PowerShell で 1 回だけ実行し、**サインアウトしてサインインし直します**。

```powershell
Add-LocalGroupMember -SID "S-1-5-32-578" -Member ([Security.Principal.WindowsIdentity]::GetCurrent().Name)
```

（`S-1-5-32-578` は「Hyper-V Administrators」グループです。言語に関係なく使えます。）

### 7-2. ショートカットを作る

通常の PowerShell で：

```powershell
powershell -ExecutionPolicy Bypass -File C:\hvxp\host\make-shortcut.ps1 -VMName "HyperV-XP" -XPUser "<XPのユーザー名>"
```

デスクトップに次ができます。

| 名前 | 使い方 |
|------|--------|
| **Windows XP** | ダブルクリックで XP を起動（一時停止中なら再開）。起動が完了すると自動で拡張セッションで開きます |
| **XP へ送る** | ファイルやフォルダーをドロップすると、XP のデスクトップの「ホストから」フォルダーにコピー（右クリックの「送る」にも追加） |
| **XPから** | XP 側の「ホストへ送る」にドロップしたファイルの届き先 |

- 「XP へ送る」は Hyper-V の「ゲスト サービス インターフェイス」を使います。VM の設定 →「統合サービス」で有効にしておいてください（`Enable-VMIntegrationService -VMName "HyperV-XP" -Name "ゲスト サービス インターフェイス"`。英語版は `"Guest Service Interface"`）。
- 「ホストへ送る」は拡張セッションのドライブ共有（`\\tsclient\C`）を使うので、接続設定でホストの **C ドライブ** を共有してください。

## うまくいかないとき

| 症状 | 確認すること |
|------|--------------|
| 拡張セッションのボタンが出ない | `Get-VM "HyperV-XP" \| fl EnhancedSessionTransportType` が `HvSocket` か。XP で `status.cmd` を実行し、`hvxp` と `hvrelay` が RUNNING か |
| 接続後すぐ切れる | `C:\WINDOWS\hvrelay.log`。XP のリモートデスクトップが有効か、ユーザーにパスワードがあるか |
| 再起動後に自動で拡張セッションにならない | ハートビートが「正常」になるか（Hyper-V マネージャー）。「Windows XP」ショートカットから起動したか |
| 音が出ない | 接続設定の「リモート オーディオ」が「このコンピューターで再生する」か。XP の Windows Audio サービスが開始しているか |
| 詳しいログを見たい | XP で `loglevel.cmd 2` → 再起動。WinDbg（COM1 のパイプ）で `hvxp:` の行が見られます |
