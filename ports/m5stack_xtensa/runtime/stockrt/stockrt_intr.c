/*
 *  TOPPERS/FMP3 ESP32-S3 port - stock-runtime: ESP-IDF interrupt allocator on FMP3
 *
 *  Copyright (C) 2026 by Embedded and Real-Time Systems Laboratory
 *              Graduate School of Information Science, Nagoya Univ., JAPAN
 *
 *  上記著作権者は，本ソフトウェアをTOPPERSライセンス（条件は他のソー
 *  スファイルの先頭コメントを参照）の下で利用することを許諾する．本ソ
 *  フトウェアは無保証で提供される．
 */

/*
 *  The ESP-IDF interrupt allocator (every public symbol of intr_alloc.c) on
 *  FMP3. Compiled with the FMP3 stage flags.
 *
 *  stockrt_app.cfg declares eight CPU interrupt lines of PRC1 (core 0) for
 *  it with CFG_INT/CRE_ISR, all handled by stockrt_intr_isr(line): six
 *  level-1 lines and the two level-3 lines 23 and 27 (the port's
 *  _kernel_l3int_entry; level 2 has no entry). A request that names no level
 *  gets the IDF default, levels 1..3 (ESP_INTR_FLAG_LOWMED), and takes a
 *  level-1 line first; one that asks for level 1 only never gets a level-3
 *  line.
 *
 *  While a line is free, an allocation gets it alone. After that, lines are
 *  shared, whether or not the caller passed ESP_INTR_FLAG_SHARED: the
 *  Stackchan application needs eleven sources at once (camera, two I2C
 *  ports, SPI, RMT, timer, USB, then RSA, AES and the servo UART) and no
 *  caller knows how few lines there are. The ISR of a shared line reads the
 *  interrupt matrix's raw status of each source, which does not depend on
 *  the routing, and calls the handlers whose source is asserted. A source
 *  has one route, so a second allocation of it joins the line of the first.
 *
 *  esp_intr_enable/esp_intr_disable route the source to its line or away
 *  from it, as the IDF does; they never touch INTENABLE. INTENABLE is per
 *  core, so ena_int() from a task on PRC2 cannot enable a line of PRC1, and
 *  it fails while the CPU is locked. The lines are therefore enabled once,
 *  by TA_ENAINT in the cfg, and stay enabled.
 *
 *  Every handler runs on core 0, while the Arduino loop runs on core 1. A
 *  driver that relies on its ISR and its caller being on the same core, as
 *  they are on the stock board, is not safe here; stockrt_intr_wait_idle()
 *  and stockrt_intr_hold_source() are for those cases.
 *
 *  Line 13 is not among them: it is the FMP3 inter-processor interrupt
 *  (chip_ipi.h, XT_IPI_INTNUM). Line 17 is the USB-Serial-JTAG console line
 *  of the FMP3 serial driver, which the startup disables (stockrt_startup.c).
 *
 *  Lines 0..3 are kept for code that bypasses the allocator and installs a
 *  handler with xt_set_interrupt_handler()/xt_ints_on() on a line it picks
 *  itself (the Wi-Fi OS adapter does this after esp_rom_route_intr_matrix).
 */
#include <kernel.h>
#include <t_syslog.h>
#include "kernel_cfg.h"
#include <stdbool.h>
#include "stockrt_fmp_glue.h"

#define STOCKRT_NXT				4		/* lines 0..3 */
#define STOCKRT_NHANDLE			32		/* live allocations */
#define STOCKRT_NSHARE			8		/* handlers on one line */
#define INTR_CORE0_MAP_BASE		0x600C2000U
#define INTR_MAP_REG(src)		((volatile uint32_t *)(uintptr_t)(INTR_CORE0_MAP_BASE + (uint32_t)(src) * 4U))
#define INTR_MAP_DISABLED		6U		/* internal timer line: an external source never fires it */
/*  Raw status of the sources, 32 per register, whatever they are routed to. */
#define INTR_STATUS_REG(src)	((volatile uint32_t *)(uintptr_t)(INTR_CORE0_MAP_BASE + 0x18CU + ((uint32_t)(src) / 32U) * 4U))
#define STOCKRT_NSOURCE			99

#define ESP_OK					0
#define ESP_ERR_NO_MEM			0x101
#define ESP_ERR_INVALID_ARG		0x102
#define ESP_ERR_INVALID_STATE	0x103
#define ESP_ERR_NOT_FOUND		0x105
#define ESP_INTR_FLAG_LEVEL1	(1 << 1)
#define ESP_INTR_FLAG_LEVEL3	(1 << 3)
#define ESP_INTR_FLAG_LEVELMASK	0x7E		/* LEVEL1..LEVEL6 */
#define ESP_INTR_FLAG_LOWMED	0x0E		/* LEVEL1..LEVEL3: the IDF default */
#define ESP_INTR_FLAG_SHARED	(1 << 8)
#define ESP_INTR_FLAG_IRAM		(1 << 10)
#define ESP_INTR_FLAG_INTRDISABLED	(1 << 11)

typedef void (*stockrt_handler_t)(void *);

struct intr_handle_data_t {
	uint8_t					index;		/* into stockrt_alloc_lines */
	bool					in_use;
	volatile bool			enabled;
	int						source;
	volatile uint32_t		*status_reg;
	uint32_t				status_mask;
	stockrt_handler_t			handler;
	void					*arg;
};

/*  Handlers installed through xt_set_interrupt_handler, by line. */
static struct {
	stockrt_handler_t			handler;
	void					*arg;
} stockrt_xt[STOCKRT_NXT];

/*  Lines declared in stockrt_app.cfg for the allocator, in allocation order,
 *  with their Xtensa level. All are EXTERN_LEVEL; 13 is the FMP3 IPI and
 *  must stay out. */
static const struct {
	uint8_t		line;
	uint8_t		level;
} stockrt_alloc_lines[] = {
	{ 4, 1 }, { 5, 1 }, { 8, 1 }, { 9, 1 }, { 12, 1 }, { 18, 1 },
	{ 23, 3 }, { 27, 3 }
};
#define STOCKRT_NALLOC	(sizeof(stockrt_alloc_lines) / sizeof(stockrt_alloc_lines[0]))
/*  Lines declared for xt_set_interrupt_handler users. */
static const uint32_t	stockrt_xt_mask = 0x0000000FU;

static struct intr_handle_data_t	stockrt_handle[STOCKRT_NHANDLE];
/*  The handles on each allocator line. The ISR reads this without the lock,
 *  so a slot is written last on allocation and first on release. */
static struct intr_handle_data_t	*volatile stockrt_slot[STOCKRT_NALLOC][STOCKRT_NSHARE];

/*  A source kept away from its handlers (stockrt_intr_hold_source), or -1. */
static volatile int	stockrt_held_source = -1;

volatile uint32_t	stockrt_intr_n_alloc;
volatile uint32_t	stockrt_intr_n_fail;
volatile uint32_t	stockrt_intr_n_shared;		/* allocations that joined a line */
volatile uint32_t	stockrt_intr_n_ctx_fail;
volatile uint32_t	stockrt_intr_n_spurious;
volatile uint32_t	stockrt_intr_n_source_calls;

/*  dis_int/ena_int fail with E_CTX while the CPU is locked; count it. */
static void
stockrt_line_enable(uint32_t line, bool on)
{
	ER	ercd = on ? ena_int((INTNO) line) : dis_int((INTNO) line);

	if (ercd != E_OK) {
		stockrt_intr_n_ctx_fail++;
	}
}

/*
 *  Before the kernel starts dispatching: drop routes to our lines that a CPU
 *  reset left in the matrix. The lines are already enabled, and a level
 *  interrupt nobody handles would never let go of the CPU.
 */
void
stockrt_intr_init(void)
{
	uint32_t	lines = stockrt_xt_mask;
	uint32_t	i;

	for (i = 0U; i < STOCKRT_NALLOC; i++) {
		lines |= 1U << stockrt_alloc_lines[i].line;
	}
	for (i = 0U; i < STOCKRT_NSOURCE; i++) {
		if (((lines >> (*INTR_MAP_REG(i) & 0x1FU)) & 1U) != 0U) {
			*INTR_MAP_REG(i) = INTR_MAP_DISABLED;
		}
	}
}

/*  Who holds the lines, for the report of a failed allocation. */
static void
stockrt_intr_log_lines(void)
{
	const struct intr_handle_data_t	*h;
	uint32_t	i;

	for (i = 0U; i < STOCKRT_NHANDLE; i++) {
		h = &stockrt_handle[i];
		if (h->in_use) {
			syslog_2(LOG_ERROR, "stockrt_intr:   line %d source %d",
					 (int) stockrt_alloc_lines[h->index].line, h->source);
		}
	}
}

/*  Route a source to its line while any of its handles is enabled. Call
 *  with the lock held. */
static void
stockrt_intr_route(const struct intr_handle_data_t *h)
{
	const struct intr_handle_data_t	*other;
	uint32_t	to = INTR_MAP_DISABLED;
	uint32_t	i;

	for (i = 0U; (i < STOCKRT_NSHARE) && (h->source != stockrt_held_source); i++) {
		other = stockrt_slot[h->index][i];
		if ((other != NULL) && (other->source == h->source) && other->enabled) {
			to = stockrt_alloc_lines[h->index].line;
			break;
		}
	}
	*INTR_MAP_REG(h->source) = to;
	/*  Read back: the write has reached the matrix when this returns. */
	(void) *INTR_MAP_REG(h->source);
}

static void
stockrt_intr_xt_isr(uint32_t line)
{
	stockrt_handler_t	handler = stockrt_xt[line].handler;

	if (handler == NULL) {
		stockrt_intr_n_spurious++;
		return;
	}
	handler(stockrt_xt[line].arg);
}

void
stockrt_intr_isr(EXINF exinf)
{
	uint32_t					line = (uint32_t) exinf;
	struct intr_handle_data_t	*h;
	uint32_t					index, i;
	bool						called = false;

	if (line < STOCKRT_NXT) {
		stockrt_intr_xt_isr(line);
		return;
	}
	for (index = 0U; stockrt_alloc_lines[index].line != line; index++) {
		if (index == STOCKRT_NALLOC - 1U) {
			stockrt_intr_n_spurious++;
			return;
		}
	}
	for (i = 0U; i < STOCKRT_NSHARE; i++) {
		h = stockrt_slot[index][i];
		if ((h == NULL) || !h->enabled || (h->source == stockrt_held_source)
				|| ((*INTR_STATUS_REG(h->source) & (1U << ((uint32_t) h->source % 32U))) == 0U)
				|| ((h->status_reg != NULL)
					&& ((*h->status_reg & h->status_mask) == 0U))) {
			continue;
		}
		called = true;
		h->handler(h->arg);
	}
	if (!called) {
		stockrt_intr_n_spurious++;
	}
}

/*
 *  Pick the line for an allocation: the line its source is on already, the
 *  line of bind, else the allowed line with the fewest handlers, the first
 *  of them in allocation order (so a free line before any sharing).
 *  Returns its index, or -1. Call with the lock held.
 */
static int
stockrt_intr_pick(int source, int levels, const struct intr_handle_data_t *bind)
{
	const struct intr_handle_data_t	*h;
	uint32_t	n[STOCKRT_NALLOC];
	uint32_t	i, k;
	int			fixed = (bind != NULL) ? (int) bind->index : -1;
	int			best = -1;

	for (i = 0U; i < STOCKRT_NALLOC; i++) {
		n[i] = 0U;
		for (k = 0U; k < STOCKRT_NSHARE; k++) {
			h = stockrt_slot[i][k];
			if (h != NULL) {
				n[i]++;
				if (h->source == source) {
					if ((bind != NULL) && (bind->index != i)) {
						return(-1);
					}
					fixed = (int) i;
				}
			}
		}
	}
	for (i = 0U; i < STOCKRT_NALLOC; i++) {
		if (((fixed >= 0) && ((uint32_t) fixed != i))
				|| ((levels & (1 << stockrt_alloc_lines[i].level)) == 0)
				|| (n[i] >= STOCKRT_NSHARE)) {
			continue;
		}
		if ((best < 0) || (n[i] < n[best])) {
			best = (int) i;
		}
	}
	return(best);
}

int
esp_intr_alloc_intrstatus_bind(int source, int flags, uint32_t intrstatusreg,
							   uint32_t intrstatusmask, stockrt_handler_t handler,
							   void *arg, struct intr_handle_data_t *shared_handle,
							   struct intr_handle_data_t **ret_handle)
{
	struct intr_handle_data_t	*h = NULL;
	uint32_t					i;
	uint32_t					others = 0U;
	int							index;
	int							locked;
	int							levels;

	if ((source < 0) || (source >= STOCKRT_NSOURCE) || (handler == NULL)
			|| ((shared_handle != NULL) && !shared_handle->in_use)) {
		return(ESP_ERR_INVALID_ARG);
	}
	levels = flags & ESP_INTR_FLAG_LEVELMASK;
	if (levels == 0) {
		levels = ESP_INTR_FLAG_LOWMED;
	}
	locked = fg_lock();
	index = stockrt_intr_pick(source, levels, shared_handle);
	for (i = 0U; (index >= 0) && (i < STOCKRT_NHANDLE); i++) {
		if (!stockrt_handle[i].in_use) {
			h = &stockrt_handle[i];
			break;
		}
	}
	if (h != NULL) {
		h->in_use = true;
		h->index = (uint8_t) index;
		h->source = source;
		h->status_reg = (intrstatusreg != 0U)
						? (volatile uint32_t *)(uintptr_t) intrstatusreg : NULL;
		h->status_mask = intrstatusmask;
		h->handler = handler;
		h->arg = arg;
		h->enabled = ((flags & ESP_INTR_FLAG_INTRDISABLED) == 0);
		/*  The caller may get the first interrupt before this returns. */
		if (ret_handle != NULL) {
			*ret_handle = h;
		}
		Asm("memw" ::: "memory");
		for (i = 0U; i < STOCKRT_NSHARE; i++) {
			if (stockrt_slot[index][i] != NULL) {
				others++;
			}
		}
		for (i = 0U; stockrt_slot[index][i] != NULL; i++) {
		}
		stockrt_slot[index][i] = h;
		stockrt_intr_route(h);
	}
	if (locked) {
		fg_unlock();
	}
	if (h == NULL) {
		stockrt_intr_n_fail++;
		syslog_2(LOG_ERROR, "stockrt_intr: no line for source %d (flags=0x%x)",
				 source, flags);
		stockrt_intr_log_lines();
		return((index < 0) ? ESP_ERR_NOT_FOUND : ESP_ERR_NO_MEM);
	}
	stockrt_intr_n_alloc++;
	if (others != 0U) {
		stockrt_intr_n_shared++;
	}
	syslog_3(LOG_INFO, "stockrt_intr: source %d -> line %d (%d others)", source,
			 (int) stockrt_alloc_lines[index].line, (int) others);
	return(ESP_OK);
}

int
esp_intr_alloc_intrstatus(int source, int flags, uint32_t intrstatusreg,
						  uint32_t intrstatusmask, stockrt_handler_t handler,
						  void *arg, struct intr_handle_data_t **ret_handle)
{
	return(esp_intr_alloc_intrstatus_bind(source, flags, intrstatusreg, intrstatusmask,
										  handler, arg, NULL, ret_handle));
}

int
esp_intr_alloc(int source, int flags, stockrt_handler_t handler, void *arg,
			   struct intr_handle_data_t **ret_handle)
{
	return(esp_intr_alloc_intrstatus(source, flags, 0U, 0U, handler, arg, ret_handle));
}

int
esp_intr_alloc_bind(int source, int flags, stockrt_handler_t handler, void *arg,
					struct intr_handle_data_t *shared_handle,
					struct intr_handle_data_t **ret_handle)
{
	return(esp_intr_alloc_intrstatus_bind(source, flags, 0U, 0U, handler, arg,
										  shared_handle, ret_handle));
}

static int
stockrt_intr_set_enabled(struct intr_handle_data_t *h, bool enabled)
{
	int		locked;

	if ((h == NULL) || !h->in_use) {
		return(ESP_ERR_INVALID_ARG);
	}
	locked = fg_lock();
	h->enabled = enabled;
	stockrt_intr_route(h);
	if (locked) {
		fg_unlock();
	}
	return(ESP_OK);
}

static void
stockrt_intr_nop(void *arg)
{
	(void) arg;
}

/*
 *  Wait until no handler is running that was entered before this call. The
 *  ipc task of core 0 only runs once core 0 is out of its interrupts; on
 *  core 0 itself a task is proof enough. Not possible in an ISR or with the
 *  CPU locked or dispatching disabled, where it returns at once.
 */
static void
stockrt_intr_wait_idle(void)
{
	if ((fg_core() != 0) && !sns_dpn()) {
		(void) esp_ipc_call_blocking(0U, stockrt_intr_nop, NULL);
	}
}

/*
 *  Keep a source from its handlers while something they use is replaced.
 *  One source at a time; the only user is stockrt_startup.c (HWCDC).
 */
void
stockrt_intr_hold_source(int source, int hold)
{
	const struct intr_handle_data_t	*h;
	uint32_t	i;
	int			locked;

	locked = fg_lock();
	stockrt_held_source = hold ? source : -1;
	for (i = 0U; i < STOCKRT_NHANDLE; i++) {
		h = &stockrt_handle[i];
		if (h->in_use && (h->source == source)) {
			stockrt_intr_route(h);
		}
	}
	if (locked) {
		fg_unlock();
	}
	if (hold) {
		stockrt_intr_wait_idle();
	}
}

int
esp_intr_free(struct intr_handle_data_t *h)
{
	uint32_t	i;
	int			locked;

	if (stockrt_intr_set_enabled(h, false) != ESP_OK) {
		return(ESP_ERR_INVALID_ARG);
	}
	locked = fg_lock();
	for (i = 0U; i < STOCKRT_NSHARE; i++) {
		if (stockrt_slot[h->index][i] == h) {
			stockrt_slot[h->index][i] = NULL;
		}
	}
	Asm("memw" ::: "memory");
	if (locked) {
		fg_unlock();
	}
	/*  The caller frees what the handler uses next, and h may be reused. */
	stockrt_intr_wait_idle();
	h->in_use = false;
	return(ESP_OK);
}

int
esp_intr_enable(struct intr_handle_data_t *h)
{
	return(stockrt_intr_set_enabled(h, true));
}

int
esp_intr_disable(struct intr_handle_data_t *h)
{
	return(stockrt_intr_set_enabled(h, false));
}

int
esp_intr_get_intno(struct intr_handle_data_t *h)
{
	return(((h != NULL) && h->in_use) ? (int) stockrt_alloc_lines[h->index].line : -1);
}

int
esp_intr_get_cpu(struct intr_handle_data_t *h)
{
	(void) h;
	return(0);
}

int esp_intr_mark_shared(int intno, int cpu, bool is_in_iram) { (void) intno; (void) cpu; (void) is_in_iram; return(ESP_OK); }
int esp_intr_reserve(int intno, int cpu) { (void) intno; (void) cpu; return(ESP_OK); }
int esp_intr_set_in_iram(struct intr_handle_data_t *h, bool is_in_iram) { (void) h; (void) is_in_iram; return(ESP_OK); }
int esp_intr_dump(void *stream) { (void) stream; return(ESP_OK); }
bool esp_intr_ptr_in_isr_region(void *ptr) { (void) ptr; return(true); }

/*  CPU-line enables bypassing the allocator (esp_ipc_isr). FMP3 owns
 *  INTENABLE, so these are refused (counted), not written. */
void esp_intr_enable_source(int inum) { (void) inum; stockrt_intr_n_source_calls++; }
void esp_intr_disable_source(int inum) { (void) inum; stockrt_intr_n_source_calls++; }
void ets_isr_mask(uint32_t mask) { (void) mask; stockrt_intr_n_source_calls++; }
void ets_isr_unmask(uint32_t mask) { (void) mask; stockrt_intr_n_source_calls++; }

/*
 *  xtensa_intr.c / xtensa_intr_asm.S: handler table and INTENABLE for code
 *  that routes its own source (esp_rom_route_intr_matrix) to a fixed line.
 *  Only the lines in stockrt_xt_mask are declared in the cfg.
 */
typedef void (*xt_handler)(void *);

xt_handler
xt_set_interrupt_handler(int n, xt_handler f, void *arg)
{
	xt_handler	old;

	if ((n < 0) || (n >= STOCKRT_NXT)) {
		syslog_1(LOG_ERROR, "stockrt_intr: xt_set_interrupt_handler(%d) not on a declared line", n);
		return(NULL);
	}
	old = stockrt_xt[n].handler;
	stockrt_xt[n].arg = arg;
	stockrt_xt[n].handler = f;
	syslog_1(LOG_DEBUG, "stockrt_intr: xt handler on line %d", n);
	return(old);
}

void *
xt_get_interrupt_handler_arg(int n)
{
	return(((n >= 0) && (n < STOCKRT_NXT)) ? stockrt_xt[n].arg : NULL);
}

unsigned int
xt_ints_on(unsigned int mask)
{
	uint32_t	n;

	for (n = 0U; n < STOCKRT_NXT; n++) {
		if ((mask & stockrt_xt_mask & (1U << n)) != 0U) {
			stockrt_line_enable(n, true);
		}
	}
	return(0U);
}

unsigned int
xt_ints_off(unsigned int mask)
{
	uint32_t	n;

	for (n = 0U; n < STOCKRT_NXT; n++) {
		if ((mask & stockrt_xt_mask & (1U << n)) != 0U) {
			stockrt_line_enable(n, false);
		}
	}
	return(0U);
}
