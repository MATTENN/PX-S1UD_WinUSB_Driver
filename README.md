# PX-S1UD / PX-Q1UD WinUSB Driver (Windows 10 / 11 / Server 2022 / 2025)

PLEX **PX-S1UD** および **PX-Q1UD**（Siano SMS2270 / RIO チップ搭載 ISDB-T USB チューナー）を、**Windows 10 / 11 / Windows Server 2022 / 2025** の **コア分離（HVCI / メモリ整合性）ON・セキュアブート ON・テストモード OFF** のまま、OS にブロックされずに動作させるためのネイティブ WinUSB ユーザー空間ドライバ一式です。

## 特長

- **OS にブロックされない**: カーネル層には Windows 標準同梱・Microsoft 署名済みの **`WinUSB.sys`** のみを使用。古い公式カーネルドライバ（`smsbda.sys` 等）は不要。
- **外部 DLL / VC++ ランタイム不要**: Windows ネイティブ WinUSB API (`winusb.dll`) + OVERLAPPED 非同期バルク転送リング（32 本 × 16KB、`RAW_IO` 有効）で実装し、MSVC 静的ランタイム (`/MT`) でビルド。
- **BonDriver (`IBonDriver2` 準拠・x64 / x86)**: TVTest / EDCB / EpgDataCap_Bon / RecTask 等に DLL を置くだけで利用可能。
- **複数台 & PX-Q1UD（4 チューナー同時）対応**: 排他オープンによる空きチューナー自動選択（`DeviceIndex=-1`）に対応し、EDCB 等で 4 チューナー以上を同時録画可能。
- **チャンネル見失い監視・自動復旧（Watchdog）**: 視聴・録画中の TS 途絶／復調アンロック／USB エラーを自動検知し、自動再選局（必要時は WinUSB 再オープンまで段階的に試行）およびファイルログ記録に対応。
- **診断・録画 CLI (`px_s1ud_cli.exe`)**: デバイス一覧、チャンネルスキャン、リアルタイム監視（C/N 比・電力・ビットレート・TEI/CC エラー・ドロップ・復旧回数）、MPEG-TS ファイル/標準出力（Mirakurun / mirakc 連携）。

## 対応機種

- **PLEX PX-S1UD / PX-S1UD V2.0** (`3275:0080`) — 実機検証済み
- **PLEX PX-Q1UD** (`3275:0080` × 4 チューナー) — 6 チューナー同時フルレート受信（PX-Q1UD + PX-S1UD + V2.0）実機検証済み
- **Siano RIO 互換機** (`187F:0600`, `187F:0302`) — コード対応

## 構成ファイル

- `x64/BonDriver_PX_S1UD_WinUSB.dll`, `x64/BonDriver_PX_S1UD_WinUSB.ini`: 64bit 版 BonDriver（TVTest x64 / EDCB x64 向け）
- `x86/BonDriver_PX_S1UD_WinUSB.dll`, `x86/BonDriver_PX_S1UD_WinUSB.ini`: 32bit 版 BonDriver（TVTest x86 / EDCB x86 向け）
- `x64/px_s1ud_cli.exe`, `x86/px_s1ud_cli.exe`: 動作確認・スキャン・監視・TS 出力 CLI
- `driver_setup/px_s1ud_winusb.inf`: PX-S1UD / PX-Q1UD / Siano RIO 向け WinUSB Universal INF
- `driver_setup/install-winusb.ps1`: 管理者 PowerShell 用 WinUSB 自動適用・アンインストールスクリプト
- `driver_setup/check-device.ps1`: 接続状態・HVCI・ファームウェア診断スクリプト

## 導入手順

### 1. ファームウェア (`isdbt_rio.inp`) の準備

※ライセンス上の理由から、本リポジトリには `isdbt_rio.inp` を同梱していません。プレクス公式ドライバ等から抽出した `isdbt_rio.inp` を以下のいずれかに配置してください（**32bit アプリからの `Sysnative` 経由参照にも対応**）：

1. `.ini` の `FirmwarePath` または CLI の `--firmware` で指定したパス
2. DLL / EXE と同じフォルダの `isdbt_rio.inp`
3. DLL / EXE と同じフォルダの `firmware\isdbt_rio.inp`
4. `C:\Windows\System32\drivers\isdbt_rio.inp`

### 2. PX-S1UD / PX-Q1UD に WinUSB を割り当てる（テストモード不要）

以下のいずれかで対象デバイス（`3275:0080`）に WinUSB を割り当てます：

- **方法 A（同梱スクリプト・WDK/SDK 環境向け）**: 管理者として PowerShell を開き実行
  ```powershell
  powershell -ExecutionPolicy Bypass -File .\driver_setup\install-winusb.ps1
  ```
  アンインストールする場合：
  ```powershell
  powershell -ExecutionPolicy Bypass -File .\driver_setup\install-winusb.ps1 -Uninstall
  ```
- **方法 B（Zadig を使用・一般ユーザー向け）**:
  1. [Zadig](https://zadig.akeo.ie/) を起動 → `Options` → `List All Devices`
  2. `PX-S1UD Digital TV Tuner`（`3275 0080`）を選択（PX-Q1UD の場合は 4 基分）
  3. ターゲットドライバを `WinUSB` にして `Replace Driver`（または `Install Driver`）を実行
  ※本ドライバは Zadig が生成するランダム `DeviceInterfaceGUIDs` も自動検出するためそのまま動作します。

### 3. 動作確認 (CLI)

```powershell
# 接続中の全チューナーとファームウェア検出状態を確認
.\px_s1ud_cli.exe --list

# チューナー初期化・バージョン確認（-c 指定で単局の C/N・受信電力も表示）
.\px_s1ud_cli.exe --info -c 27

# 地デジ UHF 13ch..62ch スキャン
.\px_s1ud_cli.exe --scan

# リアルタイム監視（C/N・電力・ビットレート・TEI/CC エラー・見失い/自動復旧）
.\px_s1ud_cli.exe --monitor -d 0 -c 27

# 27ch を 10 秒録画して TS ファイルへ保存（-o 省略または - で stdout 出力）
.\px_s1ud_cli.exe -c 27 -t 10 -o test.ts
```

### 4. TVTest / EDCB での利用

- **64bit 版 TVTest / EDCB**: `x64\BonDriver_PX_S1UD_WinUSB.dll` と `BonDriver_PX_S1UD_WinUSB.ini` をコピー
- **32bit 版 TVTest / EDCB**: `x86\BonDriver_PX_S1UD_WinUSB.dll` と `BonDriver_PX_S1UD_WinUSB.ini` をコピー
- **複数台 / PX-Q1UD 運用**:
  - デフォルトの `DeviceIndex=-1` で排他オープンによる空きチューナー自動選択が働くため、EDCB では DLL 1 枚のままチューナー数を接続台数に設定するだけで同時録画できます。
  - ポート固定したい場合は DLL と `.ini` をリネームコピーし、`DeviceIndex=0, 1...` または `DeviceInstanceFilter=...` を指定してください。

### BonDriver `.ini` 主な設定項目

```ini
[Settings]
DeviceIndex=-1          ; -1=空きチューナー自動選択, 0..N=インデックス固定
DeviceInstanceFilter=   ; 任意の USB Instance ID 部分一致フィルタ
FirmwarePath=           ; 空で自動探索
LockTimeoutMs=2000      ; 選局時ロック待ち上限 (ms)
TsQueueSlots=512        ; 16KB × 512 ≒ 8MB リングバッファ
EnableCatvSpace=1       ; 1=CATV (C13..C63) 空間を含める
WatchdogEnabled=1       ; チャンネル見失い監視 (1=ON, 0=OFF)
AutoRecover=1           ; 見失い時の自動再選局・WinUSB再オープン (1=ON, 0=検知のみ)
StallTimeoutMs=3000     ; TS途絶・アンロック判定時間 (ms)
LogFile=                ; 例: BonDriver_PX_S1UD.log（個体別の見失い/復旧ログ出力）
DebugLog=0              ; OutputDebugStringW 出力 (0=OFF, 1=ON)
```

### PX-Q1UD 運用のヒント

- 4 チューナー同時稼働時は消費電力が大きいため、付属の外部電源（AC アダプタ / 補助電源）を接続してください。
- 強電界環境では PX-Q1UD 内蔵ブースターにより入力電力が `-35 dBm` 付近まで過大入力になり、一部チューナーで C/N 低下やロック外れが起きることがあります。`px_s1ud_cli.exe --monitor` で `PWR` が `-40 dBm` より強い（数字が小さい）場合は、アンテナ入力に **10〜15 dB のアッテネータ（減衰器）** を入れると劇的に安定します。

## ソースからのビルド

Visual Studio（C++ ビルドツール + Windows SDK）がある環境で以下を実行すると、`dist\x64\` と `dist\x86\` へ一括ビルド＆単体テストが実行されます：

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1
```

## 参考・クレジット

Siano RIO USB フレーミングおよび ISDB-T 制御メッセージ仕様は、以下のオープンソース実装のプロトコル仕様を参考に Windows ネイティブ WinUSB API 上へ実装しています：

- Linux kernel Siano driver (`drivers/media/common/siano/`, `drivers/media/usb/siano/`)
- [Khronos31/siano-userland](https://github.com/Khronos31/siano-userland)

## ライセンス

[GNU General Public License v2.0 or later (GPL-2.0-or-later)](LICENSE)
