# 06. マイルストーン 6：統合サービス（ハートビート）

## 目的
XP を再起動したあと、VMConnect が自動で拡張セッションに切り替わらない問題への対策です。
Windows のゲストは統合サービスを通して「動いている」ことをホストに伝えています。XP も同じように見せれば、VMConnect が自動で切り替えてくれるかもしれません（効果があるかは試してみないとわかりません）。

## 今回の変更（v0.6.0）
- 新しく `util.c` を追加し、**ハートビート**の統合サービスを実装しました。
  - ホストは定期的に番号を送ってきます。XP 側はその番号に 1 を足して返します。
  - 最初に、統合サービスのバージョンの取り決め（ネゴシエート）をします。
  - Linux の `hv_util.c` と同じ手順です。
- ほかの統合サービス（シャットダウン、時刻同期など）も、あとで同じ形で追加できる作りにしています。
- 中継ツール（`hvrelay`）は変更ありません。

## 手順
1. zip を `C:\hvxp` に上書きで展開し、`build.cmd` → `deploy.ps1` を実行します。
2. ホストでチェックポイントを取ります。
3. **[XP]** CD の `install.cmd` を実行します。
4. **[XP]** XP を再起動します（普通の起動で OK）。

## 確認 1：ハートビートが動いているか
XP の起動が終わってから、**[ホスト]** の PowerShell で次を実行します。

```powershell
Get-VMIntegrationService -VMName "HyperV-XP" | Format-Table Name, Enabled, PrimaryStatusDescription
```

「ハートビート」（または Heartbeat）の行の `PrimaryStatusDescription` が **OK** になっていれば成功です。
Hyper-V マネージャーで VM を選び、下の「概要」タブを見ても、ハートビートの状態がわかります。

- 「ハートビート」の `Enabled` が `False` の場合は、VM の設定 →「統合サービス」で「ハートビート」にチェックを入れてください。

## 確認 2：拡張セッションの状態
同じく **[ホスト]** の PowerShell で、次を実行します。

```powershell
Get-CimInstance -Namespace root\virtualization\v2 -ClassName Msvm_ComputerSystem -Filter "ElementName='HyperV-XP'" | Select-Object ElementName, EnhancedSessionModeState
```

VMConnect は、この `EnhancedSessionModeState` の値を見て、拡張セッションに切り替えるかどうかを決めていると思われます。
次の 3 つのタイミングで実行して、数字を教えてください。

1. XP の起動中（ログオン画面が出る前）
2. XP の起動が終わってしばらくしたあと
3. 拡張セッションでつないでいる間

## 確認 3：自動で拡張セッションに切り替わるか
VM の接続ウィンドウを開いたまま XP を再起動し、起動が終わったあとに自動で拡張セッションのダイアログが出るかを見てください。

## 送ってほしいもの
- 確認 1〜3 の結果
- うまくいかない場合：XP を「Windows XP DEBUG」で起動して WinDbg をつなぎ、`loglevel 1`（標準）のまま出た `hvxp:` の行

---

## v0.6.1：再起動のあと VMConnect を自動で開き直す

### わかったこと
- ハートビートは「OK」になりました。
- `EnhancedSessionModeState` は、XP の起動中も起動後もずっと `2` のままでした。ホストは「XP の拡張セッションが使えるようになった瞬間」を検知していないので、VMConnect も切り替えのきっかけをつかめません。
- 一方、VMConnect のウィンドウを開き直せば、拡張セッションのダイアログは出ます。

### 対策
1. **ドライバー（v0.6.1）**：ハートビートのチャネルを開くタイミングを、`hvrelay` が接続を受け付け始めたあと（XP の RDP サーバーが起動したあと）にしました。
   これで、ホストから見て**ハートビートが「OK」になった瞬間 ＝ 拡張セッションの準備ができた瞬間**になります。
2. **ホスト用スクリプト `host\auto-enhanced.ps1`（新規）**：VM のハートビートを 2 秒ごとに見張ります。
   「コンタクトなし」から「OK」に変わったら、その VM の VMConnect のウィンドウを閉じて開き直します。開き直したウィンドウでは、拡張セッションのダイアログが出ます。

### 使い方
1. いつもどおり `build.cmd` → `deploy.ps1` → XP で `install.cmd` を実行します。
2. **[ホスト]** 管理者の PowerShell で次を実行し、そのウィンドウは開いたままにしておきます。
   ```powershell
   cd C:\hvxp
   powershell -ExecutionPolicy Bypass -File .\host\auto-enhanced.ps1 -VMName "HyperV-XP"
   ```
3. VM の接続ウィンドウを開いたまま、XP を再起動します。
4. XP の起動が終わってしばらくすると、スクリプトの画面に `VMConnect reopened` と出て、拡張セッションのダイアログが出るはずです。

- VMConnect のウィンドウを開いていないときは、何もしません。ウィンドウが閉じていても開いてほしい場合は、最後に `-OpenIfClosed` を付けて実行してください。
- うまく動くようなら、ホストのログオン時にこのスクリプトが自動で動くように設定する方法もご案内します。
