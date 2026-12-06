# 02. マイルストーン 2：VMBus に接続する

## 今回やること
XP のカーネルから **VMBus**（Hyper-V とゲストをつなぐ専用の通り道）に接続し、Hyper-V が XP に「提供できるデバイス（オファー）」の一覧をもらって、WinDbg に表示します。

仕組みの要点は次のとおりです。
- **SynIC**（Hyper-V の仮想割り込みコントローラー）を有効にします。ホストからのメッセージは、XP のメモリ上の「メッセージページ」に届きます。
- 本来は割り込みでメッセージの到着を知らせてもらいます。ただ、そのためには XP の割り込みテーブルに手を入れる必要があり、最初の一歩には重すぎます。そこで今回は**割り込みを止めた（マスクした）まま、10 ミリ秒ごとにメッセージページを見に行く（ポーリング）**方式にしています。
- 接続の手順は次の順番です。
  1. `INITIATE_CONTACT`：「VMBus のこのバージョンで話したい」と申し込みます（4.1 → 4.0 → 3.0 の順に試します）。
  2. `VERSION_RESPONSE`：ホストが受け入れるかを返します。
  3. `REQUESTOFFERS`：デバイスの一覧を要求します。
  4. `OFFERCHANNEL` × 数件 → `ALLOFFERS_DELIVERED`：一覧が届きます。
- ドライバーを止めるときは `UNLOAD` を送って、きちんと切断します。

## 手順

### 1. ファイルを差し替えてビルドする [ホスト]
1. 新しい zip を展開し、中身で `C:\hvxp` を**上書き**します。
   - これまでに直した `tcprelay.c`、`deploy.ps1`、`install.cmd` も、修正済みの版が入っています。
2. `C:\hvxp` で `build.cmd` を実行し、`BUILD OK` を確認します。
3. 管理者の PowerShell で `deploy.ps1` を実行します。

```powershell
cd C:\hvxp
powershell -ExecutionPolicy Bypass -File .\host\deploy.ps1 -VMName "HyperV-XP"
```

### 2. 読み込む [XP]
1. 念のため、ホストでチェックポイントを取ります。
2. WinDbg がつながっていることを確認します（XP を「Windows XP DEBUG」で起動しておきます）。
3. CD の `install.cmd` を実行します。
   - 新しい `install.cmd` は、動いている古いドライバーを先に止めてから差し替えます。
   - 接続を待つので、最大で 10 秒ほどかかることがあります。

### 3. 期待されるログ [ホスト：WinDbg]
次のような流れになれば成功です。

```
hvxp: ===== hvxp 0.2.0 (milestone 2) loading =====
...（マイルストーン 1 と同じ行）...
hvxp: SynIC version 0x1
hvxp: SynIC on. SIMP=0x... SIEFP=0x... SINT2=0x...100F0 (masked, polling)
hvxp: VP index of this CPU = 0
hvxp: INITIATE_CONTACT version 4.1 ...
hvxp:   VERSION_RESPONSE supported=1 state=0
hvxp: VMBus CONNECTED, protocol 4.1
hvxp: OFFER relid=1 conn=... Heartbeat
hvxp:   type     57164F39-9115-4E78-AB55-382F3BD5422D
...（デバイスの数だけ続きます）...
hvxp: ALLOFFERS_DELIVERED (n offers)
hvxp: polling thread started (every 10 ms)
hvxp: milestone 2 running. 'sc stop hvxp' to unload.
```

### 4. 止めて、もう一度読み込む [XP]
切断と再接続がきちんとできるかも確かめます。

```bat
sc stop hvxp
sc start hvxp
```

`sc stop` で WinDbg に `VMBus UNLOAD complete` が出て、`sc start` でもう一度 `VMBus CONNECTED` になれば成功です。

## うまくいかないとき
- **`no VERSION_RESPONSE within 5 s` が 3 回出て `VMBus connection FAILED`**
  割り込みを止めたままだと、ホストがメッセージを届けてくれない可能性があります。これは今回いちばん心配している点です。ログをそのまま送ってください。割り込みを使う方式に切り替えます。
- **`PostMessage ... failed, status 0x....`**
  ステータスの値を送ってください。
- **ブルースクリーンで WinDbg が止まった**
  WinDbg で `!analyze -v` を実行して、出た内容を送ってください。そのあとチェックポイントに戻します。

## 結果を送ってください
WinDbg に出た `hvxp:` で始まる行を、**最初から `sc stop` / `sc start` のあとまで全部**送ってください。
とくに `OFFER` の一覧は、次のマイルストーン（チャネルを開く）の土台になります。
