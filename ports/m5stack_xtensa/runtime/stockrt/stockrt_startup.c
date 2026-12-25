/*
 *  TOPPERS/FMP3 ESP32-S3 port - stock-runtime: ESP-IDF startup and Arduino
 *  main task on FMP3
 *
 *  Copyright (C) 2026 by Embedded and Real-Time Systems Laboratory
 *              Graduate School of Information Science, Nagoya Univ., JAPAN
 *
 *  上記著作権者は，本ソフトウェアをTOPPERSライセンス（条件は他のソー
 *  スファイルの先頭コメントを参照）の下で利用することを許諾する．本ソ
 *  フトウェアは無保証で提供される．
 */

/*
 *  What the ESP-IDF startup (cpu_start.c / startup.c) and the Arduino core's
 *  main.cpp would have done, run from the FMP3 Arduino task. Compiled with
 *  the stock Arduino / ESP-IDF flags.
 *
 *  Order, as in the stock startup:
 *    1. take the USB-Serial-JTAG console line away from the FMP3 serial
 *       driver (HWCDC owns the peripheral from here on);
 *    2. esp_mmu_map_init, the Wi-Fi / BT clocks of esp_perip_clk_init, then
 *       the ESP_SYSTEM_INIT_FN entries of the CORE and
 *       SECONDARY stages that the linker script keeps, in priority order
 *       (heap, esp_timer, newlib, PSRAM, flash, the VFS console, the
 *       USB-Serial-JTAG connection monitor);
 *    3. C++ constructors;
 *    4. initArduino (app_main: PSRAM to the heap, NVS, init/initVariant);
 *    5. move to core 1 (CONFIG_ARDUINO_RUNNING_CORE), where the stock core
 *       runs its loopTask, away from Wi-Fi, esp_timer and the interrupts,
 *       which stay on core 0;
 *    6. setup() once, loop() forever.
 */
#include <string.h>
#include "esp_err.h"
#include "esp_private/startup_internal.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_private/periph_ctrl.h"
#include "soc/periph_defs.h"
#include "soc/interrupts.h"
#include "soc/soc.h"
#include "soc/syscon_reg.h"
#include "soc/system_reg.h"
#include "stockrt_fmp_glue.h"

extern void setup(void) __asm__("_Z5setupv");
extern void loop(void) __asm__("_Z4loopv");
extern void initArduino(void);
extern void esp_mmu_map_init(void);
extern void frt_fix_reent(void);
extern void esp_vApplicationTickHook(void);

/*
 *  The linker script keeps only the ESP_SYSTEM_INIT_FN entries this runtime
 *  runs (scripts/gen_stockrt_ld.py), in priority order.
 */
extern const esp_system_init_fn_t _esp_system_init_fn_array_start;
extern const esp_system_init_fn_t _esp_system_init_fn_array_end;

/*  C++ constructors: this toolchain emits .ctors, some objects .init_array. */
typedef void (*ctor_t)(void);
extern ctor_t __init_array_start[], __init_array_end[];
extern ctor_t __ctors_start[], __ctors_end[];

extern uint32_t _rtc_bss_start, _rtc_bss_end;

/*
 *  No FreeRTOS tick here: the IDF tick hooks (esp_register_freertos_tick_hook
 *  users, notably the USB-Serial-JTAG connection monitor that HWCDC's
 *  operator bool depends on) are driven from a periodic esp_timer instead.
 *  The esp_timer task runs on core 0, where the init stages registered the
 *  hooks. 10 ms: the monitor needs at least 1 ms (one SOF) between calls.
 */
#define STOCKRT_TICK_HOOK_PERIOD_US	10000U

static void
stockrt_tick_hook(void *arg)
{
	(void) arg;
	esp_vApplicationTickHook();
}

static void
stockrt_start_tick_hook(void)
{
	const esp_timer_create_args_t	args = {
		.callback = stockrt_tick_hook,
		.name = "stockrt_tick"
	};
	esp_timer_handle_t				h;

	if ((esp_timer_create(&args, &h) != ESP_OK)
			|| (esp_timer_start_periodic(h, STOCKRT_TICK_HOOK_PERIOD_US) != ESP_OK)) {
		fg_log_error("stockrt: tick hook timer could not be started", 0, 0);
	}
}

/*
 *  The Wi-Fi / BT part of the IDF's esp_perip_clk_init(), which cpu_start
 *  calls and this runtime does not. Without it WIFI_CLK_EN keeps its reset
 *  value, SYSTEM_BT_BASEBAND_EN (bit 11) is missing, and esp_phy_enable()
 *  asserts on PHY_INIT_MODEM_CLOCK_REQUIRED_BITS when Wi-Fi starts.
 *
 *  The rest of esp_perip_clk_init() gates off the clocks of peripherals it
 *  thinks unused (PERIP_CLK_EN0/1); that is left out, since FMP3 is already
 *  running on some of them.
 */
static void
stockrt_modem_clk_init(void)
{
	CLEAR_PERI_REG_MASK(SYSTEM_WIFI_CLK_EN_REG, SYSTEM_WIFI_CLK_I2C_CLK_EN
						| SYSTEM_WIFI_CLK_UNUSED_BIT12 | SYSTEM_WIFI_CLK_SDIO_HOST_EN);
	SET_PERI_REG_MASK(SYSTEM_WIFI_CLK_EN_REG, SYSTEM_WIFI_CLK_EN);

	/*  Wi-Fi light-sleep clock: the RTC slow clock. */
	REG_SET_FIELD(SYSTEM_BT_LPCK_DIV_INT_REG, SYSTEM_BT_LPCK_DIV_NUM, 0);
	CLEAR_PERI_REG_MASK(SYSTEM_BT_LPCK_DIV_FRAC_REG, SYSTEM_LPCLK_SEL_8M);
	SET_PERI_REG_MASK(SYSTEM_BT_LPCK_DIV_FRAC_REG, SYSTEM_LPCLK_SEL_RTC_SLOW);

	periph_module_enable(PERIPH_RNG_MODULE);
}

/*
 *  HWCDC (Serial) frees and replaces the ring buffer its ISR is using, with
 *  no lock. On the stock board the ISR is on the core of the caller and
 *  cannot run in between; here it is on core 0 and the caller usually on
 *  core 1, and setTxBufferSize() after begin() ended in an assert in the ISR.
 *  The link replaces the two calls by these (--wrap, CMakeLists.txt). The
 *  calls inside HWCDC.cpp are not replaced and need not be: begin() has no
 *  buffer to free, end() has freed the interrupt.
 */
extern size_t __real__ZN5HWCDC15setTxBufferSizeEj(void *cdc, size_t size);
extern size_t __real__ZN5HWCDC15setRxBufferSizeEj(void *cdc, size_t size);

size_t
__wrap__ZN5HWCDC15setTxBufferSizeEj(void *cdc, size_t size)
{
	size_t	result;

	stockrt_intr_hold_source(ETS_USB_SERIAL_JTAG_INTR_SOURCE, 1);
	result = __real__ZN5HWCDC15setTxBufferSizeEj(cdc, size);
	stockrt_intr_hold_source(ETS_USB_SERIAL_JTAG_INTR_SOURCE, 0);
	return(result);
}

size_t
__wrap__ZN5HWCDC15setRxBufferSizeEj(void *cdc, size_t size)
{
	size_t	result;

	stockrt_intr_hold_source(ETS_USB_SERIAL_JTAG_INTR_SOURCE, 1);
	result = __real__ZN5HWCDC15setRxBufferSizeEj(cdc, size);
	stockrt_intr_hold_source(ETS_USB_SERIAL_JTAG_INTR_SOURCE, 0);
	return(result);
}

static void
run_init_stage(int stage)
{
	const esp_system_init_fn_t	*p;
	esp_err_t					err;

	for (p = &_esp_system_init_fn_array_start; p < &_esp_system_init_fn_array_end; p++) {
		if ((p->stage != stage) || ((p->cores & 1U) == 0U)) {
			continue;
		}
		err = p->fn();
		if (err != ESP_OK) {
			fg_log_error("stockrt: init fn %x failed (%d)", (intptr_t) p->fn, (intptr_t) err);
		}
	}
}

static void
run_ctors(void)
{
	ctor_t	*f;

	for (f = __init_array_start; f < __init_array_end; f++) {
		(*f)();
	}
	/*  .ctors runs last-to-first. */
	for (f = __ctors_end; f > __ctors_start; ) {
		f--;
		if ((*f != (ctor_t) 0) && (*f != (ctor_t) -1)) {
			(*f)();
		}
	}
}

void
toppers_arduino_task(intptr_t exinf)
{
	(void) exinf;
	(void) fg_console_handover();
	memset(&_rtc_bss_start, 0, (size_t)((char *) &_rtc_bss_end - (char *) &_rtc_bss_start));
	/*  cpu_start does this before the init stages; PSRAM mapping needs it. */
	esp_mmu_map_init();
	stockrt_modem_clk_init();
	run_init_stage(ESP_SYSTEM_INIT_STAGE_CORE);
	run_init_stage(ESP_SYSTEM_INIT_STAGE_SECONDARY);
	frt_fix_reent();		/* stdio exists only after the init stages */
	stockrt_start_tick_hook();
	run_ctors();
	initArduino();
	if (!fg_move_self(CONFIG_ARDUINO_RUNNING_CORE)) {
		fg_log_error("stockrt: could not move to core %d", CONFIG_ARDUINO_RUNNING_CORE, 0);
	}
	fg_log_debug("stockrt: setup on core %d, internal heap free %d",
				 fg_core(), (intptr_t) heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
	setup();
	for (;;) {
		loop();
	}
}
