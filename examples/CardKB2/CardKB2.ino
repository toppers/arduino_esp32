/*
 * Unit CardKB2 (SKU:U215) read over the external I2C bus (Grove Port A).
 *
 * The unit is an I2C slave at 0x5F. Reading a key is a plain one-byte read
 * transaction with no register number; 0x00 means "no key". What comes back is
 * ASCII, already resolved for Fn and Sym, so a sketch does not track modifier
 * state. Register 0xF1 holds the firmware version, and that one is a register
 * read - the two are different transactions.
 *
 * The official M5Unit-KEYBOARD library is not used here. It reaches I2C through
 * M5UnitUnified and M5HAL, whose Arduino backing includes <Wire.h>, and this
 * runtime links no TwoWire. M5Unified's own I2C_Class is what the runtime
 * implements, and for a keyboard the whole protocol is the few lines below.
 *
 * The unit must be in I2C mode. It also speaks UART, BLE HID and ESP-NOW, and
 * the mode is switched on the keyboard itself with Fn+Sym+1 followed by the RST
 * button. Measured on a CoreS3: the mode survives a power cycle, so this is a
 * one-time setup rather than something the sketch can arrange.
 */
#include <ToppersFMP3_M5Unified.h>

// M5Unified is linked into the m5-unified runtimes alone, so any other
// Tools > FMP3 Runtime option used to fail at the linker on M5 symbols rather
// than telling anyone which menu item was wrong.
#if defined(TOPPERS_FMP3_RUNTIME_SELECTED) \
    && !defined(TOPPERS_FMP3_RUNTIME_M5_UNIFIED) \
    && !defined(TOPPERS_FMP3_RUNTIME_ALL_IN_ONE)
#error "CardKB2 needs the M5Unified runtime. Select Tools > FMP3 Runtime > M5Unified + Dual Core. M5Unified is linked into that runtime only, so any other option leaves this sketch without it."
#endif

extern "C" int64_t esp_shim_time_us(void);
extern "C" void target_fput_log(char character);

namespace {

constexpr uint8_t kAddress = 0x5F;      // CardKB2 I2C address
constexpr uint8_t kRegFirmware = 0xF1;  // firmware version register
constexpr uint32_t kFreqHz = 100000;

bool s_present;
uint8_t s_last;
int32_t s_column;

void logText(const char *text)
{
    while (*text != '\0') {
        target_fput_log(*text++);
    }
}

void logHex2(uint8_t value)
{
    const char *digits = "0123456789abcdef";
    target_fput_log(digits[(value >> 4) & 0x0F]);
    target_fput_log(digits[value & 0x0F]);
}

void waitUs(int64_t microseconds)
{
    const int64_t until = esp_shim_time_us() + microseconds;
    while (esp_shim_time_us() < until) {
    }
}

//  A key is a bare read transaction: no register number, one byte, NACK on the
//  last byte. I2C_Class has no helper for that shape, so it is start/read/stop.
bool readKey(uint8_t *out)
{
    const bool started = M5.Ex_I2C.start(kAddress, true, kFreqHz);
    const bool got = started && M5.Ex_I2C.read(out, 1, true);
    M5.Ex_I2C.stop();
    return got;
}

//  The same test the vendor driver uses: anything outside these ranges is not
//  a key. It filters the 0x01 the vendor driver records seeing on an AtomS3.
bool isKey(uint8_t value)
{
    return !(value < 0x08 || (value > 0x0D && value < 0x1B)
             || (value > 0x1B && value < 0x20) || value > 0x7E);
}

void announce(void)
{
    uint8_t firmware = 0;
    const bool read_ok =
        M5.Ex_I2C.readRegister(kAddress, kRegFirmware, &firmware, 1, kFreqHz);

    logText("[CardKB2] found at 0x5f, firmware ");
    if (read_ok) {
        logHex2(firmware);
    }
    else {
        logText("unreadable");
    }
    logText("\n");

    M5.Display.setTextSize(2);
    M5.Display.setCursor(8, 8);
    M5.Display.print("CardKB2 ready");
    M5.Display.setCursor(8, 34);
}

}  // namespace

void setup()
{
    //  toppers_m5_begin() rather than M5.begin(): this port implements no GDMA,
    //  and the adapter is what clears the panel's DMA channel.
    if (toppers_m5_begin() <= 0) {
        logText("[CardKB2] M5.begin failed\n");
        return;
    }

    M5.Display.fillScreen(TFT_BLACK);
    M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);

    //  Port A is where the unit goes. M5.begin resolved the pins from the
    //  board's pin map; printing them makes a wiring mistake visible as a pin
    //  number rather than as silence.
    logText("[CardKB2] external I2C on SDA/SCL ");
    logHex2((uint8_t)M5.Ex_I2C.getSDA());
    logText("/");
    logHex2((uint8_t)M5.Ex_I2C.getSCL());
    logText("\n");
    M5.Ex_I2C.begin();
}

void loop()
{
    //  Look for the unit until it answers. The CardKB2 is an ESP32-C61 and
    //  takes its own time to boot, so a single scan in setup() would miss it
    //  whenever both are powered at once - and a miss looks exactly like an
    //  absent unit.
    if (!s_present) {
        if (M5.Ex_I2C.scanID(kAddress, kFreqHz)) {
            s_present = true;
            announce();
        }
        else {
            logText("[CardKB2] waiting for 0x5f on Port A\n");
        }
        waitUs(1000000);
        return;
    }

    uint8_t key = 0;
    if (readKey(&key) && key != 0U && key != s_last && isKey(key)) {
        logText("[CardKB2] key ");
        logHex2(key);
        if (key >= 0x20 && key < 0x7F) {
            logText(" '");
            target_fput_log((char)key);
            logText("'");
        }
        logText("\n");

        if (key >= 0x20 && key < 0x7F) {
            if (s_column >= 16) {
                s_column = 0;
                M5.Display.fillRect(0, 34, M5.Display.width(), 24, TFT_BLACK);
                M5.Display.setCursor(8, 34);
            }
            M5.Display.print((char)key);
            ++s_column;
        }
    }
    s_last = key;

    waitUs(50000);
}
