/*
 *  FMP3 application of the stock-runtime profile (EXPERIMENTAL)
 *
 *  The work is done by setup() / loop() compiled by Arduino, against the
 *  stock M5Stack core and ESP-IDF, and by the runtime in
 *  ports/m5stack_xtensa/runtime/stockrt. This translation unit only fixes
 *  the application name, sets the syslog mask and clears stale interrupt
 *  routes before the kernel starts dispatching.
 */
#include <kernel.h>
#include <t_syslog.h>
#include "syssvc/syslog.h"
#include "stockrt_app.h"

const char toppers_stockrt_application[] = "Arduino stock runtime";

/*
 *  No log task here: the stock HWCDC owns USB-Serial-JTAG. syslog writes
 *  straight to the polled low-level output, so keep it to warnings and
 *  errors (the runtime logs its progress at LOG_DEBUG).
 */
void
stockrt_init_hook(EXINF exinf)
{
	(void) exinf;
	(void) syslog_msk_log(LOG_UPTO(LOG_WARNING), LOG_UPTO(LOG_WARNING));
	stockrt_intr_init();
}
