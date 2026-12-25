# stock-runtime（試作）: 標準のライブラリをそのまま FMP3 の上で動かす

`Tools > FMP3 Runtime > Stock libraries on FMP3 (experimental)`（メニューキー
`stockrt`、プロファイル `stock-runtime`、マクロ
`TOPPERS_FMP3_RUNTIME_STOCK_RUNTIME`）の設計・到達点・制限。

**試作です。** 0.8.0-preview1 から配布物に入っていますが、メニューの名前は
experimental のままです。今のところ **M5CoreS3 だけ**に出ます。

## 何が違うか

他の構成は「FMP3 がカーネルなので M5Stack core のランタイムも FreeRTOS も
像に入らない」作りで、`Serial`・`delay()`・`Wire` などは使えません
（README の「制約」）。stock-runtime はその逆を取ります。

| | 他の構成 | stock-runtime |
| --- | --- | --- |
| M5Stack core（`core.a`: `Serial`、`delay()`、`Wire`、`WiFi` …） | リンクしない | **標準ボードと同じものをリンク** |
| ESP-IDF のライブラリ | 構成ごとに必要なものだけ、シム経由 | **`libfreertos.a` を除く全部**を標準の `ld_libs` どおりにリンク |
| FreeRTOS | 無い（構成ごとのシムが一部の API を持つ） | **FMP3 の上の互換層**（`stockrt_freertos.c`）が FreeRTOS API を持つ |
| ライブラリ（M5Unified、ESP8266Audio …） | ボード同梱の ToppersFMP3 版 | **ライブラリマネージャから入れた標準のもの** |
| スケッチ | ToppersFMP3 のヘッダを include | 標準ボード用のスケッチがそのまま通る |

置き換えているのは FreeRTOS と、FreeRTOS に直結した 3 つ（割込みアロケータ
`intr_alloc.c`、`esp_ipc.c`、`crosscore_int.c`）だけです。

## 確認済みの範囲

M5CoreS3（PSRAM 付き、スタックチャンの本体なし）で 2026-12 に確認:

- **Stackchan_dance_Arduino**（M5Unified・M5Stack_Avatar・ESP8266Audio・
  YAMLDuino・StackChan-BSP などを使う実アプリ）を、このメニューで
  （アプリが標準ボードで使う `compiler.c.elf.extra_flags` の `--wrap` 一式も
  そのまま渡して）ビルドし、`setup()` が戻り、`loop()` が回り続け
  （`loop()` の間隔の最大 18〜19 ms、80 秒以上）、**画面にアバターが表示される**。
  アプリ自身の診断出力が `Serial`（USB-Serial-JTAG）に出る。内部ヒープの空きは
  およそ 160 KB で一定、PSRAM も使える
- 例題 [`StockRuntimeBasic`](../examples/StockRuntimeBasic)（`Serial`、コア 1 の
  FreeRTOS タスク、キュー、M5Unified）
- 標準の `WiFi` ライブラリで、Android のテザリング（WPA3-SAE）に対して
  scan → 接続 → DHCP → DNS → TCP（HTTP の HEAD）を 15 秒ごとに 90 秒間（2026-12-11）。
  最初の接続で `AUTH_EXPIRE` が 1 回出てから約 6 秒でつながるのは、同じ AP に
  標準ボードで繰り返しつないでも同じだった（AP 側の振る舞い）

- Stackchan_dance_Arduino で SD（マウント、YAML と設定の読込み、診断ログの
  書込み・同期・読み戻し）と、SD の設定による Wi-Fi 接続 → NTP → HTTPS（TLS、
  Cloudflare Worker から HTTP 200）を 4 分間（2026-12-12）。同じ SD・同じ機体で
  標準ボードの建てたものと比べ、アプリの振る舞いは同じだった。当時の差は
  `loop()` の停止（Arduino タスクがコア 0 だったため。今はコア 1）と内部ヒープ

- スタックチャン本体で、Stackchan_dance_Arduino のサーボの読取りと左右 5° の動作、
  カメラの初期化、SD の設定による Wi-Fi 接続、NTP、HTTPS（Cloudflare Worker から
  HTTP 200。首を動かしている間の通信を含む）（2026-12-25）。`loop()` の間隔の最大は
  定常時 51 ms で、標準ボードと同じ程度。サーボの応答待ちの時間切れと、SD の
  未送信記録の検査の失敗が起きることがあるが、どちらも同じ機体・同じ SD の
  標準ボードの建てたものでも起きた

- スタックチャン本体で、カメラの撮影（2026-12-25）。QVGA を毎秒約 20 枚で画面に
  表示し、10 秒ごとに VGA へ切り替えて 1 枚を JPEG にする試験を繰り返した
  （ドライバの終了と再初期化を含む）。枚数は標準ボードとほぼ同じ。頭の LED 12 個も確認

- スタックチャン本体で、音声（2026-12-25）。M5Unified のスピーカーで音階、44.1 kHz の
  PCM の連続再生、SD の MP3（48 kHz）の再生、マイクで 3 秒の録音（16 kHz）とその
  再生。再生と録音にかかる時間、音の途切れの回数は標準ボードと同じ

- スタックチャン本体で、サーボの連続動作（2026-12-25）。MP3 の再生に合わせて左右
  約 ±85°、上下約 30〜80° を 70 秒 × 2 曲と、動きをランダムに続ける 60 秒 × 2 回。
  例外・リセットは 0、目標とのずれは標準ボードと同じ程度。サーボの位置の読み取りの
  失敗は 1.5〜1.9% で、標準ボードの 0.75% より多い（原因は未解明）。サーボを PWM で
  回し続ける動作は試していない

**未確認:** BLE、オープン AP と WPA2-PSK の AP。
リンクが通ることは動くことの証明になりません（`BUILDING.md`）。

## 作り方

```bash
python scripts/build_prebuilt_stages.py --chip esp32s3 --profiles stock-runtime
python scripts/install_platform.py --prebuilt-stage-root build/prebuilt
```

ステージの生成には、他の構成で要るもの（CMake・Ninja）に加えて **Python** が
要ります。リンカスクリプトを SDK の `sections.ld` から生成するためです
（`scripts/gen_stockrt_ld.py`、CMake の configure 時に実行）。リンクドライバは
**driver 5 以上**が要ります（manifest schema 3）。

スケッチ側でリンクに `-Wl,--wrap=...` を足したいときは、標準ボードと同じく
`compiler.c.elf.extra_flags` に書けば渡ります（stock-runtime の項目だけが
`--elf-extra-flags` でリンクドライバへ渡します）。

## 構成

### ステージに入っているもの

`fmp_app/stockrt/` の cfg と `ports/m5stack_xtensa/runtime/stockrt/` の 4 本。

| ファイル | 役割 | コンパイル |
| --- | --- | --- |
| `stockrt_fmp_glue.c` | FMP3 のサービスコールを包む層（ロック、待ち、タスク生成）と `esp_ipc_*`・`esp_crosscore_*` | FMP3 のフラグ |
| `stockrt_intr.c` | ESP-IDF の割込みアロケータ（`esp_intr_alloc` 一式）と `xt_set_interrupt_handler` | FMP3 のフラグ |
| `stockrt_freertos.c` | FreeRTOS API（タスク、キュー、セマフォ、ミューテックス、イベントグループ、タスク通知、ringbuf 用のイベントリスト …） | **標準の Arduino / ESP-IDF のフラグ**（本物の FreeRTOS ヘッダの型で作るため） |
| `stockrt_startup.c` | ESP-IDF の起動（`cpu_start.c`／`startup.c`）と Arduino の `main.cpp` がやることを、FMP3 の Arduino タスクから行う | 標準のフラグ |

`stockrt_freertos.c` と `stockrt_fmp_glue.c` は、リンカスクリプトで **IRAM に
置きます**。`spi_flash` がフラッシュキャッシュを止めたまま呼ぶためです。

### 起動の順序

FMP3 が両コアを起こし、PRC1（コア 0）の Arduino タスク（`toppers_arduino_task`）
から次の順に進みます。

1. USB-Serial-JTAG のコンソール割込み線（17）を FMP3 のシリアルドライバから
   外す。以後は `HWCDC`（`Serial`）がこの周辺を持つ
2. `.rtc.bss` を消し、`esp_mmu_map_init()`
3. ESP-IDF の `esp_perip_clk_init()` のうち Wi-Fi／BT のクロックの部分
   （`WIFI_CLK_EN`、低電力クロックの選択、RNG）。周辺クロックを止める残りの
   部分は、FMP3 が使っている周辺まで止めるのでやらない
4. リンカスクリプトが残した `ESP_SYSTEM_INIT_FN` のうち CORE と SECONDARY を
   優先度順に実行（ヒープ、esp_timer、newlib、PSRAM、フラッシュ、VFS コンソール、
   USB-Serial-JTAG の接続監視）
5. 10 ms 周期の esp_timer で FreeRTOS の tick hook を回し始める（FreeRTOS の
   tick が無いので。`Serial` の `operator bool` が依存する接続監視がこれで動く）
6. C++ のコンストラクタ
7. `initArduino()`（PSRAM をヒープへ、NVS、`init`／`initVariant`）
8. `mig_tsk()` でコア 1（`CONFIG_ARDUINO_RUNNING_CORE`）へ移る。標準の `loopTask`
   と同じコアで、Wi-Fi・esp_timer・割込みのあるコア 0 から離すため
9. `setup()` を 1 回、`loop()` を繰り返し

### リンク

リンクドライバ（`scripts/fmp3_link.py`）は manifest schema 3 の
`linkMode: "stock-runtime"` で次のように振る舞います（詳細はドライバの
docstring）。

- スケッチのオブジェクトと、**ライブラリのオブジェクト全部**を強制リンク
  （標準のレシピの `{object_files}` と同じ）。ボード同梱の ToppersFMP3 ライブラリ
  だけは従来どおり必要時だけ取り込むアーカイブに入れる
- `core.a` と SDK の `ld_libs`（`-lfreertos` を除く）を 1 つのグループでリンク
- リンク後に map の "Archive member included" を読み、
  **`libfreertos.a` などの置き換え済みメンバーが 1 つでも取り込まれていたら失敗**
  させる。リンクは常に `--allow-multiple-definition` 付きなので、取り込まれても
  リンクは通り、実行時に 2 つのカーネルサービスが並んで壊れるため

### メモリ配置

標準の ESP-IDF は IROM と DROM を同じ MMU の別ページに置きます。FMP3 の
フラッシュ XIP 起動（`boot/flash_cache_init.c`）は既定で IROM 16 エントリ
（1 MB）ですが、stock-runtime はコードが大きいので **IROM 48 エントリ（3 MB）、
DROM はエントリ 48（`0x3C300000`）から**にしています
（`TOPPERS_XIP_IROM_ENTRIES=48U`、このステージの `flash_cache_init.o` だけ）。

内部 RAM は標準の ESP-IDF と同じ置き方です。IRAM は `0x40374000` から始め、
DRAM は IRAM の実際の終わりの直後から始めます（生成リンカスクリプトの
`.dram_dummy`）。先頭の 16 KB は、命令キャッシュを標準と同じ 16 KB に設定して
空けています（`TOPPERS_XIP_CACHE_STOCK`。データキャッシュの行の長さも標準と
同じ 32 バイトにします）。ほかのプロファイルの命令キャッシュは
32 KB で、この 16 KB をキャッシュが使っています。

## 制限

- **CPU は標準ボードと同じ 240 MHz です**（`CMakeLists.txt` の
  `STOCKRT_KERNEL_DEFS`。他の構成は 160 MHz のまま）。VGA の JPEG 変換は
  約 310 ms で、標準ボードと同じです。アイドル中は標準ボードと同じく `waiti` でコアを止めます
  （`TOPPERS_IDLE_WAITI`。他の構成は回り続けます）。ただし CPU クロックは
  止めないので（カーネルの時計が CCOUNT のため）、消費電力は標準ボードより
  大きいはずです（未測定）
- **`setup()`／`loop()` はコア 1、割込みはすべてコア 0 です。** 標準の Arduino と
  同じく `loop()` はコア 1（PRC2）で回りますが、割込みは確保したコアによらず
  コア 0（PRC1）で受けます。割込みハンドラと呼び出し側が同じコアにあることを
  前提にしたコードは、標準ボードで動いてもここでは競合します。`noInterrupts()` は
  呼んだコアの割込みしか止めないので、コア 1 の `loop()` から自分の割込み
  ハンドラを止める用途には使えません（`portENTER_CRITICAL` は使えます）。
  標準の `HWCDC`（`Serial`）もこの前提を持ち、`begin()` の後の
  `setTxBufferSize()`／`setRxBufferSize()` がハンドラの使用中のバッファを
  解放します。この 2 つはリンカの `--wrap` で包み、差し替えの間は USB の割込みを
  止めています（`stockrt_startup.c`）
- **コアを指定しないタスクはコア 0 に固定します。** FreeRTOS は空いたコアで
  動かしますが、FMP3 のタスクは起動したコアから動きません。コア 1 には `loop()` と、
  スケッチがそこへ固定したタスク（アバターの描画など）があるので、コア 0 に
  寄せています
- **同じ優先度のタスクは 1 ms ごとに交代します**（FreeRTOS のタイムスライスと
  同じ）。FMP3 には無い機能なので、コアごとの周期ハンドラ（`stockrt_app.cfg` の
  `STOCKRT_SLICE1`／`STOCKRT_SLICE2`、`stockrt_time_slice()`）が `rot_rdq` で
  実行中のタスクの優先度の待ち行列を回します。FreeRTOS の優先度 14 以上は FMP3 の
  優先度 2 にまとめているため、この範囲だけは交代しません（FreeRTOS なら優先度の
  違うタスクどうしを交代させてしまうため）
- **内部ヒープが標準ボードより少ない。** スタックチャン本体での
  Stackchan_dance_Arduino（カメラ、Wi-Fi、TLS を使用。2026-12-25）で、起動直後
  213 KB（標準ボードは 250 KB）、定常時 79 KB（同 108 KB）、最小 18 KB（同 50 KB）。
  差のうち 30 KB は FMP3 のカーネル領域（スタックと、動的タスク 24 個分の TCB など）
- **割込みアロケータの線は 8 本で、足りなくなると共有します**。レベル 1 の線
  4・5・8・9・12・18 と、レベル 3 の線 23・27（`_kernel_l3int_entry` 経由。
  レベル 2 には入口が無いので使わない）。空いた線がある間は 1 つの確保が 1 本を
  占め、レベルを指定しない要求（ESP-IDF の既定のレベル 1〜3）はレベル 1 の線から
  先に取ります。尽きたら、求められたレベルの線のうちハンドラが一番少ないものに
  相乗りします（`ESP_INTR_FLAG_SHARED` の有無によらない。1 本に 8 個、全体で
  32 個まで）。ISR は割込みマトリクスの要因レジスタを見て、要因の立っている
  ハンドラだけを呼びます。相乗りした相手の処理の分だけ、割込みの遅れは増えます。
  スタックチャン本体での Stackchan_dance_Arduino は同時に 11 ソースを使います。
  `esp_intr_enable()`／`esp_intr_disable()` は線ではなく要因の配線を切り替えます。
  線の許可（INTENABLE）はコアごとで、コア 1 のタスクからは変えられないためです。
  線 13 は FMP3 のプロセッサ間割込み、線 17 は上記のコンソールなので使いません。
  線 0〜3 は `xt_set_interrupt_handler()` で線を自分で選ぶコード（Wi-Fi の OS
  アダプタ）用です
- **FreeRTOS API は互換層です。** ミューテックスは優先度継承をせず、待ちタスクは
  到着順に起こします。FreeRTOS の優先度は `prio >= 14 ? 2 : 16 - prio` で FMP3 の
  優先度へ写します（FMP3 の優先度 1 は `esp_ipc` のタスク用）。動的に作れる
  FMP3 タスクは 24 まで（`AID_TSK(24)`。`esp_ipc` のタスク 2 個を含む）。1 個ごとに
  内部 RAM を 464 バイト使います。Stackchan_dance_Arduino（カメラ、Wi-Fi、HTTPS、
  SD、サーボ）の実測の最大は 15 です。超えると `xTaskCreate` が失敗を返し、
  `frt: acre_tsk failed` を出します
- **起動していない ESP-IDF の部品:** `esp_ipc_isr`、タスク WDT、brownout 検出、
  コアダンプ、eFuse／セキュリティの初期化
- **ESP32-S3 だけです。** リンカスクリプトを S3 の SDK から生成しているためです。
  M5StickS3・M5AtomS3 Lite は実機で動かすまでメニューに出しません
  （`install_platform.BOARD_SKIP_ENTRIES`）

## 変更するときに

- `stockrt_freertos.c` と `stockrt_fmp_glue.c` を IRAM から外すと、フラッシュ
  書込み中（NVS、SPIFFS など）に**黙って**落ちます
- 割込み復帰で LCOUNT の値を検査して書き換えると、割込みが重なったときに ROM の
  `strlen()` が**黙って**短い長さを返します（SD の一覧が途中で切れる、存在する
  ファイルが開けない、などになる。以前のガードがこれを起こしていたので、全構成から
  外しました。`core_support.S`）
- `TOPPERS_IDLE_WAITI` を外すと、アイドル中もコアが回り続け、Wi-Fi の動作中に
  サーボの UART の受信データが化けます（スタックチャン本体の実測で、読み出しの
  約 1%。`waiti` では約 0.2%、標準ボードは約 0.1%）。ソフトウェアの
  エラーにはならず、サーボの応答切れとして見えます
- 線 13 を割込みアロケータに渡すと、FMP3 のプロセッサ間割込みと衝突します
- 割込みアロケータの線の `CFG_INT` から `TA_ENAINT` を外すと、その線の割込みは
  **黙って**届かなくなります（アロケータは `ena_int` を呼びません）
- 新しい ESP-IDF の版で `sections.ld` の形が変わると、`gen_stockrt_ld.py` は
  置き換え対象の行を見つけられずに止まります（黙って違う配置にはしません）

いずれも `BUILDING.md` の「変更するときに守ること」に同じ項目があります。
