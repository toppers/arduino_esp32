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
 *  Each allocation gets a CPU interrupt line of its own on PRC1 (core 0):
 *  the level-1 lines stockrt_app.cfg declares with CFG_INT/CRE_ISR, all
 *  handled by stockrt_intr_isr(line). The peripheral source is routed to the
 *  line in the core 0 interrupt matrix. No sharing: one source per line, so
 *  at most six allocations can be live at a time.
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

#define STOCKRT_NLINE				32
#define INTR_CORE0_MAP_BASE		0x600C2000U
#define INTR_MAP_REG(src)		((volatile uint32_t *)(uintptr_t)(INTR_CORE0_MAP_BASE + (uint32_t)(src) * 4U))
#define INTR_MAP_DISABLED		6U		/* internal timer line: an external source never fires it */

#define ESP_OK					0
#define ESP_ERR_NO_MEM			0x101
#define ESP_ERR_INVALID_ARG		0x102
#define ESP_ERR_INVALID_STATE	0x103
#define ESP_INTR_FLAG_SHARED	(1 << 8)
#define ESP_INTR_FLAG_IRAM		(1 << 10)
#define ESP_INTR_FLAG_INTRDISABLED	(1 << 11)

typedef void (*stockrt_handler_t)(void *);

struct intr_handle_data_t {
	uint32_t				line;
	int						source;
	volatile uint32_t		*status_reg;
	uint32_t				status_mask;
	stockrt_handler_t			handler;
	void					*arg;
	bool					in_use;
	bool					xt;			/* installed through xt_set_interrupt_handler */
	volatile uint32_t		count;
};

static struct intr_handle_data_t	stockrt_line[STOCKRT_NLINE];

/*  Lines declared in stockrt_app.cfg for the allocator, in allocation order.
 *  All are level 1 (EXTERN_LEVEL); 13 is the FMP3 IPI and must stay out. */
static const uint8_t	stockrt_alloc_lines[] = { 4, 5, 8, 9, 12, 18 };
/*  Lines declared for xt_set_interrupt_handler users. */
static const uint32_t	stockrt_xt_mask = 0x0000000FU;

volatile uint32_t	stockrt_intr_n_alloc;
volatile uint32_t	stockrt_intr_n_fail;
volatile uint32_t	stockrt_intr_n_flag_shared;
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

void
stockrt_intr_isr(EXINF exinf)
{
	struct intr_handle_data_t	*h = &stockrt_line[(uint32_t) exinf];

	if (h->handler == NULL) {
		stockrt_intr_n_spurious++;
		return;
	}
	if ((h->status_reg != NULL) && ((*h->status_reg & h->status_mask) == 0U)) {
		return;
	}
	h->count++;
	h->handler(h->arg);
}

int
esp_intr_alloc_intrstatus(int source, int flags, uint32_t intrstatusreg,
						  uint32_t intrstatusmask, stockrt_handler_t handler,
						  void *arg, struct intr_handle_data_t **ret_handle)
{
	struct intr_handle_data_t	*h = NULL;
	uint32_t					i;
	int							locked;

	if ((source < 0) || (source > 98)) {
		return(ESP_ERR_INVALID_ARG);
	}
	if ((flags & ESP_INTR_FLAG_SHARED) != 0) {
		stockrt_intr_n_flag_shared++;
	}
	locked = fg_lock();
	for (i = 0U; i < sizeof(stockrt_alloc_lines); i++) {
		if (!stockrt_line[stockrt_alloc_lines[i]].in_use) {
			h = &stockrt_line[stockrt_alloc_lines[i]];
			h->in_use = true;
			break;
		}
	}
	if (locked) {
		fg_unlock();
	}
	if (h == NULL) {
		stockrt_intr_n_fail++;
		syslog_1(LOG_ERROR, "stockrt_intr: no free line (source=%d)", source);
		return(ESP_ERR_NO_MEM);
	}
	h->line = (uint32_t)(h - stockrt_line);
	h->source = source;
	h->status_reg = (intrstatusreg != 0U)
					? (volatile uint32_t *)(uintptr_t) intrstatusreg : NULL;
	h->status_mask = intrstatusmask;
	h->arg = arg;
	h->xt = false;
	h->count = 0U;
	h->handler = handler;
	*INTR_MAP_REG(source) = h->line;
	if ((flags & ESP_INTR_FLAG_INTRDISABLED) == 0) {
		stockrt_line_enable(h->line, true);
	}
	stockrt_intr_n_alloc++;
	syslog_2(LOG_DEBUG, "stockrt_intr: source %d -> line %d", source, (int) h->line);
	if (ret_handle != NULL) {
		*ret_handle = h;
	}
	return(ESP_OK);
}

int
esp_intr_alloc(int source, int flags, stockrt_handler_t handler, void *arg,
			   struct intr_handle_data_t **ret_handle)
{
	return(esp_intr_alloc_intrstatus(source, flags, 0U, 0U, handler, arg, ret_handle));
}

int
esp_intr_alloc_bind(int source, int flags, stockrt_handler_t handler, void *arg,
					void *shared_handle, struct intr_handle_data_t **ret_handle)
{
	(void) shared_handle;
	return(esp_intr_alloc_intrstatus(source, flags, 0U, 0U, handler, arg, ret_handle));
}

int
esp_intr_alloc_intrstatus_bind(int source, int flags, uint32_t reg, uint32_t mask,
							   stockrt_handler_t handler, void *arg,
							   void *shared_handle, struct intr_handle_data_t **ret_handle)
{
	(void) shared_handle;
	return(esp_intr_alloc_intrstatus(source, flags, reg, mask, handler, arg, ret_handle));
}

int
esp_intr_free(struct intr_handle_data_t *h)
{
	if ((h == NULL) || !h->in_use || h->xt) {
		return(ESP_ERR_INVALID_ARG);
	}
	stockrt_line_enable(h->line, false);
	*INTR_MAP_REG(h->source) = INTR_MAP_DISABLED;
	h->handler = NULL;
	h->in_use = false;
	return(ESP_OK);
}

int
esp_intr_enable(struct intr_handle_data_t *h)
{
	if ((h == NULL) || !h->in_use) {
		return(ESP_ERR_INVALID_ARG);
	}
	stockrt_line_enable(h->line, true);
	return(ESP_OK);
}

int
esp_intr_disable(struct intr_handle_data_t *h)
{
	if ((h == NULL) || !h->in_use) {
		return(ESP_ERR_INVALID_ARG);
	}
	stockrt_line_enable(h->line, false);
	return(ESP_OK);
}

int
esp_intr_get_intno(struct intr_handle_data_t *h)
{
	return(((h != NULL) && h->in_use) ? (int) h->line : -1);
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
	struct intr_handle_data_t	*h;
	xt_handler					old;

	if ((n < 0) || (n >= STOCKRT_NLINE) || ((stockrt_xt_mask & (1U << n)) == 0U)) {
		syslog_1(LOG_ERROR, "stockrt_intr: xt_set_interrupt_handler(%d) not on a declared line", n);
		return(NULL);
	}
	h = &stockrt_line[n];
	old = h->handler;
	h->line = (uint32_t) n;
	h->status_reg = NULL;
	h->arg = arg;
	h->handler = f;
	h->xt = true;
	h->in_use = (f != NULL);
	syslog_1(LOG_DEBUG, "stockrt_intr: xt handler on line %d", n);
	return(old);
}

void *
xt_get_interrupt_handler_arg(int n)
{
	return(((n >= 0) && (n < STOCKRT_NLINE)) ? stockrt_line[n].arg : NULL);
}

unsigned int
xt_ints_on(unsigned int mask)
{
	uint32_t	n;

	for (n = 0U; n < 4U; n++) {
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

	for (n = 0U; n < 4U; n++) {
		if ((mask & stockrt_xt_mask & (1U << n)) != 0U) {
			stockrt_line_enable(n, false);
		}
	}
	return(0U);
}
