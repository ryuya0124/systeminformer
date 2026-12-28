<p align="center">
    <a href="https://systeminformer.com">
        <img src="https://github.com/winsiderss/systeminformer/raw/master/SystemInformer/resources/systeminformer-128x128.png" alt="System Informer"/>
    </a>
    <h1 align="center">System Informer (Custom Fork)</h1>
    <h5 align="center">Windows 11 タスクマネージャー代替・低負荷システムモニター（SSD 日別書き込み量・スタートアップ管理・GPU 2×2 / VRAM 強化版）</h5>
    <h6 align="center">
        Based on <a href="https://github.com/winsiderss/systeminformer">System Informer</a> by Winsider Seminars &amp; Solutions, Inc.
        and <a href="https://github.com/AoSankaku/systeminformer">AoSankaku/systeminformer</a>
    </h6>
</p>

<p align="center">
    <a href="https://opensource.org/licenses/MIT"><img src="https://img.shields.io/badge/license-MIT-blue.svg?style=for-the-badge&color=blue" alt="MIT License"/></a>
</p>

## 概要

本リポジトリは、[Winsider Seminars & Solutions, Inc.](https://github.com/winsiderss/systeminformer) によるオープンソースのシステムモニター **System Informer** と、日本語ローカライズ・プロセスグループ化等を追加した **[AoSankaku/systeminformer](https://github.com/AoSankaku/systeminformer)** をベースに、Windows 11 タスクマネージャーの使い勝手と **低負荷・正確な計測・SSD 寿命への配慮** を両立させるためのカスタムフォークです。

> **macOS ネイティブ版（Swift + AppKit + Xcode）**: **[ryuya0124/systeminformer-macos](https://github.com/ryuya0124/systeminformer-macos)**
>
> 両リポジトリは共通の契約マニフェスト（`parity/feature-parity.json`）と自動検証ツール（`tools/parity/check_parity.py`・GitHub Actions）により、全 9 タブ構成・既定設定・配色・22 言語辞書の機能差が発生しないよう自動で監視・同期しています。

## 主な追加・強化機能

### 1. SSD 日別書き込み量モニター（`SSD 書き込み` タブ）
* **物理 SSD ごとの日別書き込み量**: 「この日はどの SSD に何 GB 書き込んだか」を物理ディスク単位で確認できます。
* **アプリ別の書き込み内訳**: 選択した日付・SSD について、どのアプリがどれだけ書き込んだか（容量・割合・書き込み回数・実行ファイルパス・アイコン）を一覧表示します。
* **期間・ディスク絞り込み & CSV 出力**: 今日 / 過去 7 日 / 過去 30 日 / 全期間 / 特定日ごとの切り替えと CSV エクスポートに対応しています。
* **正確・低負荷な取得 + NVMe SMART 停止中差分補完**:
  * 稼働中は Windows カーネル標準の ETW（`DiskIo` 物理ディスクイベント）のみを利用し、外部ツールの起動や重たい WMI ポーリングは行いません。
  * **NVMe SMART 生涯カウンタ（`Data Units Written`）差分補完**: 起動時・30 分保存時・終了時のみ NVMe SSD（`BusType == BusTypeNvme` のみ、HDD スピンアップなし）の生涯書き込みカウンタを記録し、アプリ停止中に発生した書き込みも次回起動時に **`アプリ停止中 (NVMe SMART 差分)`** として当日の合計へ自動補完します。
* **SSD 寿命への配慮（追記型・低頻度保存）**:
  * 通常時はすべて RAM 上で集計します。
  * 稼働中の定期保存は **30 分間隔** で、前回保存からの増分があるアプリ行だけを差分ファイル（`YYYY-MM-DD.delta.tsv`）へ追記します（稼働中のファイル全体書き換えなし）。
  * 日付切替時とアプリ終了時のみ、日別サマリー（`%APPDATA%\SystemInformer\ssd_writes\YYYY-MM-DD.tsv`）へ 1 回だけ統合して差分ファイルを削除します。

### 2. アプリ履歴（`アプリ履歴` タブ）
* **全アプリ & ストアアプリのリソース使用履歴**: 開始日以降のアプリ別 **CPU 時間（`H:MM:SS`）・ネットワーク通信量・ディスク読み込み・ディスク書き込み** を一覧表示します（`すべてのアプリ` / `ストア アプリのみ` フィルタ・列ソート・検索・`使用履歴の削除` 対応）。
* **重い SRUM サービス不要・低負荷**: `DPS`（427 MB の `SRUDB.dat`）へ依存せず、既存のプロセス差分と ETW 統計から追加システムコールゼロで RAM 集計します。
* **SSD 寿命への配慮**: `SSD 書き込み` と同じく **30 分ごとの増分追記（`%APPDATA%\SystemInformer\app_history\history.delta.tsv`）＋終了時のみコンパクション** 方式で稼働中の全書き換えゼロです。

### 3. スタートアップ アプリ管理（`スタートアップ アプリ` タブ）
* **主要スタートアップを一元表示**: `HKCU Run` / `HKLM Run` / `HKLM Run (32-bit)` / スタートアップフォルダ / Microsoft Store アプリ（UWP）を一覧表示します。
* **Windows 11 標準互換の有効化 / 無効化**: Windows 標準の `StartupApproved` 形式で切り替えできるため、Windows の設定アプリや純正タスクマネージャーと状態が同期します。
* **最後の BIOS 時間 & スタートアップへの負荷**: UEFI の `FwPOSTTime` から最後の BIOS 時間を表示し、`Diagnostics-Performance` イベントログ（ID 101）の実測値から各アプリの起動負荷（高 / 中 / 低 / なし / 未計測）を表示します。
* ファイルの場所を開く・プロパティ表示などの基本操作にも対応しています。

### 4. プロセスの 3 区分け表示（アプリ / バックグラウンド / Windows）
* **ウィンドウ有無によるタスクマネージャー風セクション分け**: プロセス一覧を **`アプリ`**・**`バックグラウンド プロセス`**・**`Windows プロセス`** の 3 セクションに自動分類し、件数付きの見出しで折りたたみ・展開やセクション内ソートができます。
* 既存の「同じ実行ファイルのグループ化」とも併用でき、**表示 > プロセス > アプリ / バックグラウンド / Windows で区分け**（`GroupProcessesByCategory`）からいつでも切り替えられます。

### 5. GPU 2×2 エンジン切替・VRAM 強化 & 個別 SSD / NIC 自動表示・詳細スペック
* **タスクマネージャー風の GPU 2×2 グラフ**: システム情報の GPU 画面に 4 つの独立したグラフを配置し、各枠のドロップダウンから `3D`、`Copy`、`Video Encode`、`Video Decode`、`Compute`、`VR`、`OFA` などの実 WDDM エンジンや、`専用 GPU メモリ`・`共有 GPU メモリ`・`GPU 全体` を自由に選べます。
* **個別 GPU / 個別 SSD / 個別 NIC の初回自動登録**: マルチ GPU（`GPU 0` / `GPU 1`）、各物理ディスク（`ディスク 0` 〜）、各物理ネットワークアダプタ（`イーサネット` / `Wi-Fi` 等）を初回起動時からシステム情報へ自動表示します（オプションでの手動変更・解除は維持）。
* **VRAM & ハードウェア詳細スペックの常時表示**:
  * **GPU**: 専用 VRAM・共有メモリのリアルタイム `使用量 / 上限`、ドライバーのバージョン・日付・場所を常時表示。プロセス一覧にも `GPU 専用メモリ` 列を標準表示。
  * **ディスク**: 容量・種類（`NVMe SSD` / `SSD` / `HDD`）・システムディスク有無・ページファイル有無を常時表示。
  * **ネットワーク**: 接続の種類 / Wi-Fi SSID・IPv4 アドレス・IPv6 アドレスを常時表示。
* **低負荷なネイティブ取得**: `D3DKMTQueryStatistics`・WDDM カウンタ・IOCTL・IP Helper など OS ネイティブ API のみを使用し、`nvidia-smi.exe` 起動や WMI ポーリングは一切行いません。

### 6. ダークモード自動追従・タスクマネージャー風カラー (青)・パフォーマンス画面刷新
* **Windows テーマ自動追従（既定 ON）**: 初回起動時から Windows のライト / ダークモード設定へ自動的に追従します（`EnableThemeSupport=1`, `ThemeMode=0`）。ダークモード時にトップメニューバーが英語へ戻る不具合やドロップダウンの配色崩れも解消しています。
* **タスクマネージャー風カラー (青)（既定 ON）**:
  * **プロセス一覧**: 派手な既定行色分けを抑え、フラット背景＋落ち着いた青色のカテゴリ見出し帯＋青系選択ハイライトで視認性を大幅に改善しました。**表示 > プロセス > タスクマネージャー風カラー (青)**（`TaskManagerColors`）からいつでもリアルタイムに従来配色へ戻せます。
  * **パフォーマンス（システム情報）画面**: 初回から 2 ペイン（CPU）で起動し、縦スクロール＆ 2 行ライブ統計付きの幅広サイドバー＋青い選択アクセントバーを採用。グラフも Windows 11 タスクマネージャー準拠の配色（CPU/GPU＝青、メモリ＝紫、ディスク＝緑、ネットワーク＝暖色アンバー）＋アクセント色グリッド・繊細な 1px 枠線・右上最大値表示・落ち着いたダーク GroupBox 枠線へ刷新しています。
  * **UI スレッドと計算の徹底分離 & ドラッグ軽量化**: ウィンドウ移動／リサイズ中はグラフのアニメタイマーと定期再描画を一時停止し、不可視サイドバー／裏タブの毎秒更新もスキップ。さらに CPU 周波数・メモリリスト・ディスク／NIC のカーネル問い合わせもバックグラウンドワーカーへ完全移管しました。
* **トレイ常駐モード（既定 OFF）**: **表示 > トレイ アイコン > 設定 > トレイに常駐** から 1 クリックで ON/OFF できます（ON 時に通知領域アイコンが未設定なら軽量な静的アイコンを自動有効化し、`×` ボタンでトレイ格納して SSD 書き込み・アプリ履歴の継続計測が可能です）。
* **全画面の未翻訳・見切れ解消**: トップメニュー・ツールバー・VRAM 等の拡張列・システム情報（GPU / ディスク / ネットワーク / 戻る）・PCI 場所表記・スタートアップ負荷の単位まで 22 言語カタログを整備しました。

### 7. フォーク元由来の主な機能
* **System Informer 本体機能**: 詳細なプロセス・サービス・ネットワーク・ディスク・ハンドル監視、スタックトレース解析、ファイルロック元の特定、ポータブル運用。
* **AoSankaku/systeminformer 由来の改善**:
  * 22 言語ローカライズ対応（日本語 UI 対応）。
  * 同じ実行ファイルのプロセスグループ化とグループ合算ソート。
  * 分かりやすいメモリ列（RAM 使用量 / コミット量 / 専用 RAM 使用量）。

## 動作要件

* Windows 10 または Windows 11（64-bit / 32-bit）
* `SSD 書き込み` タブのリアルタイム計測（ETW）には **管理者権限** での起動が必要です（保存済み履歴の閲覧は通常権限でも可能です）。

## 使い方のヒント

### プロセスのグループ化と列のカスタマイズ
同じ実行ファイルの子プロセスだけをまとめ、初期状態で折りたたみます。Explorer が起動した別アプリはそれぞれ独立した行に表示されます。グループの親行には展開・折りたたみに関係なく合計使用量を表示し、展開操作で並べ替え位置が変わることはありません。

* 個別表示に戻すには、**表示 > プロセス** または **詳細設定** で **同じアプリのプロセスをまとめる**（`GroupProcesses`、既定値 `1`）をオフにしてください。
* プロセス一覧の列見出しを右クリックして **列の編集…** を選ぶと、列の表示・非表示や順序を自由に変更できます。
  * **RAM使用量（ワーキングセット）**: 現在 RAM に常駐しているプライベートページと共有ページの合計。
  * **コミット量（Private Bytes）**: プライベートなコミット量（現在 RAM に常駐していない領域も含む）。
  * **専用RAM使用量（プライベートWS）**: 共有ページを除く RAM 常駐量。
  * **GPU 専用メモリ（VRAM）**: 各プロセスが使用している専用 GPU メモリ量。

### SSD への不要な書き込みをさらに抑えるには
ファイルハッシュのオンライン判定（VirusTotal 等）を使わない場合は、**プラグイン** 管理から **`OnlineChecks`** を無効化すると、スキャンキャッシュ DB（`scan.db` / `scan.db-wal`）へのバックグラウンド書き込みも停止できます。

### ポータブルモード（USB メモリ等での運用）
`SystemInformer.exe` と同じフォルダに空のファイル `SystemInformer.exe.settings.xml` を作成すると、設定ファイルを実行ファイルと同じフォルダに保存できます。

## ビルド方法

Visual Studio 2022 以降が必要です。

1. リポジトリをクローン後、初回のみ `build\build_init.cmd` を実行してツールとサードパーティライブラリを準備します。
2. `build\build_release.cmd` を実行するか、Visual Studio で `SystemInformer.sln` および `plugins\Plugins.sln` を開いてビルドします。

詳細は [build/README.md](./build/README.md) を参照してください。

## クレジット & ライセンス

本ソフトウェアは以下のプロジェクトおよびコントリビューター各位の成果物に基づいています。

* **Original Project**: [System Informer](https://github.com/winsiderss/systeminformer) ([systeminformer.com](https://systeminformer.com))
  * Copyright (c) Winsider Seminars & Solutions, Inc.
  * Original Authors: `wj32`, `dmex`, `jxy-s`, and all [System Informer contributors](https://github.com/winsiderss/systeminformer/graphs/contributors)
* **Fork Base**: [AoSankaku/systeminformer](https://github.com/AoSankaku/systeminformer)
  * 22 言語ローカライズ、アプリケーション別プロセスグループ化およびメモリ列改善のベース実装
* **License**: [MIT License](./LICENSE.txt)（元プロジェクトと同一の MIT ライセンスで提供されます）
