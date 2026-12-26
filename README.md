# ESP-Mosaico LE Audio Player

ESP-Mosaico（ESP32-S31）を **LE Audio の Player 側（Central / BAP Unicast Client）**
にして、LE Audio 対応イヤホン（Unicast Server / Acceptor）に接続し、テストトーンを
LC3 エンコードして ISO チャネル（CIS）で送るファームウェアです。

加えて **Peripheral / GATT サーバとして iPhone アプリから BLE で MP3 を受信**し、
SPIFFS に保存して再生できます（イヤホン接続と同時動作を狙った dual role 構成。
転送プロトコルは下記「BLE MP3転送」参照）。曲が無い間は従来どおりテストトーン、
転送完了で自動再生、曲終了後は無音です。

本体の 480×480 AMOLED には状態表示 UI（検索中／発見／接続中／接続済み／
再生中／転送中＋進捗％／エラー、日本語表示）が出ます。シリアルコンソールから
`shot` / `shotseq` コマンドで画面をキャプチャでき、README 用 GIF の素材を
撮れます（下記「画面 UI とスクリーンショット」参照）。

> **実機未検証です。** ビルドが通ることまでは確認済みですが、実イヤホンとの接続・
> 音出しはまだ確認していません。最初の実機確認手順と想定ログは下記参照。

ベースは ESP-IDF v6.1 のサンプル
`examples/bluetooth/esp_ble_audio/bap/unicast_client` です。
受信側プロジェクト `esp-mosaico-le-audio`（Unicast Server + Broadcast Sink）とは
別プロジェクトで、そちらは変更していません。

## ベースサンプルとの差分

| 項目 | サンプル | 本プロジェクト |
|---|---|---|
| 接続相手 | 名前が `BAP Unicast Server` の相手だけ | **ASCS サービスデータ、または ASCS/PACS/CAS UUID を広告する connectable な相手**（実イヤホン想定）。menuconfig で名前フィルタも可能 |
| 送信データ | ダミーバイト（seq 番号で memset） | **テストトーンを LC3 エンコード**（espressif/esp_audio_codec の `esp_lc3_enc_*`） |
| 音源 | なし | `main/audio_source.c` に分離。L=440Hz / R=660Hz サイン波（左右判別用）。保存済み MP3 の再生中／停止後は `mp3_player.c` が供給（下記） |
| BLE 転送 | なし | **iPhone アプリから MP3 を受信する GATT サーバ**（dual role）。SPIFFS 保存・単曲上書き・CRC 検証・自動再生 |
| 画面 UI | なし | **480×480 状態表示 UI**（受信側プロジェクトの配色・日本語フォントを流用）＋シリアル経由スクリーンショット（`shot`/`shotseq`） |
| チャネルロケーション | 全 ASE が FRONT_LEFT | sink #0=FRONT_LEFT、sink #1=FRONT_RIGHT |
| プリセット | 16_2_1 固定 | menuconfig 選択（16_2_1 既定 / 48_2_1 / 48_4_1） |
| source ASE（マイク） | sink と一緒に configure/start | 既定は **configure しない**（discovery とログのみ）。menuconfig で有効化可 |
| sink ASE が無い相手 | そのまま滞留 | 切断して再スキャンに戻る |
| スキャン中のログ | 開始時のみ | 10 秒ごとに `Still scanning...` ハートビート |
| デバイス名 / TAG | `BAP Unicast Client` / `BAP_UCL` | `Mosaico LE Player` / `LE_PLAYER` |
| ボード設定 | 汎用 | Mosaico 向け：16MB flash、PSRAM へ LE Audio の .bss/heap 配置、6MB factory パーティション（受信側プロジェクトと同レイアウト） |
| timestamp TX モード | SDU 先頭 4 バイトに timestamp を上書き | LC3 フレームを壊すので上書き廃止（`send_ts` のみ） |

接続後の流れ（ペアリング → MTU → GATT discovery → PACS/ASCS discovery →
Config → QoS → Enable → ISO Connect → Start）はサンプルの状態機械をそのまま使っています。
sink ストリームの Start は仕様どおりサーバ（イヤホン）側が行い、Start 通知を受けて
TX スケジューラが 10ms ごとに 1 SDU 送ります。

## 設定（menuconfig）

`idf.py menuconfig` → **ESP-Mosaico LE Audio Player**

- **LC3 unicast preset**: 既定 `16_2_1`（16kHz / 10ms / 40 octets）。
  BAP の必須構成なのでまずこれで。イヤホンが PACS で対応していれば
  `48_2_1`（48kHz / 100 octets）や `48_4_1`（120 octets）の方が音は良いです。
- **Only connect to this advertised name**: 空欄なら最初に見つかった LE Audio
  デバイスに接続。周囲に複数ある場合はイヤホンの広告名を入れてください。
- **Also configure source ASEs**: イヤホンのマイク側も張る場合のみ ON
  （受信音声は現状破棄）。
- **Test tone frequency / amplitude**: トーンの周波数と音量（既定 25%）。
- **Enable display UI**: 画面 UI とスクリーンショット機能（既定 ON）。
  CoreBoard リビジョン（V1.2 既定 / V1.0）で LCD ピンが切り替わります。

## ビルド・書き込み

ESP-IDF v6.1（esp32s31 はプレビューターゲット）を使います。

```bash
. ~/esp/esp-idf-v6.1/export.sh
cd ~/workspace/esp-mosaico-le-audio-player
idf.py --preview set-target esp32s31   # 初回のみ
idf.py build
```

Mac で書き込む場合（ポート名は環境に合わせて読み替え。`ls /dev/cu.usbmodem*` 等で確認）:

```bash
idf.py -p /dev/cu.usbmodemXXXX flash monitor
```

モニタ終了は `Ctrl-]`。

NimBLE ホストでビルドしたい場合はサンプル同様
`-DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.nimble"` を
別ビルドディレクトリで指定してください（既定は Bluedroid、未検証）。
**MP3 転送サービスは Bluedroid のみ**です（NimBLE ではスタブになり転送・
再生制御はできません。保存済み曲の再生コード自体は共通ですが、曲を入れる
手段がありません）。

## 画面 UI とスクリーンショット

本体画面（CO5300 480×480、受信側プロジェクトと同じ明るいポップ配色・
日本語フォント）に、実イベントと連動した状態を表示します（表示専用、
タッチ操作は未実装）。

| 状態 | 表示 | ドット色 |
|---|---|---|
| イヤホン検索中 | 「検索中」 | 黄 |
| イヤホン発見 | 「発見」＋広告名 | 黄 |
| 接続中（ペアリング〜設定） | 「接続中」＋広告名 | 黄 |
| 接続済み（ストリーム開始前） | 「接続済み」＋広告名 | 青 |
| 再生中 | 「再生中」＋曲名（MP3）または「テストトーン送信中」 | 緑 |
| BLE 転送中 | 「転送中」＋曲名と進捗％、下カードに進捗バー | 黄 |
| エラー（接続失敗・CRC 不一致等） | 「エラー」＋内容を約6秒表示 | 赤 |

バッジ「イヤホン」は接続／再生中に、「iPhone転送」は iPhone 接続／
転送中に白地で光ります。下カードは保存済みの曲（曲名・再生中／停止中）、
曲が無ければ「テストトーン」と表示します。

### スクリーンショット（README / GIF 素材）

USB シリアルコンソール（`mosaico>` プロンプト）にコマンドを送ると、
現在の画面をフレーミング付きでシリアルへ出力します。

```
shot [scale]                  1枚。scale 1=480x480（既定）、2=240x240
shotseq <枚数> <間隔ms> [scale]  連続キャプチャ（GIF素材用）
```

1フレームの形式（ホスト側スクリプトがこのマーカーで切り出します）:

```
<<<MOSAICO_SHOT_BEGIN seq=0 w=480 h=480 fmt=rgb565le bytes=460800 crc32=xxxxxxxx>>>
<RGB565 little-endian ピクセルの base64、76桁改行>
<<<MOSAICO_SHOT_END seq=0>>>
```

送信中は通常ログを止めるので、ログと混ざりません。480×480 は
460,800 バイト（base64 で約 614KB）/フレーム、240×240 はその 1/4 です。
USB シリアル（USB Serial/JTAG）では実効速度は環境依存なので、
GIF 素材は `shotseq 30 500 2`（240×240、0.5秒間隔、30枚）のような
縮小＋間隔指定がおすすめです。GIF 化そのものは撮れた PNG 群から
別途行います（素材は `docs/readme-gif/` に保存されます）。

## 実機テスト（Windows）

`tools/windows/mosaico_test.bat` をダブルクリックするとメニューが出ます
（依存パッケージ esptool / pyserial が無ければ自動で pip install します）。

```
[1] Flash + monitor 15s + screenshot
[2] Flash only
[3] Monitor (Ctrl-C to stop)
[4] Screenshot (1 frame, 480x480)
[5] Screenshot sequence for GIF (30 frames, 240x240)
```

コマンドラインでも同じことができます（Python 3.11 前提）:

```bat
tools\windows\mosaico_test.bat flash
tools\windows\mosaico_test.bat monitor
tools\windows\mosaico_test.bat shot
tools\windows\mosaico_test.bat shotseq --count 30 --interval-ms 500 --scale 2
```

- COM ポートは自動検出します（Espressif VID 0x303A を優先。候補が
  複数あれば一覧から選択。`--port COM5` で明示指定も可）。
- 書き込みは `build/flash_args` のオフセット／モードどおり
  （bootloader 0x2000、パーティション 0x8000、アプリ 0x10000）で
  esptool を実行します。事前に `idf.py build` 済みの `build/` が必要です。
- シリアルログは `docs/readme-gif/serial.log` に保存され、
  スクリーンショットは同フォルダに PNG で保存されます。
- 書き込み後に画面へ「検索中」が出て、イヤホンをペアリングモードに
  すると「発見」→「接続中」→「再生中」と遷移すれば成功です。
  ログ側の想定は下記「想定ログ」参照。

## イヤホン側の準備

1. イヤホンを **ペアリングモード** にする（ケースのボタン長押し等、機種依存）。
   LE Audio 対応でも、通常の再接続待ち状態では ASCS/PACS を広告しない機種があります。
2. スマホ等と既に接続中だと広告しないことがあるので、スマホの Bluetooth を切るか
   イヤホンとの接続を解除しておく。
3. Mosaico を起動すると自動でスキャン → 接続 → ペアリング（Just Works、ボンディングあり）
   → ストリーミング開始まで進みます。操作は不要です。
4. 左右で違う高さのトーン（左 440Hz / 右 660Hz）が聞こえれば成功です。

注意: 完全ワイヤレスイヤホンは左右が別デバイス（Coordinated Set）のことが多く、
本 v1 は **1 台（片耳、またはヘッドホン型の 1 デバイス）との 1 ACL 接続** のみです。
両耳同時再生には CSIP 対応と 2 ACL 接続が別途必要です。

## BLE MP3転送（iPhoneアプリ）

イヤホンへの Central 接続と並行して、Peripheral として広告し、iPhone アプリ
から MP3 を受け取ります。プロトコルは固定仕様です（アプリ側もこの表どおり）。

### GATT サービス

| 項目 | UUID | プロパティ |
|---|---|---|
| サービス | `9E5A0001-1B2C-4D3E-8F40-4D4F53414943` | primary |
| CTRL | `9E5A0002-1B2C-4D3E-8F40-4D4F53414943` | Write / Write Without Response |
| DATA | `9E5A0003-1B2C-4D3E-8F40-4D4F53414943` | Write Without Response |
| STATUS | `9E5A0004-1B2C-4D3E-8F40-4D4F53414943` | Read + Notify（CCCD 付き） |

広告は legacy PDU（iOS CoreBluetooth が確実に見える形式）で、広告パケットに
サービス UUID、スキャンレスポンスに Complete Local Name `Mosaico LE Player`
を入れます（両方を広告パケットに入れると 31 バイト制限を超えるため）。
イヤホン接続中・スキャン中も広告を継続し、開始に失敗したら 3 秒ごとに
再試行します。iPhone 接続時は MTU 517（ローカル設定）、PHY 2M 優先、
接続間隔 15〜30ms を希望します（実際に決めるのは iOS 側）。

### CTRL コマンド（1 バイト目がコマンド）

| コード | 名前 | ペイロード |
|---|---|---|
| `0x01` | BEGIN | `[0x01][u32 total_size LE][u32 crc32 LE][ファイル名 UTF-8 最大64バイト]` |
| `0x02` | END | なし。CRC・サイズ検証 |
| `0x03` | ABORT | なし。受信中ファイルを破棄 |
| `0x04` | PLAY | なし。保存済み曲を先頭から再生 |
| `0x05` | STOP | なし。再生停止→無音（テストトーンには戻らない） |
| `0x06` | QUERY | なし。STATUS 状態通知を送る |

DATA は MP3 の生バイト列を順序どおり（ヘッダなし、MTU-3 バイトずつ
Write Without Response）。CRC32 は通常の zlib CRC-32（初期値 0）です。

### STATUS 通知

| コード | 形式 | 意味 |
|---|---|---|
| `0x10` | `[0x10][u32 received LE]` | 受信 ACK。BEGIN 受理時（received=0）と受信 16KB ごと。アプリは未 ACK 64KB 以内に抑える |
| `0x11` | `[0x11][u8 result]` | END 検証結果。0=CRC OK / 1=CRC 不一致 / 2=サイズ不一致 |
| `0x12` | `[0x12][u8 state][曲名 UTF-8…]` | 再生状態。0=停止/曲なし 1=再生中 2=受信中。接続時（CCCD 有効化時）・QUERY 時・状態変化時に通知。曲名は**保存済み曲**の名前（受信中は旧曲名、旧曲を消して受信中は空） |
| `0x1F` | `[0x1F][u8 error_code]` | エラー（下表） |

STATUS の Read でも `[0x12]…` と同じ状態パケットが返ります。

| error_code | 意味 |
|---|---|
| 1 | 容量超過（BEGIN の total_size が上限超え） |
| 2 | BEGIN なしの DATA / END |
| 3 | 保存失敗（SPIFFS 書き込み・確定失敗、ストレージ未初期化） |
| 4 | 再生不可（曲なし・デコード不可・受信中の PLAY） |
| 5 | 不正な CTRL コマンド（短すぎる BEGIN・未知コード） |

### 使い方の流れ

1. Mosaico を起動（イヤホン接続は従来どおり自動。順序はどちらが先でも可）。
2. iPhone アプリで `Mosaico LE Player`（上記サービス UUID）に接続し、
   STATUS の Notify を有効化 → 現在の状態通知が届きます。
3. BEGIN（サイズ・CRC32・曲名）→ ACK(0) を待つ → DATA を送りながら
   ACK で未 ACK 64KB 以内に抑える → END。
4. 結果 0（CRC OK）で保存が確定し、**自動で再生開始**します。
   PLAY / STOP / QUERY で制御できます。
5. 途中切断・ABORT・CRC/サイズ不一致では受信中ファイルは破棄され、
   旧曲はそのまま残ります（下記の容量都合で旧曲を先に消した場合を除く）。
   再接続後は BEGIN からやり直してください。
6. 再生中に新規転送（BEGIN）が来たら、再生を止めて受信を優先します。
   容量超過などで BEGIN が拒否された場合は再生は止まりません。

### 保存容量と転送時間

- パーティション: factory 6MiB（アプリ、現在約 1.4MiB）+ **storage 8MiB**
  （SPIFFS、`partitions.csv`）。単曲上書き方式（`track.mp3` + 曲名メタ）。
- **1 曲の上限は 7.5MiB**、かつ BEGIN 時点の空き容量 − 64KiB（SPIFFS の
  管理領域・GC 余裕）以下です。受信中は一時ファイルに書き、CRC OK 後に
  rename で正式ファイルへ置換します。通常は旧曲を残したまま受信しますが、
  旧曲と並ぶと収まらないサイズの場合は BEGIN 時に旧曲を先に削除します
  （その転送が失敗すると曲なしになります）。上限超過はエラー 1。
- 転送時間の目安（理論値、未実測）: 2M PHY + MTU 517 でも iOS の接続間隔や
  イヤホン ISO との電波共有で実効は幅が大きく、**50〜100KB/s 程度なら
  5MB で約 1〜2 分**。1M PHY に落ちたり接続間隔が長くなるとさらに遅くなります。

### 再生まわり

- デコードは esp_audio_codec 2.6.2 の `esp_mp3_dec_*`、専用タスク +
  リングバッファ経由で TX スケジューラ（10ms 周期）をブロックしません。
  ID3v2 タグはスキップします。ステレオは L/R 各チャネル、モノラルは両方へ。
- MP3 のサンプルレート（44.1kHz 等）から LC3 プリセットのレート
  （16kHz / 48kHz）へ**自前リサンプル**します（1 次ローパス + 線形補間。
  esp_audio_codec にリサンプラが無いため）。ポリフェーズの
  アンチエイリアスではないので、**44.1kHz→16kHz（既定 16_2_1）では
  高域の折り返しが聞こえる可能性**があります。音楽用途は 48kHz プリセット
  （48_2_1 / 48_4_1、アップサンプル中心）の方が素直です。
- 曲終了後は無音（ループなし）。起動直後は曲があってもテストトーンで、
  PLAY か転送完了で再生に切り替わります。STOP 後は無音のままです。
- イヤホン未接続の間はリングバッファが満ちたところでデコードが止まり、
  接続して TX が引き始めると続きから再生されます。

## 想定ログ（成功時）

TAG は `LE_PLAYER`。

```
I LE_PLAYER: ESP-Mosaico LE Audio Player: preset 16000 Hz / 40 octets, tone L=440 Hz R=660 Hz, target name "(any)"
I LE_PLAYER: Scanning for LE Audio earbuds (ASCS/PACS advertiser)...
I LE_PLAYER: Still scanning for LE Audio earbuds...        (10秒ごと、見つかるまで)
I LE_PLAYER: LE Audio earbuds found: name "..." addr xx:xx:... announcement ... contexts 0x...
I LE_PLAYER: Connected: handle ... role ... peer ...
I LE_PLAYER: Security: handle ... level ... bonded ...
I LE_PLAYER: MTU updated: handle ... mtu ...
I LE_PLAYER: Service discovery complete: handle ...
I LE_PLAYER: [SNK] Discovering...
I LE_PLAYER: [SNK #0] Endpoint discovered
I LE_PLAYER: [SNK] Discovery complete
I LE_PLAYER: [SRC] Discovering... / Discovery complete
I LE_PLAYER: Configuring N sink ASE(s) with preset 16000 Hz / 40 octets
I LE_PLAYER: [SNK #0] Config ACK'd / Stream configured, QoS preference: ...
I LE_PLAYER: Unicast group created (... pair(s))
I LE_PLAYER: [SNK #0] QoS set
I LE_PLAYER: [SNK #0] Enabled
I LE_PLAYER: Pair[0] connecting (SNK first)
I LE_PLAYER: [SNK #0] ISO connected (pair[0])
I LE_PLAYER: [SNK #0] Stream started
I LE_PLAYER: [SNK #0] LC3 encoder: 16000 Hz, 10 ms, 40 octets/frame
I LE_PLAYER: [SNK #0] Started TX without timestamps (SDU 40, interval 10000 us)
```

切断時は `ISO disconnected, reason 0x..` → `Disconnected: handle ... reason 0x..`
の後に自動で再スキャンに戻ります。

転送まわり（TAG は `BLE_XFER` / `TRACK_STORE` / `MP3_PLAYER`）:

```
I TRACK_STORE: SPIFFS mounted: total ... free ..., track none (0 bytes) ""
I MP3_PLAYER: MP3 player ready: out 16000 Hz, ring 16384 frames
I BLE_XFER: Transfer service started (ctrl .. data .. status ..)
I BLE_XFER: Advertising "Mosaico LE Player" (transfer service)
I BLE_XFER: Phone connected: conn_id .. handle ..
I BLE_XFER: STATUS notifications enabled
I BLE_XFER: BEGIN "song.mp3": 5242880 bytes, crc32 0x........
I TRACK_STORE: Track stored: "song.mp3" 5242880 bytes (free ...)
I MP3_PLAYER: Playing "song.mp3": 44100 Hz, 2 ch, 320000 bps -> 16000 Hz
I MP3_PLAYER: Track finished
```

## トラブルシューティング

### 書き込みは成功するが起動しない／USBが消える（2026-12-26 実機で発生）

症状: esptool 書き込み成功後、Espressif の COM ポートは現れるが
pyserial で読むと即 `ClearCommError failed (PermissionError 13)` で切れる。

考えられる原因と対策（実施済み）:

1. **コンソールが UART0 だった**: IDF 既定の主コンソールは UART0 で、
   USB Serial/JTAG は副コンソール（出力のみ）。スクリーンショットの
   REPL（stdin）も UART0 側にあり、USB ポートからはコマンドが届かなかった。
   → `sdkconfig.defaults` で `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y` にし、
   ログも REPL も USB ポートに統一した。
2. **pyserial が DTR/RTS をアサートしてチップをリセット保持していた疑い**:
   ESP の USB Serial/JTAG では DTR/RTS が reset/boot を駆動するため、
   ポートを開いただけでダウンロードモード／リセット保持になり、
   最初の read でデバイスが消えたように見えることがある。
   → `mosaico_test.py` は DTR/RTS を落としてからポートを開く。
3. メインスレッドのスタックが既定 3584 で、UI/BT/SPIFFS 初期化の
   呼び出し深度に対して余裕がなかった疑い → 8192 に拡大。
4. 起動直後に `=== ESP-Mosaico LE Audio Player boot, reset reason N ===`
   を出すようにした。reset reason が 4=panic / 6=task WDT / 9=brownout 等
   ならクラッシュループ、そもそもこの行が出なければ書き込み先ポート違い
   （別の Espressif ポートに書いた）かコンソール未到達を疑う。

### ポート番号が変わる／複数ある

- Mosaico は Espressif の COM ポートが複数現れることがあり、書き込み後や
  抜き差しで番号が変わる（例: COM7/COM8 → COM11/COM12）。
  スクリプトは一覧（VID:PID 付き）から選べるほか、`COM12` のように
  ポート名を直接入力できる。書き込み先とモニタ先が同じポートか確認すること。
- 書き込みで `No serial data received` の場合は別ポートを試す。
- どうしても応答しない場合はダウンロードモード:
  BOOT を押しながら RESET を押し、BOOT を離してから書き込む
  （画面は真っ黒で正常）。
- ドライバは Windows 標準（usbser.sys）で足りる。COM ポートとして
  現れていればドライバ不足ではない。

## 既知の制限・未検証事項

- **実機未検証**（実イヤホン接続・音出し・長時間安定性すべて未確認）。
- **Central（イヤホン）+ Peripheral（iPhone）の同時動作も未検証**です。
  ACL 数は 3 に増やし、iPhone 接続イベントがイヤホン用状態機械に触れない
  よう role / conn_handle でガードしていますが、スキャン・広告・ISO・
  転送が電波を共有したときの実効スループットや安定性は未実測です。
  広告セットは ext adv instance 0 の 1 本のみ（
  `CONFIG_BT_LE_MAX_EXT_ADV_INSTANCES=1`）で、LE Audio スタック側が
  広告を使う構成（Broadcast 等）とは競合し得ます。
- MP3 転送は Bluedroid のみ（NimBLE はスタブ）。暗号化・ペアリングは
  要求しないので、範囲内の誰でも接続して曲を上書きできます。
- リサンプル品質は簡易実装（上記）。MP3 以外の形式、シーク、一時停止、
  複数曲・プレイリストには未対応（単曲上書きのみ）。
- 転送中に電源が落ちると一時ファイルが残りますが、次回起動時に削除され
  再生対象にはなりません。パーティション構成を変えた初回起動では
  storage がフォーマットされ、保存曲は消えます。
- 1 ACL のみ。CSIP（左右セット）未対応のため、完全ワイヤレスでは片耳だけの可能性が高い。
- PACS の対応コーデックを見てプリセットを自動選択する機能はなし。相手が
  16_2_1 非対応だと Config が reject されます（ログの `Config rejected` で判別可能）。
  その場合は menuconfig でプリセットを変えて再試行してください。
- sink ASE が 1 本でステレオ（2ch フレームブロック）を要求する相手には未対応
  （1 ASE = 1ch 前提）。
- 音量制御（VCP）、メディア制御（MCP/MCS）、CAP initiator としての振る舞いは未実装。
  あくまで BAP Unicast Client です。イヤホンによっては CAS/CAP 前提で
  接続を拒む可能性があります。
- ストリーミング中の再接続・ASE の再 configure はサンプル準拠で、切断後は
  最初からスキャンし直します。
- NimBLE ホストビルドは未検証（コードはサンプル由来のまま）。
- 画面 UI は表示専用（タッチ操作なし）。ES8311 スピーカ出力は使っていません。
- スクリーンショット（`shot`/`shotseq`）と Windows テストスクリプトも
  実機未検証です。キャプチャは LVGL のスナップショット描画なので実画面と
  同じ絵になるはずですが、色順（RGB565 の並び）や転送速度は実機で要確認です。
  スクリプト側のフレーミング解析・PNG 生成・flash 計画はモックで検証済みです。

## ファイル構成

```
CMakeLists.txt / partitions.csv / sdkconfig.defaults[.esp32s31|.nimble]
main/
  main.c            状態機械（スキャン絞り込み・discovery・Config/QoS/Enable/Connect、
                    iPhone 接続イベントのガード）
  central.h         ホスト抽象化インターフェース
  bluedroid/central.c, nimble/central.c
  bluedroid/ble_transfer.c  iPhone MP3 転送 GATT サーバ + 広告 + プロトコル
  nimble/ble_transfer.c     NimBLE 用スタブ（転送は Bluedroid のみ）
  ble_transfer.h    転送サービスのインターフェース
  track_store.c/.h  SPIFFS 単曲保存（track.mp3 / 一時ファイル / 曲名メタ）
  mp3_player.c/.h   MP3 デコード + リサンプル + リングバッファ
  stream_tx.c/.h    TX スケジューラ + LC3 エンコード
  audio_source.c/.h テストトーン音源（再生中は mp3_player が供給）
  player_config.h   プリセット選択 → サンプルレート/フレームサイズ
  player_state.c/.h UI 用の共有状態（イヤホン/iPhone/転送/エラー）
  ui.c/.h           480x480 状態表示 UI（受信側から配色・初期化を流用）
  screenshot.c/.h   シリアルコンソール shot/shotseq（base64 RGB565）
  font_jp_20.c / font_jp_32.c / font_jp.h  日本語フォント（受信側から複写）
  Kconfig.projbuild menuconfig 項目
  idf_component.yml example_init/example_utils + esp_audio_codec + LCD/LVGL
tools/windows/
  mosaico_test.py   Windows 実機テスト（flash/monitor/shot/shotseq）
  mosaico_test.bat  ダブルクリック用ラッパー（メニュー表示）
docs/readme-gif/    スクリーンショット PNG と serial.log の保存先
```


## 診断ビルド（起動しない場合の切り分け）

書き込み成功後にUSBポートが戻らず画面も真っ黒な場合、段階的
診断ビルドで切り分ける。`diag/*.defaults` を
`SDKCONFIG_DEFAULTS` の末尾に足して別ビルドディレクトリで作る。

| ビルド | 内容 | 見えたら分かること |
|---|---|---|
| `build-diag-minimal` | 起動目印＋1秒ハートビートログ＋表示電源GPIOトグルのみ。コンソールは受信側と同じUART0主＋USB Serial/JTAG副 | ポートが戻りハートビートが出れば、ブートローダ/flash/PSRAM/コンソールは正常で、犯人はアプリ初期化側。出なければコンソール/USB/電源/ボード側 |
| `build-diag-ui-only` | 最小＋UI初期化 | 画面表示・ハートビート継続でUIは無罪。ここで死ねばLCD/I2C/タッチ/LVGL |
| `build-diag-bt-only` | UI/SPIFFS/MP3なし、BLE＋LE Audioのみ | スキャンログが出ればBT無罪。ここで死ねばBT/ISO/PSRAM配置 |

書き込みは通常版と同じ3ファイル（bootloader 0x2000 /
partition-table 0x8000 / app 0x10000）を各 `build-diag-*/`
から使う。順番は minimal → ui-only → bt-only → 通常版。
