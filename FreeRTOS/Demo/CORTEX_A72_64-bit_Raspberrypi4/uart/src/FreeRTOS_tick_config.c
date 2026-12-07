/* FreeRTOS includes. */
#include "FreeRTOS.h"
#include "task.h"

#include "interrupt.h"
#include "board.h"
#include "uart.h"

/* Vector table */
extern INTERRUPT_VECTOR InterruptHandlerFunctionTable[MAX_NUM_IRQS];

/* ARM Generic Timer */
static uint32_t timer_cntfrq = 0;
static uint32_t timer_tick = 0;

/*
 * Ticks are scheduled against an absolute compare value (CNTV_CVAL), not
 * reloaded relative to "now" (CNTV_TVAL). A relative reload adds the handler's
 * entry latency to every period, so the tick slowly drifts behind real time
 * (about 0.3 ms per second was seen on 14 Nov). With an absolute value tick N
 * always fires at first_tick_time + (N - 1) * timer_tick.
 */
/* TICK_ABSOLUTE=0 restores the old relative (TVAL) reload, for comparison. */
#ifndef TICK_ABSOLUTE
#define TICK_ABSOLUTE 1
#endif
static uint64_t next_tick_time = 0;
static uint64_t first_tick_time = 0;

static inline uint64_t read_cntvct(void)
{
    uint64_t val;
    asm volatile ("isb\n\tmrs %0, cntvct_el0" : "=r" (val));
    return val;
}

static inline void write_cntv_cval(uint64_t val)
{
    asm volatile ("msr cntv_cval_el0, %0" :: "r" (val));
}

/* Virtual-counter time at which tick number `tick` was due (tick 1 is the
 * first interrupt). Used by the benchmark to measure release-to-finish times
 * from the nominal release, not from when the task happened to start. */
uint64_t tick_due_time(uint64_t tick)
{
    if (tick == 0U) return first_tick_time - timer_tick;
    return first_tick_time + (tick - 1U) * (uint64_t)timer_tick;
}

uint64_t tick_counter_now(void)
{
    return read_cntvct();
}

void enable_cntv(void)
{
    uint32_t cntv_ctl;
    cntv_ctl = 1;
    asm volatile ("msr cntv_ctl_el0, %0" :: "r" (cntv_ctl));
}
/*-----------------------------------------------------------*/

void write_cntv_tval(uint32_t val)
{
    asm volatile ("msr cntv_tval_el0, %0" :: "r" (val));
    return;
}
/*-----------------------------------------------------------*/

uint32_t read_cntfrq(void)
{
    uint32_t val;
    asm volatile ("mrs %0, cntfrq_el0" : "=r" (val));
    return val;
}
/*-----------------------------------------------------------*/

void init_timer(void)
{
    timer_cntfrq = timer_tick = read_cntfrq();
    write_cntv_tval(timer_cntfrq);    // clear cntv interrupt and set next 1 sec timer.
    return;
}
/*-----------------------------------------------------------*/

void timer_set_tick_rate_hz(uint32_t rate)
{
    timer_tick = timer_cntfrq / rate ;
    /* First tick one period from now; every later one is a fixed step on. */
    first_tick_time = read_cntvct() + timer_tick;
    next_tick_time = first_tick_time;
#if (TICK_ABSOLUTE == 1)
    write_cntv_cval(next_tick_time);
#else
    write_cntv_tval(timer_tick);
#endif
}
/*-----------------------------------------------------------*/

void vConfigureTickInterrupt( void )
{
    /* init timer device. */
    init_timer();

    /* set tick rate. */
    timer_set_tick_rate_hz(configTICK_RATE_HZ);

    /* start the timer. */
    enable_cntv();

    /* register the time isr */
    isr_register(IRQ_VTIMER, 0xA0U, 0x1U, FreeRTOS_Tick_Handler);

    return;
}
/*-----------------------------------------------------------*/

void vClearTickInterrupt( void )
{
    /* Clear the interrupt by moving the compare value one period on. If the
     * handler ran very late the new value may already be in the past; the
     * timer then fires again at once, so the tick count catches up instead of
     * losing time. */
    next_tick_time += timer_tick;
#if (TICK_ABSOLUTE == 1)
    write_cntv_cval(next_tick_time);
#else
    write_cntv_tval(timer_tick);
#endif
    return;
}
/*-----------------------------------------------------------*/

void vApplicationIRQHandler( uint32_t ulICCIAR )
{
    uint32_t ulInterruptID, val;

    /* The ID of the interrupt can be obtained by bitwise ANDing the ICCIAR value
    with 0x3FF. */
    ulInterruptID = ulICCIAR & (0x3FFU);

    /* EOI notification */
    if (ulInterruptID < 0x10) {
        val = ((0x3U << 10) | ulInterruptID);
#if 0
    } else if (ulInterruptID == 0x3ff) {
        return;
#endif
    } else {
        val = ulInterruptID;
    }
    eoi_notify(val);

    if (val >= MAX_NUM_IRQS) {
        return;
    }

    /* On the assumption that handlers for each interrupt are stored in an array
    called InterruptHandlerFunctionTable, use the interrupt ID to index to and
    call the relevant handler function. */
    if (!(InterruptHandlerFunctionTable[ulInterruptID].fn)) {
        return;
    }
    InterruptHandlerFunctionTable[ulInterruptID].fn();

    return;
}
