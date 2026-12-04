/*
 *  StockRuntimeBasic - 標準のライブラリをそのまま FMP3 の上で使う（試作）
 *
 *  Tools > FMP3 Runtime > Stock libraries on FMP3 (experimental) を選んで
 *  ビルドする。この構成では M5Stack コアと ESP-IDF のライブラリ（Serial,
 *  M5Unified, Wi-Fi, SD, ...）を標準の M5Stack ボードと同じものとして
 *  リンクし、FreeRTOS だけを FMP3 の上の互換層に置き換える。既定の
 *  パッケージには入っていない（BUILDING.md の --profiles stock-runtime で
 *  ステージを作った場合にだけメニューに出る）。
 *
 *  やること:
 *    - コア 1 に FreeRTOS のタスクを 1 つ作り、1 秒ごとに数を数えて
 *      キューへ送る
 *    - loop()（コア 0）がキューから受け取り、画面とシリアルへ出す
 *
 *  ToppersFMP3 のヘッダは 1 つも使わない。標準の M5Stack ボード
 *  （FreeRTOS 上）でも同じスケッチがそのまま動く。
 */

#if defined(TOPPERS_FMP3_RUNTIME_SELECTED) \
    && !defined(TOPPERS_FMP3_RUNTIME_STOCK_RUNTIME)
#error "StockRuntimeBasic needs the stock-runtime. Select Tools > FMP3 Runtime > Stock libraries on FMP3 (experimental). The other runtimes do not link the M5Stack core's own Serial, M5Unified or FreeRTOS API."
#endif

#include <M5Unified.h>

namespace {

struct Tick {
    uint32_t count;
    int core;
};

QueueHandle_t ticks;

//  Runs on core 1: counts once a second and hands the count to loop().
void counterTask(void *arg)
{
    (void) arg;
    Tick tick = {0, 0};
    for (;;) {
        tick.count++;
        tick.core = xPortGetCoreID();
        xQueueSend(ticks, &tick, portMAX_DELAY);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

}  // namespace

void setup()
{
    M5.begin();
    Serial.begin(115200);

    M5.Display.setTextSize(2);
    M5.Display.println("StockRuntimeBasic");

    ticks = xQueueCreate(4, sizeof(Tick));
    if (ticks == nullptr
            || xTaskCreatePinnedToCore(counterTask, "counter", 4096, nullptr,
                                       1, nullptr, 1) != pdPASS) {
        Serial.println("[stockrt] task or queue could not be created");
        M5.Display.println("create failed");
        return;
    }
    Serial.printf("[stockrt] setup on core %d\n", xPortGetCoreID());
}

void loop()
{
    Tick tick;
    if (ticks != nullptr
            && xQueueReceive(ticks, &tick, pdMS_TO_TICKS(100)) == pdTRUE) {
        Serial.printf("[stockrt] count=%lu task_core=%d loop_core=%d "
                      "heap=%lu\n",
                      (unsigned long) tick.count, tick.core, xPortGetCoreID(),
                      (unsigned long) ESP.getFreeHeap());
        M5.Display.fillRect(0, 40, M5.Display.width(), 40, TFT_BLACK);
        M5.Display.setCursor(0, 40);
        M5.Display.printf("count %lu (core %d)\n",
                          (unsigned long) tick.count, tick.core);
    }
    M5.update();
}
