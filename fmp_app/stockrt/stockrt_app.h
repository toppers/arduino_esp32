#ifndef TOPPERS_STOCKRT_APP_H
#define TOPPERS_STOCKRT_APP_H

/*
 *  The Arduino task runs at the FMP3 priority the FreeRTOS compatibility
 *  layer gives FreeRTOS priority 1 (stockrt_freertos.c, frt_fmp_pri:
 *  16 - prio), which is the priority of the stock loopTask. 8192 bytes is
 *  the stock loopTask stack (ARDUINO_LOOP_STACK_SIZE).
 */
#define ARDUINO_TASK_PRIORITY	15
#define ARDUINO_TASK_STACK_SIZE	8192

#if !defined(TOPPERS_MACRO_ONLY)
#include <kernel.h>

extern void toppers_arduino_task(EXINF exinf);
extern void stockrt_intr_init(void);
extern void stockrt_intr_isr(EXINF exinf);
extern void stockrt_init_hook(EXINF exinf);
extern void stockrt_time_slice(EXINF exinf);
#endif

#endif  /* TOPPERS_STOCKRT_APP_H */
