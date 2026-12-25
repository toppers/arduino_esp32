/*
 *  TOPPERS/FMP3 ESP32-S3 port - stock-runtime: FreeRTOS kernel API on FMP3
 *
 *  Copyright (C) 2026 by Embedded and Real-Time Systems Laboratory
 *              Graduate School of Information Science, Nagoya Univ., JAPAN
 *
 *  上記著作権者は，本ソフトウェアをTOPPERSライセンス（条件は他のソー
 *  スファイルの先頭コメントを参照）の下で利用することを許諾する．本ソ
 *  フトウェアは無保証で提供される．
 */

/*
 *  The FreeRTOS kernel API that the stock Arduino core and the prebuilt
 *  ESP-IDF archives call, implemented on FMP3. libfreertos.a is not linked.
 *
 *  Compiled against the real ESP-IDF v5.5 FreeRTOS headers (the stock
 *  Arduino flags), so every handle and static buffer type is the one the
 *  callers were built with. All FMP3 service calls go through
 *  stockrt_fmp_glue.c. The whole object is placed in IRAM by the
 *  stock-runtime linker script: spi_flash calls into it with the flash
 *  cache disabled.
 *
 *  Design (from m5/shim/m5_freertos_abi.c):
 *   - one lock (the FMP3 spinlock STOCKRT_SPN) behind every portMUX and every
 *     object here; nested per core; wakeups deferred to the outermost unlock;
 *   - a waiting task sleeps with tslp_tsk and is woken with wup_tsk; every
 *     wait re-checks its condition, so a stale latched wakeup costs one loop;
 *   - waiters are woken first-come, mutexes do not inherit priority.
 */
#include <string.h>
#include <sys/reent.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "freertos/list.h"
#include "esp_heap_caps.h"
#include "stockrt_fmp_glue.h"

#define TICK_US			(1000000U / configTICK_RATE_HZ)
#define FRT_NTSK		64		/* FMP3 task IDs tracked */
#define FRT_NSTATIC		8		/* TCBs for cfg-created tasks, no heap needed */
#define FRT_STACK_FILL	0xA5U

/* ======================================================================
 *  Tasks
 * ====================================================================== */

#define TCB_MAGIC	0x54434231U

typedef struct frt_tcb {
	uint32_t			magic;
	int					tskid;			/* 0 for the idle placeholders */
	int					core_hint;		/* idle placeholders only */
	TaskFunction_t		fn;
	void				*arg;
	char				name[configMAX_TASK_NAME_LEN];
	uint8_t				*stack;			/* NULL for cfg-created tasks */
	uint32_t			stack_size;
	UBaseType_t			prio;
	void				*tls[configNUM_THREAD_LOCAL_STORAGE_POINTERS];
	TlsDeleteCallbackFunction_t	tls_del[configNUM_THREAD_LOCAL_STORAGE_POINTERS];
	uint32_t			nval[configTASK_NOTIFICATION_ARRAY_ENTRIES];
	uint8_t				nstate[configTASK_NOTIFICATION_ARRAY_ENTRIES];
	ListItem_t			event_item;		/* ringbuf's event lists */
	TickType_t			event_ticks;
	volatile uint8_t	event_wait;
	struct frt_tcb		*next_zombie;
} frt_tcb;

#define NS_NONE		0U
#define NS_WAITING	1U
#define NS_RECEIVED	2U

static frt_tcb		*frt_by_id[FRT_NTSK];
static frt_tcb		frt_static_tcb[FRT_NSTATIC];
static frt_tcb		frt_idle_tcb[2];
static frt_tcb		*frt_zombies;
static uint32_t		frt_suspend_nest[2];

volatile uint32_t	frt_tasks_created;
volatile uint32_t	frt_tasks_failed;

/*
 *  FreeRTOS 0 (idle) .. 24 (highest) onto FMP3 16 (lowest) .. 2. FMP3
 *  priority 1 is kept for the IPC tasks (stockrt_fmp_glue.c), which must preempt
 *  anything on their core the way IDF's ipc tasks (configMAX_PRIORITIES-1) do.
 */
static int
frt_fmp_pri(UBaseType_t prio)
{
	return((prio >= 14U) ? 2 : (16 - (int) prio));
}

static void
frt_tcb_init(frt_tcb *t, int tskid, const char *name, UBaseType_t prio)
{
	memset(t, 0, sizeof(*t));
	t->magic = TCB_MAGIC;
	t->tskid = tskid;
	t->prio = prio;
	strncpy(t->name, name, sizeof(t->name) - 1U);
	listSET_LIST_ITEM_OWNER(&t->event_item, t);
	t->event_item.pxContainer = NULL;
}

/*  The TCB of an FMP3 task; cfg-created tasks get one on first use. */
static frt_tcb *
frt_tcb_of(int tskid)
{
	frt_tcb	*t;

	if ((tskid <= 0) || (tskid >= FRT_NTSK)) {
		return(NULL);
	}
	t = frt_by_id[tskid];
	if ((t == NULL) && (tskid < FRT_NSTATIC)) {
		t = &frt_static_tcb[tskid];
		frt_tcb_init(t, tskid, (tskid == 1) ? "loopTask" : "fmp3", 1U);
		frt_by_id[tskid] = t;
	}
	return(t);
}

static frt_tcb *
frt_self(void)
{
	return(frt_tcb_of(fg_self_id()));
}

static frt_tcb *
frt_tcb_or_self(TaskHandle_t h)
{
	frt_tcb	*t = (h == NULL) ? frt_self() : (frt_tcb *) h;

	return(((t != NULL) && (t->magic == TCB_MAGIC)) ? t : NULL);
}

static void
frt_run_tls_callbacks(frt_tcb *t)
{
	int	i;

	for (i = 0; i < configNUM_THREAD_LOCAL_STORAGE_POINTERS; i++) {
		if ((t->tls_del[i] != NULL) && (t->tls[i] != NULL)) {
			t->tls_del[i](i, t->tls[i]);
		}
	}
}

static void
frt_free_tcb(frt_tcb *t)
{
	/*  The ID is free by now and may already belong to a new task. */
	if ((t->tskid > 0) && (t->tskid < FRT_NTSK) && (frt_by_id[t->tskid] == t)) {
		frt_by_id[t->tskid] = NULL;
	}
	t->magic = 0U;
	if (t->stack != NULL) {
		heap_caps_free(t->stack);
		heap_caps_free(t);
	}
}

/*
 *  Delete the tasks that deleted themselves and have since left the CPU.
 *  The kernel refuses ref_tsk and del_tsk while the lock is held (E_CTX), so
 *  take the whole list, and put back the ones that are still running.
 */
static void
frt_reap(void)
{
	frt_tcb	*t, *next;

	if (!fg_lock()) {
		return;
	}
	t = frt_zombies;
	frt_zombies = NULL;
	fg_unlock();
	for (; t != NULL; t = next) {
		next = t->next_zombie;
		if (fg_task_reap(t->tskid)) {
			frt_free_tcb(t);
		}
		else if (fg_lock()) {
			t->next_zombie = frt_zombies;
			frt_zombies = t;
			fg_unlock();
		}
	}
}


/*
 *  FMP3's __getreent (chip_rom_libc.c) hands each task the _reent in its
 *  TCB, with stdin/stdout/stderr copied from FMP3's own global _reent when
 *  the task is created; those stay NULL. ESP-IDF's stdio init (init fn 115)
 *  opens the console on _GLOBAL_REENT, which is the reent it allocated, so
 *  printf from a task would use a NULL FILE. Copy IDF's streams in.
 */
void
frt_fix_reent(void)
{
	struct _reent	*r = __getreent();

	if ((r != NULL) && (r != _GLOBAL_REENT) && (_REENT_STDOUT(r) == NULL)) {
		_REENT_STDIN(r) = _REENT_STDIN(_GLOBAL_REENT);
		_REENT_STDOUT(r) = _REENT_STDOUT(_GLOBAL_REENT);
		_REENT_STDERR(r) = _REENT_STDERR(_GLOBAL_REENT);
	}
}
static void
frt_task_entry(intptr_t exinf)
{
	frt_tcb	*t = (frt_tcb *) exinf;
	int		self = fg_self_id();

	/*  The task can run before xTaskCreatePinnedToCore has recorded its ID;
	 *  register here first, or frt_self() would hand out a static TCB. */
	t->tskid = self;
	if ((self > 0) && (self < FRT_NTSK)) {
		frt_by_id[self] = t;
	}
	frt_fix_reent();
	t->fn(t->arg);
	vTaskDelete(NULL);
}

static BaseType_t
frt_create(TaskFunction_t pxTaskCode, const char * const pcName,
		   const configSTACK_DEPTH_TYPE usStackDepth,
		   void * const pvParameters, UBaseType_t uxPriority,
		   TaskHandle_t * const pxCreatedTask, const BaseType_t xCoreID,
		   UBaseType_t uxStackCaps)
{
	frt_tcb	*t;
	int		core, tskid;
	size_t	size = ((size_t) usStackDepth + 15U) & ~(size_t) 15U;

	frt_reap();
	t = heap_caps_calloc(1, sizeof(*t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
	if (t == NULL) {
		frt_tasks_failed++;
		return(errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY);
	}
	frt_tcb_init(t, 0, (pcName != NULL) ? pcName : "", uxPriority);
	t->stack = heap_caps_aligned_alloc(16, size, uxStackCaps);
	if (t->stack == NULL) {
		heap_caps_free(t);
		frt_tasks_failed++;
		return(errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY);
	}
	memset(t->stack, FRT_STACK_FILL, size);
	t->stack_size = (uint32_t) size;
	t->fn = pxTaskCode;
	t->arg = pvParameters;
	/*  No affinity: core 0. FreeRTOS would run such a task on whichever core
	 *  is free; an FMP3 task stays where it is started, and core 1 has the
	 *  Arduino loop and what sketches pin next to it. */
	core = (xCoreID == 1) ? 1 : 0;
	t->magic = TCB_MAGIC;
	/*  Register before activation: the task may run and look itself up
	 *  before fg_task_create returns. The ID is not known yet, so the entry
	 *  is filled in under the lock right after. */
	tskid = fg_task_create(frt_task_entry, (intptr_t) t, frt_fmp_pri(uxPriority),
						   t->stack, size, core);
	if (tskid <= 0) {
		heap_caps_free(t->stack);
		heap_caps_free(t);
		frt_tasks_failed++;
		return(errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY);
	}
	t->tskid = tskid;
	if (tskid < FRT_NTSK) {
		frt_by_id[tskid] = t;
	}
	frt_tasks_created++;
	if (pxCreatedTask != NULL) {
		*pxCreatedTask = (TaskHandle_t) t;
	}
	return(pdPASS);
}

BaseType_t
xTaskCreatePinnedToCore(TaskFunction_t pxTaskCode, const char * const pcName,
						const configSTACK_DEPTH_TYPE usStackDepth,
						void * const pvParameters, UBaseType_t uxPriority,
						TaskHandle_t * const pxCreatedTask, const BaseType_t xCoreID)
{
	return(frt_create(pxTaskCode, pcName, usStackDepth, pvParameters, uxPriority,
					  pxCreatedTask, xCoreID, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}

/*  idf_additions.h: the stack from the given heap (often SPIRAM). The TCB
 *  stays internal, as IDF's own version keeps it. */
BaseType_t
xTaskCreatePinnedToCoreWithCaps(TaskFunction_t pvTaskCode, const char * const pcName,
								const configSTACK_DEPTH_TYPE usStackDepth,
								void * const pvParameters, UBaseType_t uxPriority,
								TaskHandle_t * const pvCreatedTask, const BaseType_t xCoreID,
								UBaseType_t uxMemoryCaps)
{
	return(frt_create(pvTaskCode, pcName, usStackDepth, pvParameters, uxPriority,
					  pvCreatedTask, xCoreID, uxMemoryCaps));
}

void
vTaskDeleteWithCaps(TaskHandle_t xTaskToDelete)
{
	vTaskDelete(xTaskToDelete);
}

/*
 *  The tasks this layer knows (created through it, plus the lazily
 *  registered static ones). No run-time counters: FMP3 keeps none.
 */
UBaseType_t
uxTaskGetSystemState(TaskStatus_t * const pxTaskStatusArray,
					 const UBaseType_t uxArraySize,
					 configRUN_TIME_COUNTER_TYPE * const pulTotalRunTime)
{
	UBaseType_t	n = 0U;
	int			id;
	frt_tcb		*t;

	if (pulTotalRunTime != NULL) {
		*pulTotalRunTime = 0U;
	}
	for (id = 1; (id < FRT_NTSK) && (n < uxArraySize); id++) {
		t = frt_by_id[id];
		if ((t == NULL) || (t->magic != TCB_MAGIC)) {
			continue;
		}
		memset(&pxTaskStatusArray[n], 0, sizeof(pxTaskStatusArray[n]));
		pxTaskStatusArray[n].xHandle = (TaskHandle_t) t;
		pxTaskStatusArray[n].pcTaskName = t->name;
		pxTaskStatusArray[n].xTaskNumber = (UBaseType_t) id;
		pxTaskStatusArray[n].eCurrentState = (t == (frt_tcb *) xTaskGetCurrentTaskHandle())
											 ? eRunning : eReady;
		pxTaskStatusArray[n].uxCurrentPriority = t->prio;
		pxTaskStatusArray[n].uxBasePriority = t->prio;
		pxTaskStatusArray[n].pxStackBase = (StackType_t *) t->stack;
		pxTaskStatusArray[n].usStackHighWaterMark =
			(configSTACK_DEPTH_TYPE) uxTaskGetStackHighWaterMark((TaskHandle_t) t);
		pxTaskStatusArray[n].xCoreID = fg_task_core(id);
		n++;
	}
	return(n);
}

void
vTaskDelete(TaskHandle_t xTaskToDelete)
{
	frt_tcb	*self = frt_self();
	frt_tcb	*t = (xTaskToDelete == NULL) ? self : (frt_tcb *) xTaskToDelete;

	if ((t == NULL) || (t->magic != TCB_MAGIC)) {
		return;
	}
	frt_run_tls_callbacks(t);
	if (t == self) {
		if (t->stack != NULL && fg_lock()) {
			t->next_zombie = frt_zombies;
			frt_zombies = t;
			fg_unlock();
		}
		fg_task_exit();
	}
	if (t->stack != NULL) {
		if (fg_task_terminate(t->tskid) == 0) {
			frt_free_tcb(t);
		}
	}
	frt_reap();
}

/*
 *  A task suspended while it waits keeps its place in the wait here (FMP3's
 *  WAITING-SUSPENDED); FreeRTOS would take it off the queue's list. It runs
 *  again only after both the wait and the suspension have ended.
 */
void
vTaskSuspend(TaskHandle_t xTaskToSuspend)
{
	frt_tcb	*t = frt_tcb_or_self(xTaskToSuspend);

	if (t != NULL) {
		(void) fg_task_suspend(t->tskid);
	}
}

void
vTaskResume(TaskHandle_t xTaskToResume)
{
	frt_tcb	*t = (frt_tcb *) xTaskToResume;

	if ((t != NULL) && (t->magic == TCB_MAGIC)) {
		(void) fg_task_resume(t->tskid);
	}
}

/*  An endless wait is eBlocked here, where FreeRTOS may say eSuspended. */
eTaskState
eTaskGetState(TaskHandle_t xTask)
{
	frt_tcb	*t = (frt_tcb *) xTask;

	if ((t == NULL) || (t->magic != TCB_MAGIC)) {
		return(eDeleted);
	}
	switch (fg_task_state(t->tskid)) {
	case FG_TS_RUNNING:
		return(eRunning);
	case FG_TS_READY:
		return(eReady);
	case FG_TS_BLOCKED:
		return(eBlocked);
	case FG_TS_SUSPENDED:
		return(eSuspended);
	default:
		return(eDeleted);
	}
}

void
vTaskDelay(const TickType_t xTicksToDelay)
{
	if (xTicksToDelay == 0U) {
		fg_yield();
		return;
	}
	fg_delay_us((uint32_t) xTicksToDelay * TICK_US);
}

/*
 *  Time slicing (configUSE_TIME_SLICING), which FMP3 does not have: a cyclic
 *  handler on each core (stockrt_app.cfg), one FreeRTOS tick apart, sends
 *  the running task behind the ready tasks of its own priority. While the
 *  scheduler is suspended (dis_dsp) FMP3 puts the switch off by itself.
 *
 *  FreeRTOS priorities 14 and up share FMP3 priority 2. FreeRTOS would not
 *  slice between two different ones (esp_timer, Wi-Fi, lwIP), so those run
 *  until they wait, as before.
 *
 *  A task without a TCB here has not called this layer yet: the Arduino
 *  task, priority 1. Do not register it from an interrupt, it may be doing
 *  that itself.
 */
void
stockrt_time_slice(intptr_t exinf)
{
	int		tskid = fg_running_id();
	frt_tcb	*t;
	int		pri;

	(void) exinf;
	if ((tskid <= 0) || (tskid >= FRT_NTSK)) {
		return;
	}
	t = frt_by_id[tskid];
	pri = frt_fmp_pri((t != NULL) ? t->prio : 1U);
	if (pri > 2) {
		fg_rotate(pri);
	}
}

TickType_t
xTaskGetTickCount(void)
{
	return((TickType_t)(fg_now_us() / TICK_US));
}

TickType_t
xTaskGetTickCountFromISR(void)
{
	return(xTaskGetTickCount());
}

BaseType_t
xTaskDelayUntil(TickType_t * const pxPreviousWakeTime, const TickType_t xTimeIncrement)
{
	TickType_t	now = xTaskGetTickCount();
	TickType_t	next = *pxPreviousWakeTime + xTimeIncrement;
	BaseType_t	delayed = pdFALSE;

	/*  Sleep only if the wake time is still ahead (handles tick wrap). */
	if ((TickType_t)(next - now) <= xTimeIncrement && next != now) {
		fg_delay_us((uint32_t)(next - now) * TICK_US);
		delayed = pdTRUE;
	}
	*pxPreviousWakeTime = next;
	return(delayed);
}

TaskHandle_t
xTaskGetCurrentTaskHandle(void)
{
	return((TaskHandle_t) frt_self());
}

TaskHandle_t
xTaskGetCurrentTaskHandleForCore(BaseType_t xCoreID)
{
	if (xCoreID == fg_core()) {
		frt_tcb	*t = frt_self();
		if (t != NULL) {
			return((TaskHandle_t) t);
		}
	}
	/*  The task running on the other core is not observable without a
	 *  kernel query that FMP3 does not offer; report its idle placeholder. */
	return(xTaskGetIdleTaskHandleForCore(xCoreID));
}

TaskHandle_t
xTaskGetIdleTaskHandleForCore(BaseType_t xCoreID)
{
	int		core = (xCoreID == 1) ? 1 : 0;
	frt_tcb	*t = &frt_idle_tcb[core];

	if (t->magic != TCB_MAGIC) {
		frt_tcb_init(t, 0, core ? "IDLE1" : "IDLE0", 0U);
		t->core_hint = core;
	}
	return((TaskHandle_t) t);
}

TaskHandle_t
xTaskGetHandle(const char *pcNameToQuery)
{
	int	i;

	for (i = 1; i < FRT_NTSK; i++) {
		if ((frt_by_id[i] != NULL)
				&& (strncmp(frt_by_id[i]->name, pcNameToQuery,
							configMAX_TASK_NAME_LEN) == 0)) {
			return((TaskHandle_t) frt_by_id[i]);
		}
	}
	return(NULL);
}

char *
pcTaskGetName(TaskHandle_t xTaskToQuery)
{
	frt_tcb	*t = frt_tcb_or_self(xTaskToQuery);

	return((t != NULL) ? t->name : (char *) "?");
}

BaseType_t
xTaskGetCoreID(TaskHandle_t xTask)
{
	frt_tcb	*t = frt_tcb_or_self(xTask);

	if (t == NULL) {
		return(tskNO_AFFINITY);
	}
	if (t->tskid == 0) {
		return(t->core_hint);
	}
	return(fg_task_core(t->tskid));
}

UBaseType_t
uxTaskPriorityGet(const TaskHandle_t xTask)
{
	frt_tcb	*t = frt_tcb_or_self(xTask);

	return((t != NULL) ? t->prio : 0U);
}

void
vTaskPrioritySet(TaskHandle_t xTask, UBaseType_t uxNewPriority)
{
	frt_tcb	*t = frt_tcb_or_self(xTask);

	if ((t == NULL) || (t->tskid == 0)) {
		return;
	}
	t->prio = uxNewPriority;
	(void) fg_chg_pri(t->tskid, frt_fmp_pri(uxNewPriority));
}

UBaseType_t
uxTaskGetStackHighWaterMark(TaskHandle_t xTask)
{
	frt_tcb		*t = frt_tcb_or_self(xTask);
	uint32_t	n = 0U;

	if ((t == NULL) || (t->stack == NULL)) {
		return(0U);
	}
	while ((n < t->stack_size) && (t->stack[n] == FRT_STACK_FILL)) {
		n++;
	}
	return((UBaseType_t) n);
}

BaseType_t
xTaskGetSchedulerState(void)
{
	return((frt_suspend_nest[fg_core()] != 0U) ? taskSCHEDULER_SUSPENDED
											   : taskSCHEDULER_RUNNING);
}

void
vTaskSuspendAll(void)
{
	if (fg_in_isr()) {
		return;
	}
	/*  First stop the dispatching, then count: a task switch in between
	 *  would leave the other task counting on a suspension that is not
	 *  there yet. dis_dsp may be repeated. */
	fg_dis_dsp();
	frt_suspend_nest[fg_core()]++;
}

BaseType_t
xTaskResumeAll(void)
{
	int	core = fg_core();

	if (fg_in_isr() || (frt_suspend_nest[core] == 0U)) {
		return(pdFALSE);
	}
	if (--frt_suspend_nest[core] == 0U) {
		fg_ena_dsp();
	}
	return(pdFALSE);
}

void *
pvTaskGetThreadLocalStoragePointer(TaskHandle_t xTaskToQuery, BaseType_t xIndex)
{
	frt_tcb	*t = frt_tcb_or_self(xTaskToQuery);

	if ((t == NULL) || (xIndex < 0)
			|| (xIndex >= configNUM_THREAD_LOCAL_STORAGE_POINTERS)) {
		return(NULL);
	}
	return(t->tls[xIndex]);
}

void
vTaskSetThreadLocalStoragePointer(TaskHandle_t xTaskToSet, BaseType_t xIndex,
								  void *pvValue)
{
	frt_tcb	*t = frt_tcb_or_self(xTaskToSet);

	if ((t != NULL) && (xIndex >= 0)
			&& (xIndex < configNUM_THREAD_LOCAL_STORAGE_POINTERS)) {
		t->tls[xIndex] = pvValue;
	}
}

void
vTaskSetThreadLocalStoragePointerAndDelCallback(TaskHandle_t xTaskToSet,
		BaseType_t xIndex, void *pvValue, TlsDeleteCallbackFunction_t pvDelCallback)
{
	frt_tcb	*t = frt_tcb_or_self(xTaskToSet);

	if ((t != NULL) && (xIndex >= 0)
			&& (xIndex < configNUM_THREAD_LOCAL_STORAGE_POINTERS)) {
		t->tls[xIndex] = pvValue;
		t->tls_del[xIndex] = pvDelCallback;
	}
}

/* ---- task notifications ---- */

static BaseType_t
frt_notify(TaskHandle_t h, UBaseType_t idx, uint32_t value, eNotifyAction action,
		   uint32_t *prev, BaseType_t *woken)
{
	frt_tcb		*t = (frt_tcb *) h;
	BaseType_t	result = pdPASS;
	uint8_t		old;

	if ((t == NULL) || (t->magic != TCB_MAGIC)
			|| (idx >= configTASK_NOTIFICATION_ARRAY_ENTRIES) || !fg_lock()) {
		return(pdFAIL);
	}
	if (prev != NULL) {
		*prev = t->nval[idx];
	}
	old = t->nstate[idx];
	switch (action) {
	case eSetBits:
		t->nval[idx] |= value;
		break;
	case eIncrement:
		t->nval[idx]++;
		break;
	case eSetValueWithOverwrite:
		t->nval[idx] = value;
		break;
	case eSetValueWithoutOverwrite:
		if (old == NS_RECEIVED) {
			result = pdFAIL;
		}
		else {
			t->nval[idx] = value;
		}
		break;
	case eNoAction:
	default:
		break;
	}
	t->nstate[idx] = NS_RECEIVED;
	if (old == NS_WAITING) {
		fg_wake(t->tskid);
		if (woken != NULL) {
			*woken = pdTRUE;
		}
	}
	fg_unlock();
	return(result);
}

BaseType_t
xTaskGenericNotify(TaskHandle_t xTaskToNotify, UBaseType_t uxIndexToNotify,
				   uint32_t ulValue, eNotifyAction eAction,
				   uint32_t *pulPreviousNotificationValue)
{
	return(frt_notify(xTaskToNotify, uxIndexToNotify, ulValue, eAction,
					  pulPreviousNotificationValue, NULL));
}

BaseType_t
xTaskGenericNotifyFromISR(TaskHandle_t xTaskToNotify, UBaseType_t uxIndexToNotify,
						  uint32_t ulValue, eNotifyAction eAction,
						  uint32_t *pulPreviousNotificationValue,
						  BaseType_t *pxHigherPriorityTaskWoken)
{
	return(frt_notify(xTaskToNotify, uxIndexToNotify, ulValue, eAction,
					  pulPreviousNotificationValue, pxHigherPriorityTaskWoken));
}

void
vTaskGenericNotifyGiveFromISR(TaskHandle_t xTaskToNotify, UBaseType_t uxIndexToNotify,
							  BaseType_t *pxHigherPriorityTaskWoken)
{
	(void) frt_notify(xTaskToNotify, uxIndexToNotify, 0U, eIncrement, NULL,
					  pxHigherPriorityTaskWoken);
}

static uint64_t
frt_deadline(TickType_t ticks)
{
	if (ticks == portMAX_DELAY) {
		return(FG_FOREVER);
	}
	return(fg_now_us() + (uint64_t) ticks * TICK_US);
}

uint32_t
ulTaskGenericNotifyTake(UBaseType_t uxIndexToWaitOn, BaseType_t xClearCountOnExit,
						TickType_t xTicksToWait)
{
	frt_tcb		*t = frt_self();
	uint64_t	deadline = frt_deadline(xTicksToWait);
	uint32_t	v;

	if ((t == NULL) || (uxIndexToWaitOn >= configTASK_NOTIFICATION_ARRAY_ENTRIES)) {
		return(0U);
	}
	for (;;) {
		if (!fg_lock()) {
			return(0U);
		}
		v = t->nval[uxIndexToWaitOn];
		if (v != 0U) {
			t->nval[uxIndexToWaitOn] = (xClearCountOnExit != pdFALSE) ? 0U : (v - 1U);
			t->nstate[uxIndexToWaitOn] = NS_NONE;
			fg_unlock();
			return(v);
		}
		if (xTicksToWait == 0U) {
			t->nstate[uxIndexToWaitOn] = NS_NONE;
			fg_unlock();
			return(0U);
		}
		t->nstate[uxIndexToWaitOn] = NS_WAITING;
		fg_unlock();
		if (!fg_sleep_until(deadline)) {
			if (fg_lock()) {
				v = t->nval[uxIndexToWaitOn];
				if (v != 0U) {
					t->nval[uxIndexToWaitOn] = (xClearCountOnExit != pdFALSE) ? 0U : (v - 1U);
				}
				t->nstate[uxIndexToWaitOn] = NS_NONE;
				fg_unlock();
			}
			return(v);
		}
	}
}

BaseType_t
xTaskGenericNotifyWait(UBaseType_t uxIndexToWaitOn, uint32_t ulBitsToClearOnEntry,
					   uint32_t ulBitsToClearOnExit, uint32_t *pulNotificationValue,
					   TickType_t xTicksToWait)
{
	frt_tcb		*t = frt_self();
	uint64_t	deadline = frt_deadline(xTicksToWait);
	UBaseType_t	i = uxIndexToWaitOn;

	if ((t == NULL) || (i >= configTASK_NOTIFICATION_ARRAY_ENTRIES) || !fg_lock()) {
		return(pdFALSE);
	}
	if (t->nstate[i] != NS_RECEIVED) {
		t->nval[i] &= ~ulBitsToClearOnEntry;
		t->nstate[i] = NS_WAITING;
	}
	fg_unlock();
	for (;;) {
		if (!fg_lock()) {
			return(pdFALSE);
		}
		if (t->nstate[i] == NS_RECEIVED) {
			if (pulNotificationValue != NULL) {
				*pulNotificationValue = t->nval[i];
			}
			t->nval[i] &= ~ulBitsToClearOnExit;
			t->nstate[i] = NS_NONE;
			fg_unlock();
			return(pdTRUE);
		}
		if (xTicksToWait == 0U) {
			if (pulNotificationValue != NULL) {
				*pulNotificationValue = t->nval[i];
			}
			t->nstate[i] = NS_NONE;
			fg_unlock();
			return(pdFALSE);
		}
		fg_unlock();
		if (!fg_sleep_until(deadline)) {
			xTicksToWait = 0U;		/* one last look, then give up */
		}
	}
}

/* ======================================================================
 *  The FreeRTOS internals libesp_ringbuf calls
 * ====================================================================== */

static void
frt_list_insert(List_t *l, ListItem_t *n)
{
	ListItem_t	*it;
	TickType_t	v = listGET_LIST_ITEM_VALUE(n);

	if (v == portMAX_DELAY) {
		it = l->xListEnd.pxPrevious;
	}
	else {
		for (it = (ListItem_t *) &l->xListEnd; it->pxNext->xItemValue <= v;
			 it = it->pxNext) {
		}
	}
	n->pxNext = it->pxNext;
	n->pxNext->pxPrevious = n;
	n->pxPrevious = it;
	it->pxNext = n;
	n->pxContainer = l;
	l->uxNumberOfItems++;
}

static void
frt_list_remove(ListItem_t *it)
{
	List_t	*l = it->pxContainer;

	it->pxNext->pxPrevious = it->pxPrevious;
	it->pxPrevious->pxNext = it->pxNext;
	if (l->pxIndex == it) {
		l->pxIndex = it->pxPrevious;
	}
	it->pxContainer = NULL;
	l->uxNumberOfItems--;
}

void
vListInitialise(List_t * const pxList)
{
	pxList->pxIndex = (ListItem_t *) &pxList->xListEnd;
	pxList->xListEnd.xItemValue = portMAX_DELAY;
	pxList->xListEnd.pxNext = (ListItem_t *) &pxList->xListEnd;
	pxList->xListEnd.pxPrevious = (ListItem_t *) &pxList->xListEnd;
	pxList->uxNumberOfItems = 0U;
}

/*  Called inside the ringbuffer's critical section (our lock is held). The
 *  actual sleep happens in portYIELD_WITHIN_API, below. */
void
vTaskPlaceOnEventList(List_t * const pxEventList, const TickType_t xTicksToWait)
{
	frt_tcb	*t = frt_self();

	if (t == NULL) {
		return;
	}
	listSET_LIST_ITEM_VALUE(&t->event_item, configMAX_PRIORITIES - t->prio);
	frt_list_insert(pxEventList, &t->event_item);
	t->event_ticks = xTicksToWait;
	t->event_wait = 1U;
}

BaseType_t
xTaskRemoveFromEventList(const List_t * const pxEventList)
{
	frt_tcb	*t = (frt_tcb *) listGET_OWNER_OF_HEAD_ENTRY(pxEventList);

	if ((t == NULL) || (t->magic != TCB_MAGIC)) {
		return(pdFALSE);
	}
	frt_list_remove(&t->event_item);
	fg_wake(t->tskid);
	return(pdFALSE);	/* FMP3 dispatches by itself; nothing to yield for */
}

void
vTaskInternalSetTimeOutState(TimeOut_t * const pxTimeOut)
{
	pxTimeOut->xOverflowCount = 0;
	pxTimeOut->xTimeOnEntering = xTaskGetTickCount();
}

BaseType_t
xTaskCheckForTimeOut(TimeOut_t * const pxTimeOut, TickType_t * const pxTicksToWait)
{
	TickType_t	now = xTaskGetTickCount();
	TickType_t	elapsed = now - pxTimeOut->xTimeOnEntering;

	if (*pxTicksToWait == portMAX_DELAY) {
		return(pdFALSE);
	}
	if (elapsed >= *pxTicksToWait) {
		*pxTicksToWait = 0U;
		return(pdTRUE);
	}
	*pxTicksToWait -= elapsed;
	pxTimeOut->xTimeOnEntering = now;
	return(pdFALSE);
}

/*
 *  portYIELD_WITHIN_API() is esp_crosscore_int_send_yield(xPortGetCoreID())
 *  in the IDF Xtensa port. The only blocking path here that relies on it is
 *  ringbuf's: vTaskPlaceOnEventList, leave the critical section, yield.
 *  So: if this task is on an event list, sleep until removed or timed out.
 */
static void
frt_event_block(frt_tcb *t)
{
	uint64_t	deadline = frt_deadline(t->event_ticks);
	int			queued;

	for (;;) {
		if (!fg_lock()) {
			break;
		}
		queued = (t->event_item.pxContainer != NULL);
		fg_unlock();
		if (!queued) {
			break;
		}
		if (!fg_sleep_until(deadline)) {
			if (fg_lock()) {
				if (t->event_item.pxContainer != NULL) {
					frt_list_remove(&t->event_item);
				}
				fg_unlock();
			}
			break;
		}
	}
	t->event_wait = 0U;
}

void
esp_crosscore_int_send_yield(int core_id)
{
	frt_tcb	*t;

	if (fg_in_isr() || (core_id != fg_core())) {
		return;
	}
	t = frt_self();
	if ((t != NULL) && t->event_wait) {
		frt_event_block(t);
	}
	else {
		fg_yield();
	}
}

void
vPortYield(void)
{
	esp_crosscore_int_send_yield(fg_core());
}

/* ======================================================================
 *  Queues and semaphores (logic of m5/shim/m5_freertos_abi.c)
 * ====================================================================== */

#define FQ_MAGIC	0x51554531U
#define FQ_WAITERS	4

#define FQ_TYPE_BASE		queueQUEUE_TYPE_BASE
#define FQ_TYPE_MUTEX		queueQUEUE_TYPE_MUTEX
#define FQ_TYPE_COUNTING	queueQUEUE_TYPE_COUNTING_SEMAPHORE
#define FQ_TYPE_BINARY		queueQUEUE_TYPE_BINARY_SEMAPHORE
#define FQ_TYPE_RECURSIVE	queueQUEUE_TYPE_RECURSIVE_MUTEX

typedef struct {
	uint32_t	magic;
	uint8_t		type;
	uint8_t		is_static;			/* the FQ lives in a StaticQueue_t */
	uint8_t		storage_static;		/* the ring lives in caller memory */
	uint8_t		n_rx, n_tx;
	int16_t		rx_wait[FQ_WAITERS];
	int16_t		tx_wait[FQ_WAITERS];
	int16_t		holder;
	UBaseType_t	length, item_size, head, tail, count, recursion;
	uint8_t		*storage;
} FQ;

_Static_assert(sizeof(FQ) <= sizeof(StaticQueue_t), "FQ must fit a StaticQueue_t");

volatile uint32_t	fq_waiter_overflow;
volatile uint32_t	fq_wrong_context;

static FQ *
fq_valid(QueueHandle_t h)
{
	FQ	*q = (FQ *) h;

	return(((q != NULL) && (q->magic == FQ_MAGIC)) ? q : NULL);
}

static int
fq_is_sem(const FQ *q)
{
	return(q->item_size == 0U);
}

static int
fq_is_mutex(const FQ *q)
{
	return((q->type == FQ_TYPE_MUTEX) || (q->type == FQ_TYPE_RECURSIVE));
}

static int
fq_add_waiter(int16_t *list, uint8_t *n, int self)
{
	uint8_t	i;

	for (i = 0U; i < *n; i++) {
		if (list[i] == self) {
			return(1);
		}
	}
	if (*n >= FQ_WAITERS) {
		fq_waiter_overflow++;
		return(0);
	}
	list[(*n)++] = (int16_t) self;
	return(1);
}

/*
 *  All FQ_WAITERS places are taken (time slicing makes several tasks wait
 *  for one mutex more often): look again every tick instead of failing a
 *  call that was told to wait. 0 once the deadline passed.
 */
static int
fq_wait_unlisted(uint64_t deadline)
{
	fg_delay_us(TICK_US);
	return(fg_now_us() < deadline);
}

static void
fq_remove_waiter(int16_t *list, uint8_t *n, int self)
{
	uint8_t	i, j;

	for (i = 0U; i < *n; i++) {
		if (list[i] == self) {
			for (j = i + 1U; j < *n; j++) {
				list[j - 1U] = list[j];
			}
			(*n)--;
			return;
		}
	}
}

static int
fq_wake_one(int16_t *list, uint8_t *n)
{
	uint8_t	j;
	int		tskid;

	if (*n == 0U) {
		return(0);
	}
	tskid = list[0];
	for (j = 1U; j < *n; j++) {
		list[j - 1U] = list[j];
	}
	(*n)--;
	fg_wake(tskid);
	return(1);
}

static void
fq_put(FQ *q, const void *item, BaseType_t pos)
{
	if (fq_is_sem(q) || (item == NULL)) {
		q->count++;
		return;
	}
	if ((pos == queueOVERWRITE) && (q->count >= q->length)) {
		memcpy(&q->storage[q->head * q->item_size], item, q->item_size);
		return;
	}
	if (pos == queueSEND_TO_FRONT) {
		q->head = (q->head + q->length - 1U) % q->length;
		memcpy(&q->storage[q->head * q->item_size], item, q->item_size);
	}
	else {
		memcpy(&q->storage[q->tail * q->item_size], item, q->item_size);
		q->tail = (q->tail + 1U) % q->length;
	}
	q->count++;
}

static void
fq_get(FQ *q, void *buffer, int peek)
{
	if (!fq_is_sem(q)) {
		if (buffer != NULL) {
			memcpy(buffer, &q->storage[q->head * q->item_size], q->item_size);
		}
		if (peek) {
			return;
		}
		q->head = (q->head + 1U) % q->length;
	}
	if (!peek) {
		q->count--;
	}
}

static int
fq_has_room(const FQ *q, BaseType_t pos)
{
	return((q->count < q->length) || ((pos == queueOVERWRITE) && !fq_is_sem(q)));
}

static QueueHandle_t
fq_init(FQ *q, UBaseType_t length, UBaseType_t item_size, uint8_t type,
		UBaseType_t initial, uint8_t *storage, int is_static, int storage_static)
{
	memset(q, 0, sizeof(*q));
	q->type = type;
	q->is_static = (uint8_t) is_static;
	q->storage_static = (uint8_t) storage_static;
	q->length = length;
	q->item_size = item_size;
	q->storage = storage;
	q->count = initial;
	q->holder = 0;
	q->magic = FQ_MAGIC;
	return((QueueHandle_t) q);
}

static QueueHandle_t
fq_create(UBaseType_t length, UBaseType_t item_size, uint8_t type, UBaseType_t initial)
{
	FQ		*q;
	uint8_t	*storage = NULL;

	if (fg_in_isr()) {
		fq_wrong_context++;
		return(NULL);
	}
	if ((length == 0U) || (initial > length)) {
		return(NULL);
	}
	q = heap_caps_malloc(sizeof(FQ), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
	if (q == NULL) {
		return(NULL);
	}
	if (item_size != 0U) {
		storage = heap_caps_malloc((size_t) length * item_size,
								   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
		if (storage == NULL) {
			heap_caps_free(q);
			return(NULL);
		}
	}
	return(fq_init(q, length, item_size, type, initial, storage, 0, 0));
}

QueueHandle_t
xQueueGenericCreate(const UBaseType_t uxQueueLength, const UBaseType_t uxItemSize,
					const uint8_t ucQueueType)
{
	return(fq_create(uxQueueLength, uxItemSize, ucQueueType, 0U));
}

QueueHandle_t
xQueueGenericCreateStatic(const UBaseType_t uxQueueLength, const UBaseType_t uxItemSize,
						  uint8_t *pucQueueStorage, StaticQueue_t *pxStaticQueue,
						  const uint8_t ucQueueType)
{
	if ((pxStaticQueue == NULL) || (uxQueueLength == 0U)) {
		return(NULL);
	}
	return(fq_init((FQ *) pxStaticQueue, uxQueueLength, uxItemSize, ucQueueType, 0U,
				   pucQueueStorage, 1, 1));
}

QueueHandle_t
xQueueCreateCountingSemaphore(const UBaseType_t uxMaxCount, const UBaseType_t uxInitialCount)
{
	return(fq_create(uxMaxCount, 0U, FQ_TYPE_COUNTING, uxInitialCount));
}

QueueHandle_t
xQueueCreateCountingSemaphoreStatic(const UBaseType_t uxMaxCount,
									const UBaseType_t uxInitialCount,
									StaticQueue_t *pxStaticQueue)
{
	if ((pxStaticQueue == NULL) || (uxInitialCount > uxMaxCount)) {
		return(NULL);
	}
	return(fq_init((FQ *) pxStaticQueue, uxMaxCount, 0U, FQ_TYPE_COUNTING,
				   uxInitialCount, NULL, 1, 1));
}

QueueHandle_t
xQueueCreateMutex(const uint8_t ucQueueType)
{
	return(fq_create(1U, 0U, ucQueueType, 1U));
}

QueueHandle_t
xQueueCreateMutexStatic(const uint8_t ucQueueType, StaticQueue_t *pxStaticQueue)
{
	if (pxStaticQueue == NULL) {
		return(NULL);
	}
	return(fq_init((FQ *) pxStaticQueue, 1U, 0U, ucQueueType, 1U, NULL, 1, 1));
}

QueueHandle_t
xQueueCreateWithCaps(UBaseType_t uxQueueLength, UBaseType_t uxItemSize,
					 UBaseType_t uxMemoryCaps)
{
	(void) uxMemoryCaps;
	return(fq_create(uxQueueLength, uxItemSize, FQ_TYPE_BASE, 0U));
}

SemaphoreHandle_t
xSemaphoreCreateGenericWithCaps(UBaseType_t uxMaxCount, UBaseType_t uxInitialCount,
								const uint8_t ucQueueType, UBaseType_t uxMemoryCaps)
{
	(void) uxMemoryCaps;
	switch (ucQueueType) {
	case FQ_TYPE_BINARY:
		return(fq_create(1U, 0U, FQ_TYPE_BINARY, 0U));
	case FQ_TYPE_COUNTING:
		return(fq_create(uxMaxCount, 0U, FQ_TYPE_COUNTING, uxInitialCount));
	case FQ_TYPE_MUTEX:
	case FQ_TYPE_RECURSIVE:
		return(xQueueCreateMutex(ucQueueType));
	default:
		return(NULL);
	}
}

BaseType_t
xQueueGenericGetStaticBuffers(QueueHandle_t xQueue, uint8_t **ppucQueueStorage,
							  StaticQueue_t **ppxStaticQueue)
{
	FQ	*q = fq_valid(xQueue);

	if ((q == NULL) || !q->is_static) {
		return(pdFALSE);
	}
	if (ppucQueueStorage != NULL) {
		*ppucQueueStorage = q->storage;
	}
	*ppxStaticQueue = (StaticQueue_t *) q;
	return(pdTRUE);
}

void
vQueueDelete(QueueHandle_t xQueue)
{
	FQ		*q = fq_valid(xQueue);
	uint8_t	*storage;
	int		is_static, storage_static;

	if ((q == NULL) || !fg_lock()) {
		return;
	}
	while (fq_wake_one(q->rx_wait, &q->n_rx)) {
	}
	while (fq_wake_one(q->tx_wait, &q->n_tx)) {
	}
	storage = q->storage;
	is_static = q->is_static;
	storage_static = q->storage_static;
	q->magic = 0U;
	fg_unlock();
	if (!storage_static && (storage != NULL)) {
		heap_caps_free(storage);
	}
	if (!is_static) {
		heap_caps_free(q);
	}
}

void
vQueueDeleteWithCaps(QueueHandle_t xQueue)
{
	vQueueDelete(xQueue);
}

void
vSemaphoreDeleteWithCaps(SemaphoreHandle_t xSemaphore)
{
	vQueueDelete(xSemaphore);
}

BaseType_t
xQueueGenericReset(QueueHandle_t xQueue, BaseType_t xNewQueue)
{
	FQ	*q = fq_valid(xQueue);

	(void) xNewQueue;
	if ((q == NULL) || !fg_lock()) {
		return(pdFALSE);
	}
	q->head = 0U;
	q->tail = 0U;
	q->count = 0U;
	while (fq_wake_one(q->tx_wait, &q->n_tx)) {
	}
	fg_unlock();
	return(pdTRUE);
}

BaseType_t
xQueueGenericSend(QueueHandle_t xQueue, const void * const pvItemToQueue,
				  TickType_t xTicksToWait, const BaseType_t xCopyPosition)
{
	FQ			*q;
	int			self = fg_self_id();
	uint64_t	deadline = frt_deadline(xTicksToWait);

	if (self == 0) {
		fq_wrong_context++;
		return(pdFALSE);
	}
	for (;;) {
		q = fq_valid(xQueue);
		if ((q == NULL) || !fg_lock()) {
			return(pdFALSE);
		}
		if (fq_is_mutex(q)) {
			if ((q->holder != self) || (q->count != 0U)) {
				fg_unlock();
				return(pdFALSE);
			}
			q->holder = 0;
			q->recursion = 0U;
			q->count = 1U;
			(void) fq_wake_one(q->rx_wait, &q->n_rx);
			fg_unlock();
			return(pdTRUE);
		}
		if ((pvItemToQueue == NULL) && !fq_is_sem(q)) {
			fg_unlock();
			return(pdFALSE);
		}
		if (fq_has_room(q, xCopyPosition)) {
			fq_put(q, pvItemToQueue, xCopyPosition);
			(void) fq_wake_one(q->rx_wait, &q->n_rx);
			fg_unlock();
			return(pdTRUE);
		}
		if (xTicksToWait == 0U) {
			fg_unlock();
			return(errQUEUE_FULL);
		}
		if (!fq_add_waiter(q->tx_wait, &q->n_tx, self)) {
			fg_unlock();
			if (!fq_wait_unlisted(deadline)) {
				return(errQUEUE_FULL);
			}
			continue;
		}
		fg_unlock();
		if (!fg_sleep_until(deadline)) {
			if (((q = fq_valid(xQueue)) != NULL) && fg_lock()) {
				fq_remove_waiter(q->tx_wait, &q->n_tx, self);
				fg_unlock();
			}
			return(errQUEUE_FULL);
		}
	}
}

static BaseType_t
fq_receive(QueueHandle_t xQueue, void *buffer, TickType_t xTicksToWait, int peek)
{
	FQ			*q;
	int			self = fg_self_id();
	uint64_t	deadline = frt_deadline(xTicksToWait);

	if (self == 0) {
		fq_wrong_context++;
		return(pdFALSE);
	}
	for (;;) {
		q = fq_valid(xQueue);
		if ((q == NULL) || !fg_lock()) {
			return(pdFALSE);
		}
		if (q->count > 0U) {
			fq_get(q, buffer, peek);
			if (!peek) {
				if (fq_is_mutex(q)) {
					q->holder = (int16_t) self;
					q->recursion = 1U;
				}
				(void) fq_wake_one(q->tx_wait, &q->n_tx);
			}
			fg_unlock();
			return(pdTRUE);
		}
		if (xTicksToWait == 0U) {
			fg_unlock();
			return(errQUEUE_EMPTY);
		}
		if (!fq_add_waiter(q->rx_wait, &q->n_rx, self)) {
			fg_unlock();
			if (!fq_wait_unlisted(deadline)) {
				return(errQUEUE_EMPTY);
			}
			continue;
		}
		fg_unlock();
		if (!fg_sleep_until(deadline)) {
			if (((q = fq_valid(xQueue)) != NULL) && fg_lock()) {
				fq_remove_waiter(q->rx_wait, &q->n_rx, self);
				fg_unlock();
			}
			return(errQUEUE_EMPTY);
		}
	}
}

BaseType_t
xQueueReceive(QueueHandle_t xQueue, void * const pvBuffer, TickType_t xTicksToWait)
{
	return(fq_receive(xQueue, pvBuffer, xTicksToWait, 0));
}

BaseType_t
xQueuePeek(QueueHandle_t xQueue, void * const pvBuffer, TickType_t xTicksToWait)
{
	return(fq_receive(xQueue, pvBuffer, xTicksToWait, 1));
}

BaseType_t
xQueueSemaphoreTake(QueueHandle_t xQueue, TickType_t xTicksToWait)
{
	return(fq_receive(xQueue, NULL, xTicksToWait, 0));
}

BaseType_t
xQueueTakeMutexRecursive(QueueHandle_t xMutex, TickType_t xTicksToWait)
{
	FQ	*q = fq_valid(xMutex);
	int	self = fg_self_id();

	if ((q == NULL) || (q->type != FQ_TYPE_RECURSIVE) || (self == 0) || !fg_lock()) {
		return(pdFALSE);
	}
	if (q->holder == self) {
		q->recursion++;
		fg_unlock();
		return(pdTRUE);
	}
	fg_unlock();
	return(fq_receive(xMutex, NULL, xTicksToWait, 0));
}

BaseType_t
xQueueGiveMutexRecursive(QueueHandle_t xMutex)
{
	FQ	*q = fq_valid(xMutex);
	int	self = fg_self_id();

	if ((q == NULL) || (q->type != FQ_TYPE_RECURSIVE) || (self == 0) || !fg_lock()) {
		return(pdFALSE);
	}
	if (q->holder != self) {
		fg_unlock();
		return(pdFALSE);
	}
	if (q->recursion > 1U) {
		q->recursion--;
		fg_unlock();
		return(pdTRUE);
	}
	fg_unlock();
	return(xQueueGenericSend(xMutex, NULL, 0U, queueSEND_TO_BACK));
}

TaskHandle_t
xQueueGetMutexHolder(QueueHandle_t xSemaphore)
{
	FQ	*q = fq_valid(xSemaphore);

	if ((q == NULL) || !fq_is_mutex(q) || (q->holder == 0)) {
		return(NULL);
	}
	return((TaskHandle_t) frt_tcb_of(q->holder));
}

BaseType_t
xQueueGenericSendFromISR(QueueHandle_t xQueue, const void * const pvItemToQueue,
						 BaseType_t * const pxHigherPriorityTaskWoken,
						 const BaseType_t xCopyPosition)
{
	FQ			*q = fq_valid(xQueue);
	BaseType_t	result = errQUEUE_FULL;

	if ((q == NULL) || !fg_lock()) {
		return(pdFALSE);
	}
	if ((pvItemToQueue == NULL) && !fq_is_sem(q)) {
		fg_unlock();
		return(pdFALSE);
	}
	if (fq_has_room(q, xCopyPosition) && !fq_is_mutex(q)) {
		fq_put(q, pvItemToQueue, xCopyPosition);
		if (fq_wake_one(q->rx_wait, &q->n_rx) && (pxHigherPriorityTaskWoken != NULL)) {
			*pxHigherPriorityTaskWoken = pdTRUE;
		}
		result = pdTRUE;
	}
	fg_unlock();
	return(result);
}

BaseType_t
xQueueGiveFromISR(QueueHandle_t xQueue, BaseType_t * const pxHigherPriorityTaskWoken)
{
	return(xQueueGenericSendFromISR(xQueue, NULL, pxHigherPriorityTaskWoken,
									queueSEND_TO_BACK));
}

BaseType_t
xQueueReceiveFromISR(QueueHandle_t xQueue, void * const pvBuffer,
					 BaseType_t * const pxHigherPriorityTaskWoken)
{
	FQ			*q = fq_valid(xQueue);
	BaseType_t	result = pdFALSE;

	if ((q == NULL) || !fg_lock()) {
		return(pdFALSE);
	}
	if ((q->count > 0U) && !fq_is_mutex(q)) {
		fq_get(q, pvBuffer, 0);
		if (fq_wake_one(q->tx_wait, &q->n_tx) && (pxHigherPriorityTaskWoken != NULL)) {
			*pxHigherPriorityTaskWoken = pdTRUE;
		}
		result = pdTRUE;
	}
	fg_unlock();
	return(result);
}

static UBaseType_t
fq_count(QueueHandle_t xQueue, int spaces)
{
	FQ			*q = fq_valid(xQueue);
	UBaseType_t	n;

	if ((q == NULL) || !fg_lock()) {
		return(0U);
	}
	n = spaces ? (q->length - q->count) : q->count;
	fg_unlock();
	return(n);
}

UBaseType_t
uxQueueMessagesWaiting(const QueueHandle_t xQueue)
{
	return(fq_count(xQueue, 0));
}

UBaseType_t
uxQueueMessagesWaitingFromISR(const QueueHandle_t xQueue)
{
	return(fq_count(xQueue, 0));
}

UBaseType_t
uxQueueSpacesAvailable(const QueueHandle_t xQueue)
{
	return(fq_count(xQueue, 1));
}

BaseType_t
xQueueIsQueueFullFromISR(const QueueHandle_t xQueue)
{
	return(((fq_valid(xQueue) == NULL) || (fq_count(xQueue, 1) == 0U)) ? pdTRUE : pdFALSE);
}

BaseType_t
xQueueIsQueueEmptyFromISR(const QueueHandle_t xQueue)
{
	return((fq_count(xQueue, 0) == 0U) ? pdTRUE : pdFALSE);
}

/* ======================================================================
 *  Event groups
 * ====================================================================== */

#define FEG_MAGIC	0x45564731U
#define FEG_WAITERS	8

typedef struct {
	uint32_t	magic;
	EventBits_t	bits;
	uint8_t		is_static;
	uint8_t		n_wait;
	int16_t		wait[FEG_WAITERS];
} FEG;

_Static_assert(sizeof(FEG) <= sizeof(StaticEventGroup_t), "FEG must fit");

static FEG *
feg_valid(EventGroupHandle_t h)
{
	FEG	*g = (FEG *) h;

	return(((g != NULL) && (g->magic == FEG_MAGIC)) ? g : NULL);
}

static void
feg_wake_all(FEG *g)
{
	while (g->n_wait > 0U) {
		fg_wake(g->wait[--g->n_wait]);
	}
}

EventGroupHandle_t
xEventGroupCreate(void)
{
	FEG	*g = heap_caps_calloc(1, sizeof(FEG), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

	if (g != NULL) {
		g->magic = FEG_MAGIC;
	}
	return((EventGroupHandle_t) g);
}

EventGroupHandle_t
xEventGroupCreateStatic(StaticEventGroup_t *pxEventGroupBuffer)
{
	FEG	*g = (FEG *) pxEventGroupBuffer;

	if (g == NULL) {
		return(NULL);
	}
	memset(g, 0, sizeof(*g));
	g->is_static = 1U;
	g->magic = FEG_MAGIC;
	return((EventGroupHandle_t) g);
}

void
vEventGroupDelete(EventGroupHandle_t xEventGroup)
{
	FEG	*g = feg_valid(xEventGroup);
	int	is_static;

	if ((g == NULL) || !fg_lock()) {
		return;
	}
	feg_wake_all(g);
	g->magic = 0U;
	is_static = g->is_static;
	fg_unlock();
	if (!is_static) {
		heap_caps_free(g);
	}
}

EventBits_t
xEventGroupSetBits(EventGroupHandle_t xEventGroup, const EventBits_t uxBitsToSet)
{
	FEG			*g = feg_valid(xEventGroup);
	EventBits_t	bits;

	if ((g == NULL) || !fg_lock()) {
		return(0U);
	}
	g->bits |= uxBitsToSet;
	bits = g->bits;
	feg_wake_all(g);
	fg_unlock();
	return(bits);
}

BaseType_t
xEventGroupSetBitsFromISR(EventGroupHandle_t xEventGroup, const EventBits_t uxBitsToSet,
						  BaseType_t *pxHigherPriorityTaskWoken)
{
	(void) pxHigherPriorityTaskWoken;
	(void) xEventGroupSetBits(xEventGroup, uxBitsToSet);
	return(pdPASS);
}

EventBits_t
xEventGroupClearBits(EventGroupHandle_t xEventGroup, const EventBits_t uxBitsToClear)
{
	FEG			*g = feg_valid(xEventGroup);
	EventBits_t	old;

	if ((g == NULL) || !fg_lock()) {
		return(0U);
	}
	old = g->bits;
	g->bits &= ~uxBitsToClear;
	fg_unlock();
	return(old);
}

BaseType_t
xEventGroupClearBitsFromISR(EventGroupHandle_t xEventGroup, const EventBits_t uxBitsToClear)
{
	(void) xEventGroupClearBits(xEventGroup, uxBitsToClear);
	return(pdPASS);
}

EventBits_t
xEventGroupGetBitsFromISR(EventGroupHandle_t xEventGroup)
{
	FEG	*g = feg_valid(xEventGroup);

	return((g != NULL) ? g->bits : 0U);
}

EventBits_t
xEventGroupWaitBits(EventGroupHandle_t xEventGroup, const EventBits_t uxBitsToWaitFor,
					const BaseType_t xClearOnExit, const BaseType_t xWaitForAllBits,
					TickType_t xTicksToWait)
{
	FEG			*g;
	int			self = fg_self_id();
	uint64_t	deadline = frt_deadline(xTicksToWait);
	EventBits_t	bits;
	int			done;
	uint8_t		i, j;

	for (;;) {
		g = feg_valid(xEventGroup);
		if ((g == NULL) || !fg_lock()) {
			return(0U);
		}
		bits = g->bits;
		done = (xWaitForAllBits != pdFALSE)
				? ((bits & uxBitsToWaitFor) == uxBitsToWaitFor)
				: ((bits & uxBitsToWaitFor) != 0U);
		if (done) {
			if (xClearOnExit != pdFALSE) {
				g->bits &= ~uxBitsToWaitFor;
			}
			fg_unlock();
			return(bits);
		}
		if ((xTicksToWait == 0U) || (self == 0) || (g->n_wait >= FEG_WAITERS)) {
			fg_unlock();
			return(bits);
		}
		g->wait[g->n_wait++] = (int16_t) self;
		fg_unlock();
		if (!fg_sleep_until(deadline)) {
			if (((g = feg_valid(xEventGroup)) != NULL) && fg_lock()) {
				for (i = 0U; i < g->n_wait; i++) {
					if (g->wait[i] == self) {
						for (j = i + 1U; j < g->n_wait; j++) {
							g->wait[j - 1U] = g->wait[j];
						}
						g->n_wait--;
						break;
					}
				}
				bits = g->bits;
				fg_unlock();
			}
			return(bits);
		}
	}
}

/* ======================================================================
 *  Port layer
 * ====================================================================== */

BaseType_t
xPortEnterCriticalTimeout(portMUX_TYPE *mux, BaseType_t timeout)
{
	(void) mux;
	if (timeout == portMUX_NO_TIMEOUT) {
		return(fg_lock() ? pdTRUE : pdFALSE);
	}
	return(fg_try_lock((uint32_t) timeout) ? pdTRUE : pdFALSE);
}

void
vPortExitCritical(portMUX_TYPE *mux)
{
	(void) mux;
	fg_unlock();
}

BaseType_t
xPortInIsrContext(void)
{
	return(fg_in_isr() ? pdTRUE : pdFALSE);
}

BaseType_t
xPortInterruptedFromISRContext(void)
{
	return(pdFALSE);
}

/*  portYIELD_FROM_ISR: FMP3 dispatches at interrupt exit by itself. */
void
_frxt_setup_switch(void)
{
}

/*  Referenced by the core-dump port only. */
char	port_IntStack[16];
