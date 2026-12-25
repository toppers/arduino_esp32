/*
 *  TOPPERS/FMP3 ESP32-S3 port - stock-runtime: FMP3 side of the FreeRTOS compatibility layer
 *
 *  Copyright (C) 2026 by Embedded and Real-Time Systems Laboratory
 *              Graduate School of Information Science, Nagoya Univ., JAPAN
 *
 *  上記著作権者は，本ソフトウェアをTOPPERSライセンス（条件は他のソー
 *  スファイルの先頭コメントを参照）の下で利用することを許諾する．本ソ
 *  フトウェアは無保証で提供される．
 */

/*
 *  The FMP3 services the FreeRTOS compatibility layer (stockrt_freertos.c)
 *  needs, plus the parts of ESP-IDF's esp_ipc and crosscore_int that FMP3
 *  provides itself. Compiled with the FMP3 stage flags; the whole object is
 *  placed in IRAM by the stock-runtime linker script, because spi_flash
 *  reaches the lock and the IPC with the flash cache disabled.
 *
 *  The lock and the deferred wakeups follow m5/shim/m5_freertos_abi.c: one
 *  FMP3 spinlock (STOCKRT_SPN) behind every portMUX, nested per core, and
 *  wup_tsk issued only after the outermost unlock, because FMP3 service
 *  calls other than the spinlock ones fail with E_CTX while the CPU is
 *  locked.
 */
#include <kernel.h>
#include <t_syslog.h>
#include "kernel_cfg.h"
#include "stockrt_fmp_glue.h"
#include <stdbool.h>


#define FG_NCORE	2
#define FG_PENDING	16

static uint_t	fg_nest[FG_NCORE];
static ID		fg_pending[FG_NCORE][FG_PENDING];
static uint_t	fg_npending[FG_NCORE];

volatile uint32_t	fg_lock_failures;
volatile uint32_t	fg_pending_overflow;

int
fg_core(void)
{
	uint32_t	prid;

	Asm("rsr %0, prid" : "=r"(prid));
	return((int)((prid >> 13) & 1U));
}

int
fg_in_isr(void)
{
	return(sns_ctx() ? 1 : 0);
}

int
fg_self_id(void)
{
	ID	tskid;

	if (sns_ctx() || (get_tid(&tskid) != E_OK)) {
		return(0);
	}
	return((int) tskid);
}

int
fg_lock(void)
{
	int	core = fg_core();

	if (fg_nest[core] == 0U) {
		if (loc_spn(STOCKRT_SPN) != E_OK) {
			fg_lock_failures++;
			return(0);
		}
	}
	fg_nest[core]++;
	return(1);
}

int
fg_try_lock(uint32_t cycles)
{
	int			core = fg_core();
	uint32_t	start, now;
	ER			ercd;

	if (fg_nest[core] == 0U) {
		Asm("rsr %0, ccount" : "=r"(start));
		for (;;) {
			ercd = try_spn(STOCKRT_SPN);
			if (ercd == E_OK) {
				break;
			}
			if (ercd != E_OBJ) {
				fg_lock_failures++;
				return(0);
			}
			Asm("rsr %0, ccount" : "=r"(now));
			if ((uint32_t)(now - start) >= cycles) {
				return(0);
			}
		}
	}
	fg_nest[core]++;
	return(1);
}

void
fg_unlock(void)
{
	int		core = fg_core();
	ID		wake[FG_PENDING];
	uint_t	n, i;

	if (fg_nest[core] == 0U) {
		return;
	}
	if (--fg_nest[core] != 0U) {
		return;
	}
	n = fg_npending[core];
	for (i = 0U; i < n; i++) {
		wake[i] = fg_pending[core][i];
	}
	fg_npending[core] = 0U;
	(void) unl_spn(STOCKRT_SPN);
	for (i = 0U; i < n; i++) {
		(void) wup_tsk(wake[i]);
	}
}

void
fg_wake(int tskid)
{
	int	core = fg_core();

	if (tskid <= 0) {
		return;
	}
	if (fg_nest[core] == 0U) {
		(void) wup_tsk((ID) tskid);
		return;
	}
	if (fg_npending[core] < (uint_t) FG_PENDING) {
		fg_pending[core][fg_npending[core]++] = (ID) tskid;
	}
	else {
		fg_pending_overflow++;
	}
}

/*
 *  SYSTIMER unit 0, read directly: the counter esp_timer uses (16 ticks per
 *  microsecond on the S3), readable before esp_timer_init (esp_timer_get_time
 *  goes through a hal context that init fills in). NOT continuous across that
 *  init: on the CoreS3 the count restarts there (3.7 s before, about 1.5 s at
 *  the first loop), so a timeout spanning esp_timer_init would be wrong. No service call, so it is callable with the CPU
 *  locked, which xTaskCheckForTimeOut needs inside ringbuf's critical
 *  sections. FMP3 tslp_tsk uses its own CCOUNT-based time; both are
 *  microseconds, so a relative wait computed from one is valid for the other.
 */
#define FG_SYSTIMER_UNIT0_OP	(*(volatile uint32_t *) 0x60023004U)
#define FG_SYSTIMER_UNIT0_HI	(*(volatile uint32_t *) 0x60023040U)
#define FG_SYSTIMER_UNIT0_LO	(*(volatile uint32_t *) 0x60023044U)
#define FG_SYSTIMER_UPDATE		(1U << 30)
#define FG_SYSTIMER_VALID		(1U << 29)

uint64_t
fg_now_us(void)
{
	uint32_t	hi, lo, hi2;

	FG_SYSTIMER_UNIT0_OP = FG_SYSTIMER_UPDATE;
	while ((FG_SYSTIMER_UNIT0_OP & FG_SYSTIMER_VALID) == 0U) {
	}
	hi = FG_SYSTIMER_UNIT0_HI;
	lo = FG_SYSTIMER_UNIT0_LO;
	/*  Same retry the hal does if the snapshot moved under the reads. */
	while ((hi2 = FG_SYSTIMER_UNIT0_HI) != hi) {
		hi = hi2;
		lo = FG_SYSTIMER_UNIT0_LO;
	}
	return(((((uint64_t) hi) << 32) | lo) / 16U);
}

int
fg_sleep_until(uint64_t deadline)
{
	uint64_t	now, remaining;
	ER			ercd;

	if (deadline == FG_FOREVER) {
		(void) slp_tsk();
		return(1);
	}
	now = fg_now_us();
	if (now >= deadline) {
		return(0);
	}
	remaining = deadline - now;
	if (remaining > (uint64_t) TMAX_RELTIM) {
		remaining = (uint64_t) TMAX_RELTIM;
	}
	ercd = tslp_tsk((RELTIM) remaining);
	if (ercd == E_TMOUT) {
		return(fg_now_us() < deadline);
	}
	return((ercd == E_OK) || (ercd == E_RLWAI));
}

void
fg_delay_us(uint32_t us)
{
	(void) dly_tsk((RELTIM) us);
}

void
fg_yield(void)
{
	if (!sns_ctx()) {
		(void) rot_rdq(TPRI_SELF);
	}
}

/*  The task this core was running when the interrupt came; 0 if idle. */
int
fg_running_id(void)
{
	ID	tskid;

	return((get_tid(&tskid) == E_OK) ? (int) tskid : 0);
}

/*  Move the head of this core's ready queue of one priority to its tail. */
void
fg_rotate(int fmp_pri)
{
	(void) rot_rdq((PRI) fmp_pri);
}

int
fg_task_create(void (*entry)(intptr_t), intptr_t exinf, int fmp_pri,
			   void *stack, size_t stack_size, int core)
{
	T_CTSK	ctsk;
	ER_ID	tskid;
	ER		ercd;

	ctsk.tskatr = TA_FPU;
	ctsk.exinf = (EXINF) exinf;
	ctsk.task = (TASK) entry;
	ctsk.itskpri = (PRI) fmp_pri;
	ctsk.stksz = stack_size;
	ctsk.stk = (STK_T *) stack;
	tskid = acre_tsk(&ctsk);
	if (tskid < 0) {
		syslog_1(LOG_ERROR, "frt: acre_tsk failed (%d)", (int) tskid);
		return((int) tskid);
	}
	ercd = mact_tsk((ID) tskid, (ID)(core + 1));
	if (ercd != E_OK) {
		syslog_2(LOG_ERROR, "frt: mact_tsk(%d) failed (%d)", (int) tskid, (int) ercd);
		(void) del_tsk((ID) tskid);
		return((int) ercd);
	}
	return((int) tskid);
}

/*
 *  Terminate and delete another task. ter_tsk refuses a task of the other
 *  processor (E_OBJ), so it runs there, in that core's ipc task: priority 1,
 *  hence the target is never the running task. A task that has already
 *  exited also gives E_OBJ; del_tsk tells the two apart, as it only takes a
 *  dormant task. On an error the task may still be running: the caller must
 *  not free its stack.
 */
static int	fg_ipc_call(uint32_t cpu, void (*func)(void *), void *arg, int wait_done);

static void
fg_terminate_here(void *arg)
{
	(void) ter_tsk((ID)(intptr_t) arg);
}

int
fg_task_terminate(int tskid)
{
	ER	ercd;

	(void) fg_ipc_call((uint32_t) fg_task_core(tskid), fg_terminate_here,
					   (void *)(intptr_t) tskid, 1);
	ercd = del_tsk((ID) tskid);
	if (ercd != E_OK) {
		syslog_2(LOG_ERROR, "frt: could not delete task %d (%d)", tskid, (int) ercd);
	}
	return((int) ercd);
}

int
fg_task_reap(int tskid)
{
	T_RTSK	rtsk;

	if (ref_tsk((ID) tskid, &rtsk) != E_OK) {
		return(0);
	}
	if (rtsk.tskstat != TTS_DMT) {
		return(0);
	}
	return(del_tsk((ID) tskid) == E_OK);
}

void
fg_task_exit(void)
{
	(void) ext_tsk();
	for (;;) {
	}
}

int
fg_task_core(int tskid)
{
	T_RTSK	rtsk;

	if (ref_tsk((ID)((tskid == 0) ? TSK_SELF : tskid), &rtsk) != E_OK) {
		return(0);
	}
	return((int) rtsk.prcid - 1);
}

int
fg_task_state(int tskid)
{
	T_RTSK	rtsk;

	if (ref_tsk((ID) tskid, &rtsk) != E_OK) {
		return(FG_TS_GONE);
	}
	switch (rtsk.tskstat) {
	case TTS_RUN:
		return(FG_TS_RUNNING);
	case TTS_RDY:
		return(FG_TS_READY);
	case TTS_SUS:
	case TTS_WAS:
		return(FG_TS_SUSPENDED);
	case TTS_DMT:
		return(FG_TS_GONE);
	default:
		return(FG_TS_BLOCKED);
	}
}

/*  Both work on a task of either core, unlike ter_tsk. */
int
fg_task_suspend(int tskid)
{
	return(sus_tsk((ID)((tskid == 0) ? TSK_SELF : tskid)) == E_OK);
}

int
fg_task_resume(int tskid)
{
	return(rsm_tsk((ID) tskid) == E_OK);
}

/*
 *  Move the calling task to a core. Only a task of a CLS_ALL_* class may
 *  move (ARDUINO_TASK), and not while it holds the lock.
 */
int
fg_move_self(int core)
{
	return(mig_tsk(TSK_SELF, (ID)(core + 1)) == E_OK);
}

int
fg_chg_pri(int tskid, int fmp_pri)
{
	return((int) chg_pri((ID) tskid, (PRI) fmp_pri));
}

int
fg_max_tskid(void)
{
	return(TNUM_TSKID);
}

void
fg_dis_dsp(void)
{
	(void) dis_dsp();
}

void
fg_ena_dsp(void)
{
	(void) ena_dsp();
}

/*
 *  Hand the USB-Serial-JTAG console interrupt over to HWCDC. sio_initialize
 *  routes the USJ source (96) to INT17 for the FMP3 serial driver, but no
 *  logtask opens the port here, so its sio_isr would call sio_irdy_snd with
 *  a NULL callback as soon as HWCDC enables the USJ interrupt bits. syslog's
 *  low-level output polls the FIFO and needs no interrupt. Task context on
 *  PRC1 (INT17 belongs to that class).
 */
int
fg_console_handover(void)
{
	return((int) dis_int((INTNO) 17));
}

void
fg_log_error(const char *fmt, intptr_t a, intptr_t b)
{
	syslog_2(LOG_ERROR, fmt, a, b);
}

void
fg_log_debug(const char *fmt, intptr_t a, intptr_t b)
{
	syslog_2(LOG_DEBUG, fmt, a, b);
}

volatile uint32_t	fg_noniram_calls;

/*
 *  spi_flash calls these around a cache-disabled window (on the calling core
 *  and, through esp_ipc_call, on the other one) to keep handlers that live in
 *  flash from running. FMP3's own handlers and the allocated ones
 *  (stockrt_intr.c) are in flash, so mask every maskable level on this core (PS.INTLEVEL 5; only
 *  debug/NMI pass) and put the previous PS back afterwards. Kept in IRAM:
 *  the enable side runs right after the cache comes back, and nothing here
 *  may touch flash. No service call may be made in between, and none is
 *  (the IDF code in the window is IRAM/ROM only).
 */
static uint32_t	fg_noniram_ps[FG_NCORE];
static uint32_t	fg_noniram_nest[FG_NCORE];

void __attribute__((section(".iram1.fg_noniram_disable")))
esp_intr_noniram_disable(void)
{
	uint32_t	ps, prid, core;

	Asm("rsil %0, 5" : "=r"(ps) :: "memory");
	Asm("rsr %0, prid" : "=r"(prid));
	core = (prid >> 13) & 1U;
	if (fg_noniram_nest[core]++ == 0U) {
		fg_noniram_ps[core] = ps;
	}
	fg_noniram_calls++;
}

void __attribute__((section(".iram1.fg_noniram_enable")))
esp_intr_noniram_enable(void)
{
	uint32_t	ps, prid, core;

	Asm("rsr %0, prid" : "=r"(prid));
	core = (prid >> 13) & 1U;
	if ((fg_noniram_nest[core] == 0U) || (--fg_noniram_nest[core] != 0U)) {
		return;
	}
	ps = fg_noniram_ps[core];
	Asm("wsr %0, ps; rsync" :: "r"(ps) : "memory");
}

/*
 *  esp_ipc on FMP3: one task per core at FMP3 priority 1, which no
 *  FreeRTOS-created task gets (stockrt_freertos.c maps those to 2..16), so it
 *  preempts whatever runs there, as IDF's ipc tasks do. spi_flash uses
 *  esp_ipc_call to park the other core in IRAM while the cache is off.
 *  A call for the caller's own core runs the function directly.
 */
typedef void (*fg_ipc_func_t)(void *);

struct fg_ipc {
	volatile fg_ipc_func_t	func;
	void * volatile			arg;
	volatile uint32_t		started;
	volatile uint32_t		done;
	volatile uint32_t		busy;
	ID						tskid;
};
static struct fg_ipc	fg_ipc[FG_NCORE];
static STK_T			fg_ipc_stack[FG_NCORE][COUNT_STK_T(2048)];
volatile uint32_t		fg_ipc_calls;

static void
fg_ipc_task(intptr_t exinf)
{
	struct fg_ipc	*q = &fg_ipc[exinf];
	fg_ipc_func_t	f;

	for (;;) {
		(void) slp_tsk();
		while ((f = q->func) != NULL) {
			void	*a = q->arg;

			q->func = NULL;
			q->started = 1U;
			f(a);
			q->done = 1U;
		}
	}
}

static int
fg_ipc_start(int core)
{
	T_CTSK	ctsk;
	ER_ID	tskid;

	if (fg_ipc[core].tskid > 0) {
		return(1);
	}
	ctsk.tskatr = TA_FPU;
	ctsk.exinf = (EXINF) core;
	ctsk.task = (TASK) fg_ipc_task;
	ctsk.itskpri = 1;
	ctsk.stksz = sizeof(fg_ipc_stack[core]);
	ctsk.stk = fg_ipc_stack[core];
	tskid = acre_tsk(&ctsk);
	if (tskid < 0) {
		syslog_1(LOG_ERROR, "fg_ipc: acre_tsk failed (%d)", (int) tskid);
		return(0);
	}
	if (mact_tsk((ID) tskid, (ID)(core + 1)) != E_OK) {
		(void) del_tsk((ID) tskid);
		return(0);
	}
	fg_ipc[core].tskid = (ID) tskid;
	return(1);
}

static int
fg_ipc_call(uint32_t cpu, fg_ipc_func_t func, void *arg, int wait_done)
{
	struct fg_ipc	*q;
	int				claimed;

	if ((cpu >= (uint32_t) FG_NCORE) || (func == NULL)) {
		return(0x102);		/* ESP_ERR_INVALID_ARG */
	}
	fg_ipc_calls++;
	if ((int) cpu == fg_core()) {
		func(arg);
		return(0);
	}
	q = &fg_ipc[cpu];
	for (;;) {
		claimed = 0;
		if (fg_lock()) {
			if (q->busy == 0U) {
				q->busy = 1U;
				claimed = 1;
			}
			fg_unlock();
		}
		if (claimed) {
			break;
		}
		(void) dly_tsk(100U);
	}
	/*  Only the claimer may start the task: two callers would both create it. */
	if (!fg_ipc_start((int) cpu)) {
		q->busy = 0U;
		return(0x103);		/* ESP_ERR_INVALID_STATE */
	}
	q->started = 0U;
	q->done = 0U;
	q->arg = arg;
	q->func = func;
	(void) wup_tsk(q->tskid);
	if (wait_done) {
		while (q->done == 0U) {
		}
	}
	else {
		while (q->started == 0U) {
		}
	}
	q->busy = 0U;
	return(0);
}

int
esp_ipc_call(uint32_t cpu_id, fg_ipc_func_t func, void *arg)
{
	return(fg_ipc_call(cpu_id, func, arg, 0));
}

int
esp_ipc_call_blocking(uint32_t cpu_id, fg_ipc_func_t func, void *arg)
{
	return(fg_ipc_call(cpu_id, func, arg, 1));
}

int
esp_ipc_call_nonblocking(uint32_t cpu_id, fg_ipc_func_t func, void *arg)
{
	return(fg_ipc_call(cpu_id, func, arg, 0));
}

/*  crosscore_int.c: FMP3 has its own inter-core interrupt (chip_ipi). Only
 *  the yield is meaningful (stockrt_freertos.c); the rest are diagnostics hooks. */
void esp_crosscore_int_init(void) { }
void esp_crosscore_int_send_freq_switch(int core_id) { (void) core_id; }
void esp_crosscore_int_send_gdb_call(int core_id) { (void) core_id; }
void esp_crosscore_int_send_print_backtrace(int core_id) { (void) core_id; }
void esp_crosscore_int_send_twdt_abort(int core_id) { (void) core_id; }
