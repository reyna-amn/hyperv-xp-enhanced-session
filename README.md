# hyperv-xp-enhanced-session

Hyper-V 上の **Windows XP Professional SP3 (32bit)** で、VMConnect の **拡張セッション**（Enhanced Session）を使えるようにする自作ドライバー一式です。

> **English summary**
>
> A from-scratch VMBus driver stack for Windows XP SP3 (x86) guests on Hyper-V (Generation 1).
> It lets VMConnect open an **Enhanced Session** to XP over Hyper-V sockets (no network needed), and adds
> integration services that Microsoft never shipped for XP on modern Hyper-V:
>
> - `hvxp.sys` — Hyper-V detection, hypercalls, SynIC (polling), VMBus 4.1 client, hv_sock (RDP service GUID)
> - `hvrelay.exe` — service that relays the hv_sock connection to XP's own RDP server (127.0.0.1:3389)
> - Heartbeat, shutdown/restart, time sync, guest file copy (`Copy-VMFile`)
> - Synthetic HID mouse → absolute pointer in the basic session (`hvxpmou.sys` upper filter, no mouse capture)
> - Host-side PowerShell helpers: one-click launcher that switches to enhanced session automatically after boot,
>   drag-and-drop file transfer in both directions
>
> Built with WDK 7.1 (`wxp x86 fre`). Tested on Windows 11 Pro for Workstations (Hyper-V, Gen1 VM) with an XP Pro SP3 Japanese guest.
> The protocol knowledge comes from the GPL-2.0 Linux Hyper-V drivers (`drivers/hv`, `net/vmw_vsock/hyperv_transport.c`, `drivers/hid/hid-hyperv.c`);
> this project is therefore licensed under **GPL-2.0-only**.
>
> **Use at your own risk.** Kernel-mode code for an unsupported OS. Take a checkpoint of the VM before installing.
> Not affiliated with or endorsed by Microsoft. The documentation is in Japanese.

---

## できること

| 機能 | 内容 |
|------|------|
| 拡張セッション | VMConnect から XP に RDP 接続（Hyper-V ソケット経由・ネットワーク不要）。画面サイズ変更、クリップボード、ドライブ共有、音声 |
| 自動で拡張セッションへ | XP の起動完了（ハートビート）を検知して VMConnect を拡張セッションで開き直す |
| 自動ログオン | 拡張セッション接続時にユーザー名・パスワード入力を省略（任意） |
| ハートビート | Hyper-V マネージャーで「正常」表示 |
| シャットダウン / 再起動 | `Stop-VM` やホストのシャットダウンで XP を正しく終了 |
| 時刻の同期 | ホストの時刻に合わせる |
| マウス統合 | 基本セッションでもマウスが捕まらない（絶対座標） |
| ファイル転送 | ホスト→XP（`Copy-VMFile`）、XP→ホスト（拡張セッションのドライブ共有）をドラッグ＆ドロップで |
| VMBus デバイス | デバイスマネージャーの「不明なデバイス」を解消 |

できないこと：基本セッションでの音声（第 1 世代 VM にはサウンドデバイスがないため）、マルチ CPU（1 CPU 前提）、第 2 世代 VM。

## 仕組み

```
[ホスト] VMConnect（拡張セッション, EnhancedSessionTransportType = HvSocket）
      │  Hyper-V ソケット（VMBus 経由）
      ▼
[XP カーネル] hvxp.sys ── VMBus クライアント + hv_sock + 統合サービス + 合成マウス
      │  IOCTL（\\.\HvSock）                │ コールバック
      ▼                                     ▼
[XP ユーザーモード] hvrelay サービス     hvxpmou.sys（i8042prt と mouclass の間のフィルター）
      │  TCP
      ▼
 127.0.0.1:3389（XP 標準のリモートデスクトップ）
```

## 動作環境

- ホスト：Hyper-V が使える Windows 10/11 Pro・Enterprise・Workstation、または Windows Server
- ゲスト：Windows XP Professional SP3 32bit（日本語版で確認）、**第 1 世代 VM**、仮想 CPU 1 個
- ビルド：Windows Driver Kit 7.1.0（7600.16385.1）。XP 上でも Windows 10/11 上でもビルドできます

## フォルダー構成

| パス | 内容 |
|------|------|
| `driver/` | `hvxp.sys`（VMBus ドライバー本体） |
| `mouflt/` | `hvxpmou.sys`（マウスフィルター） |
| `include/` | ドライバーとユーザーモードで共有するヘッダー |
| `tools/hvrelay/` | `hvrelay.exe`（中継サービス） |
| `tools/hvsend/` | `hvsend.exe`（XP の「ホストへ送る」、進捗バー付き） |
| `tools/tcprelay/` | 事前検証用の TCP 中継ツール |
| `xp/` | XP 側のインストール用スクリプト・INF |
| `host/` | ホスト側の PowerShell スクリプト |
| `docs/install.md` | インストール手順 |
| `docs/devlog/` | 開発記録（マイルストーンごと） |

## クイックスタート

詳しくは [docs/install.md](docs/install.md) を参照してください。

1. **ビルド**：WDK 7.1 をインストールし、`build.cmd` を実行 → `out\` に成果物
2. **ホストの準備**（管理者 PowerShell、VM は停止状態）
   ```powershell
   Set-VM -VMName "HyperV-XP" -EnhancedSessionTransportType HvSocket
   Set-VMProcessor -VMName "HyperV-XP" -Count 1
   ```
3. **XP へ転送**：`host\deploy.ps1 -VMName "HyperV-XP"` で `out\` を ISO にして DVD ドライブへ
4. **XP でインストール**：DVD の `install.cmd` を管理者で実行し、再起動
5. **ホストのショートカット作成**：`host\make-shortcut.ps1`
6. デスクトップの「Windows XP」をダブルクリック → 起動後に自動で拡張セッション

## ライセンス

GPL-2.0-only。[LICENSE](LICENSE) を参照してください。

VMBus・hv_sock・統合サービス・合成 HID の各プロトコルは、Linux カーネルの Hyper-V ドライバー（GPL-2.0）を参考に実装しています。

## 免責

- 本ソフトウェアは無保証です。カーネルモードのドライバーを含むため、不具合があると XP が起動しなくなる可能性があります。**インストール前に必ずチェックポイントを作成してください。**
- Windows XP はサポートが終了した OS です。インターネットに直接つながない環境での利用を推奨します。
- Microsoft とは無関係の非公式プロジェクトです。Hyper-V、Windows は Microsoft の商標です。
