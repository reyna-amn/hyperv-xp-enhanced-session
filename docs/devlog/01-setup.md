# 01. 環境準備とマイルストーン 0・1

初めての方向けに、順番どおり進めれば動くように書いています。
**[ホスト]** は Windows 11、**[XP]** は仮想マシンの中での作業です。

---

## A. 開発環境を用意する

### A-1. WDK 7.1 をインストールする [ホスト]
XP 向けのドライバーをビルドできる最後の公式ツールです。

1. Microsoft ダウンロードセンターで「**Windows Driver Kit Version 7.1.0**」を検索し、ISO（`GRMWDK_EN_7600_1.ISO`）をダウンロードします。
2. ISO をダブルクリックしてマウントし、`KitSetup.exe` を実行します。
3. 機能の選択で **Build Environments** にチェックを入れます（ほかは不要です）。
4. インストール先は既定の `C:\WinDDK\7600.16385.1\` のままにします。
   - 別の場所にした場合は、ビルド前に `set WDK=インストール先` を実行してください。

### A-2. WinDbg をインストールする [ホスト]
ドライバーのログ（`DbgPrint`）を見るためのデバッガーです。
Microsoft Store で「**WinDbg**」を検索してインストールします。

---

## B. 仮想マシンを準備する

### B-1. 統合サービスが入っていないか確認する [XP]
「コントロール パネル」→「プログラムの追加と削除」に、**Hyper-V Integration Services** や **Virtual Machine Additions** があればアンインストールしてください。自作ドライバーとぶつかります。

### B-2. VM の設定スクリプトを実行する [ホスト]
1. VM をシャットダウンします。
2. **管理者として** PowerShell を開き、プロジェクトのフォルダーで次を実行します（`WinXP` は自分の VM 名に置き換えてください）。

```powershell
powershell -ExecutionPolicy Bypass -File .\host\setup-vm.ps1 -VMName "WinXP"
```

これで次の設定がまとめて行われます。
- 仮想プロセッサを 1 個にする
- COM1 を名前付きパイプ `\\.\pipe\xpdbg` につなぐ（デバッガー用）
- レガシ ネットワーク アダプターを追加する（なければ）
- チェックポイント `before-hvxp` を作る

### B-3. デバッグ起動の設定をする [XP]
1. VM を起動します。
2. 「マイ コンピュータ」を右クリック →「プロパティ」→「詳細設定」タブ →「起動と回復」の「設定」→「編集」を押します。メモ帳で `boot.ini` が開きます。
3. `[operating systems]` の下にある行をコピーして 1 行増やし、名前と末尾を次のように変えます。

```ini
[boot loader]
timeout=10
default=multi(0)disk(0)rdisk(0)partition(1)\WINDOWS
[operating systems]
multi(0)disk(0)rdisk(0)partition(1)\WINDOWS="Microsoft Windows XP Professional" /noexecute=optin /fastdetect
multi(0)disk(0)rdisk(0)partition(1)\WINDOWS="Windows XP DEBUG" /noexecute=optin /fastdetect /debug /debugport=com1 /baudrate=115200
```

   - `multi(0)...` の部分は、**元の行の値をそのまま使って**ください（環境によって違います）。
   - `timeout` を 10 にしておくと、起動時に選ぶ余裕ができます。
4. 保存してメモ帳を閉じます。

### B-4. RDP が使えるようにしておく [XP]
「マイ コンピュータ」のプロパティ →「リモート」タブでリモートデスクトップを有効にし、ユーザーにパスワードを設定してください。
ホストから `mstsc /v:XPのIPアドレス` で普通に接続できることを確認しておきます。

---

## C. ビルドする [ホスト]

プロジェクトのフォルダーで、コマンドプロンプトから実行します。

```bat
build.cmd
```

最後に `BUILD OK` と出れば成功で、`out\` フォルダーに次のファイルができます。
`hvxp.sys`、`hvxp.pdb`、`tcprelay.exe`、`install.cmd`、`uninstall.cmd`、`relay-test.cmd`

失敗した場合は、`driver\` か `tools\tcprelay\` にできる `buildfre_wxp_x86.err` の中身を送ってください。

## D. XP にファイルを渡す [ホスト]

XP には統合サービスがないので、ファイルを CD イメージ（ISO）にして VM の DVD ドライブに入れます。VM は起動したままで大丈夫です。管理者の PowerShell で次を実行します。

```powershell
powershell -ExecutionPolicy Bypass -File .\host\deploy.ps1 -VMName "WinXP"
```

XP の「マイ コンピュータ」に **HVXP** という CD が見えれば成功です。ビルドし直したら、毎回これを実行してください。

---

## E. マイルストーン 0：ループバック RDP の事前検証

完成形では、XP の中の中継プログラムが `127.0.0.1:3389` に接続します。XP の RDP サーバーがこの接続を受け付けるかを、先に確かめておきます。

1. **[XP]** CD の `relay-test.cmd` をダブルクリックします。
   ファイアウォールのポート 13389 が開き、`tcprelay` が待ち受けを始めます。画面に出る IP アドレスを控えてください。
2. **[ホスト]** 次を実行します。

```bat
mstsc /v:XPのIPアドレス:13389
```

### 結果の見方
- **XP のログオン画面が出て、ログインできた** → 成功です。完成形の中継方式（案 A）が使えます。
- **すぐに切断される・エラーになる** → XP がループバック接続を拒否しています。設計を変える必要があるので、エラーメッセージと `tcprelay` の画面の表示を送ってください。

終わったら `tcprelay` の画面で Ctrl+C を押して止めます。

---

## F. マイルストーン 1：Hyper-V 検出とハイパーコール

### F-1. デバッガーをつなぐ
1. **[XP]** XP をシャットダウンします。
2. **[ホスト]** WinDbg を**管理者として実行**します。
3. 「File」→「Attach to kernel」→「**COM**」タブで次のように設定し、「OK」を押します。
   - Port: `\\.\pipe\xpdbg`
   - Baud rate: `115200`
   - **Pipe** にチェック、**Reconnect** にチェック
   - Resets: `0`
4. **[ホスト]** VM を起動し、起動メニューで **Windows XP DEBUG** を選びます。
5. WinDbg に `Connected to Windows XP 2600 ...` のような表示が出れば接続できています。
   - WinDbg がブレーク（一時停止）して XP が固まったら、WinDbg で `g` と入力して Enter を押すと再開します。
   - XP 用のシンボルが見つからないという警告が出ても、今回の作業には影響ありません。

### F-2. ドライバーを読み込む [XP]
1. 念のため、ホストでチェックポイントを取っておきます。
2. CD の `install.cmd` をダブルクリックします。
   ドライバーがコピーされ、`sc start hvxp` で読み込まれます。

### F-3. 期待されるログ [ホスト：WinDbg]
次のような行が出れば、マイルストーン 1 は成功です（数値は環境によって違います）。

```
hvxp: ===== hvxp 0.1.0 (milestone 1) loading =====
hvxp: vendor='Microsoft Hv' maxleaf=0x4000000B
hvxp: hypervisor version 10.0 build 26100
hvxp: privileges=0x00002E7F features=0x... recommend=0x...
hvxp:   SynIC regs   : yes
hvxp:   Hypercall MSR: yes
hvxp:   VP index MSR : yes
hvxp: hypercall page at VA 8xxxxxxx PA 0x...
hvxp: test hypercall NotifyLongSpinWait -> status 0x0000 (OK, hypercall path works)
hvxp: milestone 1 complete. 'sc stop hvxp' to unload.
```

### F-4. 後片付け [XP]
- 止めるとき：コマンドプロンプトで `sc stop hvxp`
- 消すとき：CD の `uninstall.cmd`

`start= demand`（手動起動）で登録しているので、万一ブルースクリーンになっても、再起動すればドライバーは読み込まれません。

---

## 結果を送ってください
次の 2 つを送ってもらえれば、マイルストーン 2（VMBus 接続）に進みます。
1. マイルストーン 0 の結果（ログオン画面が出たかどうか）
2. WinDbg に出た `hvxp:` で始まる行すべて
