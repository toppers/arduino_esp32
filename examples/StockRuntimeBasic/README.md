# StockRuntimeBasic（試作・`Stock libraries on FMP3 (experimental)` 専用）

M5Stack コアと ESP-IDF の**標準のライブラリをそのまま** FMP3 の上で使う
例題です。`Tools > FMP3 Runtime > Stock libraries on FMP3 (experimental)` を
選んでください。他の構成を選ぶとコンパイル時に `#error` で止まります。

**このメニュー項目は既定のパッケージには出ません。** stock-runtime は試作で、
配布物のステージ集合に入っていないためです。ステージを作る手順は
[`BUILDING.md`](../../BUILDING.md) の `--profiles stock-runtime`、構成と制限は
[`docs/stock-runtime.md`](../../docs/stock-runtime.md)。今のところ M5CoreS3
だけに出ます。

## 何をするか

- コア 1 に FreeRTOS のタスク（`xTaskCreatePinnedToCore`）を作り、1 秒ごとに
  数を数えてキュー（`xQueueSend`）へ送ります
- `loop()`（コア 0）がキューから受け取り、画面（M5Unified）とシリアル
  （`Serial`、USB-Serial-JTAG）へ出します

```
[stockrt] setup on core 0
[stockrt] count=1 task_core=1 loop_core=0 heap=...
[stockrt] count=2 task_core=1 loop_core=0 heap=...
```

`task_core=1` が、互換層の `xTaskCreatePinnedToCore` が FMP3 のコア 1
（PRC2）にタスクを置いたことを示します。

ToppersFMP3 のヘッダは 1 つも使いません。同じスケッチを標準の M5Stack ボード
（FreeRTOS 上）でビルドしても、そのまま動きます（`#error` の判定は FMP3 の
ボードでだけ働きます）。

## 必要なライブラリ

ライブラリマネージャから **M5Unified** と **M5GFX** を入れてください。
ボード同梱の `ToppersFMP3_M5Unified.h` ではなく、標準の `M5Unified.h` を
使います。
