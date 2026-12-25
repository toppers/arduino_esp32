/*
 *  TOPPERS/FMP3 ESP32-S3 port - stock-runtime: FMP3 services behind plain C types
 *
 *  Copyright (C) 2026 by Embedded and Real-Time Systems Laboratory
 *              Graduate School of Information Science, Nagoya Univ., JAPAN
 *
 *  上記著作権者は，本ソフトウェアをTOPPERSライセンス（条件は他のソー
 *  スファイルの先頭コメントを参照）の下で利用することを許諾する．本ソ
 *  フトウェアは無保証で提供される．
 */

/*
 *  The FMP3 services stockrt_freertos.c and stockrt_startup.c need, behind
 *  plain C types, so that those two can be compiled against the real ESP-IDF
 *  FreeRTOS headers and stockrt_fmp_glue.c against the FMP3 ones.
 */
#ifndef STOCKRT_FMP_GLUE_H
#define STOCKRT_FMP_GLUE_H

#include <stddef.h>
#include <stdint.h>

#define FG_FOREVER	UINT64_MAX

#define FG_TS_GONE		0
#define FG_TS_RUNNING	1
#define FG_TS_READY		2
#define FG_TS_BLOCKED	3
#define FG_TS_SUSPENDED	4

int			fg_in_isr(void);
int			fg_self_id(void);			/* FMP3 task ID, 0 outside a task */
int			fg_core(void);				/* 0 or 1, from PRID */
int			fg_lock(void);				/* nested, per core; 1 on success */
int			fg_try_lock(uint32_t cycles);
void		fg_unlock(void);
void		fg_wake(int tskid);			/* deferred to the outermost unlock */
uint64_t	fg_now_us(void);
int			fg_sleep_until(uint64_t deadline_us);	/* 0 once the deadline passed */
void		fg_delay_us(uint32_t us);
void		fg_yield(void);
int			fg_running_id(void);		/* interrupted task, 0 if idle */
void		fg_rotate(int fmp_pri);		/* this core's ready queue */
int			fg_task_create(void (*entry)(intptr_t), intptr_t exinf, int fmp_pri,
						   void *stack, size_t stack_size, int core);
int			fg_task_terminate(int tskid);	/* ter_tsk on its core + del_tsk; 0 = gone */
int			fg_task_reap(int tskid);		/* del_tsk if dormant; 1 if deleted */
void		fg_task_exit(void) __attribute__((noreturn));
int			fg_task_core(int tskid);
int			fg_task_state(int tskid);	/* FG_TS_xxx */
int			fg_task_suspend(int tskid);	/* 1 on success */
int			fg_task_resume(int tskid);
int			fg_move_self(int core);			/* 1 on success */
int			fg_chg_pri(int tskid, int fmp_pri);
int			fg_max_tskid(void);
void		fg_dis_dsp(void);
void		fg_ena_dsp(void);
int			fg_console_handover(void);	/* dis_int of the FMP3 console line */
void		stockrt_intr_hold_source(int source, int hold);	/* stockrt_intr.c */
int			esp_ipc_call_blocking(uint32_t cpu_id, void (*func)(void *), void *arg);
void		fg_log_error(const char *fmt, intptr_t a, intptr_t b);
void		fg_log_debug(const char *fmt, intptr_t a, intptr_t b);

extern volatile uint32_t	fg_lock_failures;
extern volatile uint32_t	fg_pending_overflow;

#endif /* STOCKRT_FMP_GLUE_H */
