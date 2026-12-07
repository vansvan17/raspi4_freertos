#include <stdint.h>

#include "FreeRTOS.h"
#include "queue.h"
#include "task.h"

#include "board.h"
#include "ramlog.h"
#include "uart.h"

/*
 * BENCH_CACHED=1 turns on the MMU with write-back caches for the image, as the
 * interference image does. With the MMU off every access is an uncached Device
 * access (~140 ns), and the interferer's 4000 iterations took longer than its
 * 3 ms period, so it never blocked and starved every task below priority 4.
 */
#ifndef BENCH_CACHED
#define BENCH_CACHED 0
#endif
#if (BENCH_CACHED == 1)
#include "mmu.h"
#include "mmu_cfg.h"
extern void configure_mmu(void);
struct ptc_t pt_config[NUM_PT_CONFIGS] =
{
    { /* Image, data, stacks, heap and page tables */
        .addr = 0x00000000ULL,
        .size = SIZE_8M + SIZE_2M,
        .executable = XN_OFF,
        .sharable = INNER_SHARABLE,
        .permission = READ_WRITE,
        .policy = TYPE_MEM_CACHE_WB,
    },
    { /* Peripherals. RAM-log regions stay on the default Device mapping. */
        .addr = 0xFC000000ULL,
        .size = SIZE_64M,
        .executable = XN_OFF,
        .sharable = OUTER_SHARABLE,
        .permission = READ_WRITE,
        .policy = TYPE_DEVICE,
    },
    { 0 }, { 0 }, { 0 },
};
#endif

#define GPIO_BASE_ADDR 0xFE200000UL
#define GPFSEL4_REG (*(volatile uint32_t *)(GPIO_BASE_ADDR + 0x10U))
#define GPSET1_REG  (*(volatile uint32_t *)(GPIO_BASE_ADDR + 0x20U))
#define GPCLR1_REG  (*(volatile uint32_t *)(GPIO_BASE_ADDR + 0x2CU))
#define ACT_LED_BIT (1U << (42U - 32U))

#define SENSOR_PERIOD_MS 10U
#define WATCHDOG_PERIOD_MS 100U
#define STATUS_PERIOD_MS 1000U
#define SETPOINT 1000

/*
 * Build the same workload with one of these policies:
 *   0: ordinary fixed-priority preemption
 *   1: explicit priority-ceiling raise/restore around the compute phase
 *   2: preemption threshold (controller priority 3, threshold 4)
 *   3: suspend/resume the scheduler around the compute phase
 */
#ifndef BENCHMARK_MODE
#define BENCHMARK_MODE 2
#endif

#ifndef RAM_LOG
#define RAM_LOG 0
#endif
#ifndef RAM_LOG_REPORTS
#define RAM_LOG_REPORTS 80
#endif

#define CONTROLLER_PRIORITY 3U
#define INTERFERER_PRIORITY 4U
/*
 * Mode 1 raises the controller to 5, one above the interferer. Raising it only
 * to 4 does not keep a priority-4 task out: when a task is released, this
 * kernel switches if its priority is >= the running task's (tasks.c, the
 * time-slice rule), so an equal-priority release still takes the CPU. Mode 2's
 * threshold of 4 does keep it out, because there the test is strictly greater.
 * With the urgent task at 6, modes 1 and 2 both exclude priorities <= 4 and
 * both admit the urgent task; mode 3 excludes everything.
 */
#define CEILING_PRIORITY 5U
#define URGENT_PRIORITY 6U
/*
 * The urgent task is released one tick after the sensor, so each release
 * lands inside the controller's compute phase (which starts just after the
 * sensor's tick and lasts ~2.4 ms). Before 4 Dec both released on the same
 * tick, the urgent task always ran first, and its lateness could not differ
 * between modes.
 */
#ifndef URGENT_PHASE_TICKS
#define URGENT_PHASE_TICKS 1U
#endif
/*
 * Workload sizing (caches on, 1500 MHz): one work iteration is about 16 ns
 * (12000 took 192 us on 14 Nov). The controller used to finish in 192 us,
 * well inside one 1 ms tick, and every release falls on a tick, so the
 * priority-4 interferer could never be released while the controller was
 * computing and the modes could not differ. At about 2.4 ms the compute phase
 * spans two or three ticks, so a 3 ms interferer release lands inside it in
 * most 10 ms periods. Override with EXTRA_CFLAGS=-DCONTROLLER_WORK_ITERATIONS=n.
 */
#ifndef CONTROLLER_WORK_ITERATIONS
#define CONTROLLER_WORK_ITERATIONS 150000U
#endif
#ifndef INTERFERER_WORK_ITERATIONS
#define INTERFERER_WORK_ITERATIONS 4000U
#endif
#define INTERFERER_PERIOD_MS 3U

/* From FreeRTOS_tick_config.c: virtual-counter time a tick was due, and now. */
extern uint64_t tick_due_time(uint64_t tick);
extern uint64_t tick_counter_now(void);

typedef struct
{
    int32_t measurement;
    TickType_t sampled_at;
} SensorSample;

typedef struct
{
    int32_t command;
    TickType_t calculated_at;
} ControlCommand;

static QueueHandle_t sensor_queue;
static QueueHandle_t actuator_queue;
static volatile int32_t simulated_plant;
static volatile int32_t applied_command;
static volatile uint32_t sensor_runs;
static volatile uint32_t controller_runs;
static volatile uint32_t actuator_runs;
static volatile uint32_t missed_deadlines;
static volatile uint32_t interferer_runs;
volatile unsigned int benchmark_context_switches;
static volatile uint64_t controller_latency_min = UINT64_MAX;
static volatile uint64_t controller_latency_max;
static volatile uint64_t controller_latency_sum;
static volatile uint64_t urgent_lateness_max;
/* Set only while the controller is in its protected compute phase. */
static volatile uint32_t controller_busy;
/* Interferer jobs that started while the controller was mid-compute, i.e.
 * real preemptions of the controller. Should be 0 in modes 1-3. */
static volatile uint32_t controller_preemptions;
/* Interferer response time: nominal release (its tick) to job finish. */
static volatile uint64_t interferer_response_max;
static volatile uint64_t interferer_response_sum;
/* Urgent releases that started while the controller was mid-compute. */
static volatile uint32_t urgent_in_compute;

#if (MULTICORE_SMOKE_TEST == 1)
/* Pi 4 firmware parks cores 1-3 polling these addresses (cpu-release-addr). */
#define SPIN_TABLE_CORE1 0xE0UL

extern char _boot[];
volatile uint32_t secondary_core_release;
volatile uint64_t secondary_core_heartbeats[4];

/* The MMU is off, so these stores reach DRAM without cache maintenance. */
static void release_secondaries(void)
{
    uintptr_t table;
    uint32_t core;

    /* Hide the low constant address from GCC's array-bounds checks. */
    __asm volatile ("" : "=r" (table) : "0" (SPIN_TABLE_CORE1));
    secondary_core_release = 1U;
    for (core = 1; core < 4U; core++)
    {
        *(volatile uint64_t *)(table + (core - 1U) * 8U) = (uint64_t)(uintptr_t)_boot;
    }
    __asm volatile ("dsb sy\n\tsev" ::: "memory");
}

void secondary_core_main(uint64_t core_id)
{
    for (;;)
    {
        secondary_core_heartbeats[core_id]++;
        __asm volatile ("wfe");
    }
}
#else
volatile uint32_t secondary_core_release;

void secondary_core_main(uint64_t core_id)
{
    (void)core_id;
    for (;;) __asm volatile ("wfe");
}
#endif

static inline uint64_t counter_read(void)
{
    uint64_t value;
    __asm volatile ("isb\n\tmrs %0, cntpct_el0" : "=r" (value));
    return value;
}

static inline uint64_t counter_frequency(void)
{
    uint64_t value;
    __asm volatile ("mrs %0, cntfrq_el0" : "=r" (value));
    return value;
}

static uint64_t counter_to_us(uint64_t ticks)
{
    return (ticks * 1000000ULL) / counter_frequency();
}

static void deterministic_work(uint32_t iterations)
{
    volatile uint32_t state = 0x9e3779b9U;
    uint32_t i;

    for (i = 0; i < iterations; i++)
    {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
    }
}

static int32_t clamp(int32_t value, int32_t lower, int32_t upper)
{
    if (value < lower) return lower;
    if (value > upper) return upper;
    return value;
}

static void gic_init(void)
{
    *(volatile uint32_t *)(GICD_BASE + 0x000U) = 0U;
    *(volatile uint32_t *)(GICC_BASE + 0x000U) = 0U;
    *(volatile uint32_t *)(GICC_BASE + 0x004U) = 0xFFU;
    *(volatile uint32_t *)(GICC_BASE + 0x008U) = 0U;
    *(volatile uint32_t *)(GICD_BASE + 0x000U) = 1U;
    *(volatile uint32_t *)(GICC_BASE + 0x000U) = 1U;
    __asm volatile ("dsb sy\n\tisb sy");
}

static void led_init(void)
{
    uint32_t value = GPFSEL4_REG;
    value &= ~(7U << 6U);
    value |= (1U << 6U);
    GPFSEL4_REG = value;
    GPSET1_REG = ACT_LED_BIT;
}

/* Priority 4: deterministic 100 Hz sensor acquisition. */
static void sensor_task(void *argument)
{
    TickType_t wake = xTaskGetTickCount();
    SensorSample sample;
    (void)argument;

    for (;;)
    {
        sample.measurement = simulated_plant;
        sample.sampled_at = xTaskGetTickCount();
        xQueueOverwrite(sensor_queue, &sample);
        sensor_runs++;
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(SENSOR_PERIOD_MS));
    }
}

/* Priority 3: event-driven proportional controller. */
static void controller_task(void *argument)
{
    SensorSample sample;
    ControlCommand output;
    (void)argument;

    for (;;)
    {
        if (xQueueReceive(sensor_queue, &sample, portMAX_DELAY) == pdPASS)
        {
            uint64_t started = counter_read();
            uint64_t elapsed;
#if (BENCHMARK_MODE == 1)
            vTaskPrioritySet(NULL, CEILING_PRIORITY);
#elif (BENCHMARK_MODE == 3)
            vTaskSuspendAll();
#endif
            controller_busy = 1U;
            deterministic_work(CONTROLLER_WORK_ITERATIONS);
            controller_busy = 0U;
            int32_t error = SETPOINT - sample.measurement;
            output.command = clamp(sample.measurement + (error / 2), 0, SETPOINT);
            output.calculated_at = xTaskGetTickCount();
            xQueueOverwrite(actuator_queue, &output);
#if (BENCHMARK_MODE == 1)
            vTaskPrioritySet(NULL, CONTROLLER_PRIORITY);
#elif (BENCHMARK_MODE == 3)
            (void)xTaskResumeAll();
#endif
            elapsed = counter_read() - started;
            if (elapsed < controller_latency_min) controller_latency_min = elapsed;
            if (elapsed > controller_latency_max) controller_latency_max = elapsed;
            controller_latency_sum += elapsed;
            controller_runs++;
        }
    }
}

/* Priority 4: periodic background work that competes with the controller. */
static void interferer_task(void *argument)
{
    TickType_t wake = xTaskGetTickCount();
    (void)argument;

    for (;;)
    {
        /* `wake` is the tick this job was released at. */
        uint64_t released = tick_due_time((uint64_t)wake);
        uint64_t response;
        if (controller_busy) controller_preemptions++;
        deterministic_work(INTERFERER_WORK_ITERATIONS);
        response = tick_counter_now() - released;
        if (response > interferer_response_max) interferer_response_max = response;
        interferer_response_sum += response;
        interferer_runs++;
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(INTERFERER_PERIOD_MS));
    }
}

/* Priority 2: applies controller output and simulates plant response. */
static void actuator_task(void *argument)
{
    ControlCommand output;
    (void)argument;

    for (;;)
    {
        if (xQueueReceive(actuator_queue, &output, pdMS_TO_TICKS(20)) == pdPASS)
        {
            applied_command = output.command;
            simulated_plant += (applied_command - simulated_plant) / 8;
            actuator_runs++;
        }
        else
        {
            missed_deadlines++;
        }
    }
}

/* Priority 5: checks task progress and provides the visible health signal. */
static void watchdog_task(void *argument)
{
    TickType_t wake;
    uint32_t previous_sensor_runs = 0;
#if (RAM_LOG == 1)
    uint32_t ramlog_ticks = 0;
    /*
     * Hard deadline on the hardware counter, independent of FreeRTOS ticks:
     * after RAM_LOG_REPORTS + 20 s of real time the hardware watchdog is no
     * longer re-armed, so it resets the board to Linux within 15 s even if
     * ticks run slow or the run never reaches its normal end. Added 7 Dec
     * 2026 after the first absolute-tick baseline blinked for over 30 min
     * without returning.
     */
    const uint64_t run_started = tick_counter_now();
    const uint64_t run_deadline = run_started +
        counter_frequency() * (uint64_t)(RAM_LOG_REPORTS + 20U);
    uint32_t deadline_noted = 0U;
#endif
    uint32_t heartbeat_divider = 0;
    (void)argument;

    /*
     * Fixed phase from tick 0: releases at ticks URGENT_PHASE_TICKS, +100,
     * +200, ... Before 8 Dec this was vTaskDelay() then "wake = now", and in
     * mode 3 the first wake could fall inside a scheduler suspension, so the
     * phase came out one tick later in some runs (suspend r4/r5 on 7 Dec had
     * no urgent release inside the controller's compute; r1-r3 did).
     */
    wake = 0;
    vTaskDelayUntil(&wake, URGENT_PHASE_TICKS);

    for (;;)
    {
        /* Lateness against the tick this release was due on. Before 4 Dec this
         * used a counter-based schedule while ticks drifted, so it grew with
         * run time and measured drift, not scheduling delay. */
        uint64_t now = tick_counter_now();
        uint64_t due = tick_due_time((uint64_t)wake);
        uint64_t lateness = (now > due) ? (now - due) : 0U;
        if (lateness > urgent_lateness_max) urgent_lateness_max = lateness;
        if (controller_busy) urgent_in_compute++;

        if (sensor_runs == previous_sensor_runs)
        {
            missed_deadlines++;
        }
        previous_sensor_runs = sensor_runs;

        /* Healthy system: one short ACT LED pulse every 500 ms. */
        heartbeat_divider = (heartbeat_divider + 1U) % 5U;
        if (heartbeat_divider == 0U) GPCLR1_REG = ACT_LED_BIT;
        else GPSET1_REG = ACT_LED_BIT;

#if (RAM_LOG == 1)
        /*
         * The run ends here, in the highest-priority task, not in the
         * priority-1 status task: if the status task is starved the run still
         * finishes on time and the log shows how many reports it managed.
         */
        if (tick_counter_now() < run_deadline)
        {
            pm_watchdog_start(15U);
        }
        else if (!deadline_noted)
        {
            deadline_noted = 1U;
            uart_puts("deadline ticks=0x");
            uart_puthex((uint64_t)xTaskGetTickCount());
            uart_puts(" watchdog_loops=0x");
            uart_puthex((uint64_t)ramlog_ticks);
            uart_puts("\r\n");
        }
        if (++ramlog_ticks >= (RAM_LOG_REPORTS * (1000U / WATCHDOG_PERIOD_MS)))
        {
            /* Load check: did every task get CPU during the run? */
            uart_puts("load sensor_runs=0x");
            uart_puthex((uint64_t)sensor_runs);
            uart_puts(" controller_runs=0x");
            uart_puthex((uint64_t)controller_runs);
            uart_puts(" actuator_runs=0x");
            uart_puthex((uint64_t)actuator_runs);
            uart_puts(" interferer_runs=0x");
            uart_puthex((uint64_t)interferer_runs);
            uart_puts(" missed=0x");
            uart_puthex((uint64_t)missed_deadlines);
            uart_puts(" preempts=0x");
            uart_puthex((uint64_t)controller_preemptions);
            uart_puts(" urgent_in_compute=0x");
            uart_puthex((uint64_t)urgent_in_compute);
            uart_puts(" ctrl_iters=0x");
            uart_puthex((uint64_t)CONTROLLER_WORK_ITERATIONS);
            uart_puts(" cached=0x");
            uart_puthex((uint64_t)BENCH_CACHED);
            uart_puts("\r\nramlog complete\r\n");
            ramlog_finish();
            pm_watchdog_reset_now();
        }
#endif
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(WATCHDOG_PERIOD_MS));
    }
}

/* Priority 1: optional instrumentation for a future UART adapter. */
static void status_task(void *argument)
{
    TickType_t wake = xTaskGetTickCount();
    (void)argument;

    for (;;)
    {
        /*
         * Maxima are per report (reset each second) so the analysis can drop
         * the warm-up reports; before 4 Dec they ran from boot, so a start-up
         * spike would have stayed in every later report. Averages stay
         * cumulative. Snapshot and reset together so no update is lost.
         */
        uint64_t ctrl_min, ctrl_max, urgent_max, intf_max;
        taskENTER_CRITICAL();
        ctrl_min = controller_latency_min;
        ctrl_max = controller_latency_max;
        urgent_max = urgent_lateness_max;
        intf_max = interferer_response_max;
        controller_latency_min = UINT64_MAX;
        controller_latency_max = 0U;
        urgent_lateness_max = 0U;
        interferer_response_max = 0U;
        taskEXIT_CRITICAL();
        if (ctrl_min == UINT64_MAX) ctrl_min = 0U;

        uart_puts("plant=0x");
        uart_puthex((uint64_t)simulated_plant);
        uart_puts(" command=0x");
        uart_puthex((uint64_t)applied_command);
        uart_puts(" cycles=0x");
        uart_puthex((uint64_t)actuator_runs);
        uart_puts(" missed=0x");
        uart_puthex((uint64_t)missed_deadlines);
        uart_puts(" mode=0x");
        uart_puthex((uint64_t)BENCHMARK_MODE);
        uart_puts(" ctrl_min_us=0x");
        uart_puthex(counter_to_us(ctrl_min));
        uart_puts(" ctrl_max_us=0x");
        uart_puthex(counter_to_us(ctrl_max));
        uart_puts(" ctrl_avg_us=0x");
        uart_puthex(controller_runs == 0U ? 0U : counter_to_us(controller_latency_sum / controller_runs));
        uart_puts(" urgent_max_us=0x");
        uart_puthex(counter_to_us(urgent_max));
        uart_puts(" interference=0x");
        uart_puthex((uint64_t)interferer_runs);
        uart_puts(" switches=0x");
        uart_puthex((uint64_t)benchmark_context_switches);
        uart_puts(" intf_max_us=0x");
        uart_puthex(counter_to_us(intf_max));
        uart_puts(" intf_avg_us=0x");
        uart_puthex(interferer_runs == 0U ? 0U : counter_to_us(interferer_response_sum / interferer_runs));
        uart_puts(" preempts=0x");
        uart_puthex((uint64_t)controller_preemptions);
        uart_puts(" urgent_in=0x");
        uart_puthex((uint64_t)urgent_in_compute);
        /* FreeRTOS ticks next to real elapsed ms: equal if the tick is right. */
        uart_puts(" ticks=0x");
        uart_puthex((uint64_t)xTaskGetTickCount());
        uart_puts(" real_ms=0x");
        uart_puthex(((tick_counter_now() - tick_due_time(0U)) * 1000U) / counter_frequency());
#if (MULTICORE_SMOKE_TEST == 1)
        uart_puts(" core1=0x");
        uart_puthex(secondary_core_heartbeats[1]);
        uart_puts(" core2=0x");
        uart_puthex(secondary_core_heartbeats[2]);
        uart_puts(" core3=0x");
        uart_puthex(secondary_core_heartbeats[3]);
        __asm volatile ("sev");
#endif
        uart_puts("\r\n");
#if (RAM_LOG == 1)
        ramlog_note_report();
#endif
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(STATUS_PERIOD_MS));
    }
}

void main(void)
{
    TaskHandle_t controller_handle = NULL;

#if (RAM_LOG == 1)
    /* A hang or a starved reporter still returns the board to Linux. */
    pm_watchdog_start(15U);
    ramlog_begin(RAMLOG_KIND_LOG);
#endif
#if (BENCH_CACHED == 1)
    configure_mmu();
#endif
    gic_init();
    led_init();
    uart_init();

#if (MULTICORE_SMOKE_TEST == 1)
    release_secondaries();
    uart_puts("secondary-core smoke test enabled; FreeRTOS remains on core 0\r\n");
#endif

    sensor_queue = xQueueCreate(1, sizeof(SensorSample));
    actuator_queue = xQueueCreate(1, sizeof(ControlCommand));

    uart_puts("\r\nFreeRTOS Raspberry Pi 4 real-time control demo\r\n");
    uart_puts("sensor=100Hz, controller=event-driven, watchdog=10Hz\r\n");
    uart_puts("benchmark modes: 0=baseline 1=ceiling 2=threshold 3=suspend\r\n");
    uart_puts("selected mode=0x");
    uart_puthex((uint64_t)BENCHMARK_MODE);
    uart_puts("\r\n");

    xTaskCreate(watchdog_task, "watchdog", 512, 0, URGENT_PRIORITY, 0);
    xTaskCreate(sensor_task, "sensor", 512, 0, INTERFERER_PRIORITY, 0);
    xTaskCreate(interferer_task, "interferer", 512, 0, INTERFERER_PRIORITY, 0);
    xTaskCreate(controller_task, "controller", 512, 0, CONTROLLER_PRIORITY, &controller_handle);
#if (BENCHMARK_MODE == 2)
    vTaskPreemptionThresholdSet(controller_handle, 4);
#else
    (void)controller_handle;
#endif
    xTaskCreate(actuator_task, "actuator", 512, 0, 2, 0);
    xTaskCreate(status_task, "status", 512, 0, 1, 0);
    vTaskStartScheduler();

    for (;;) __asm volatile ("wfi");
}

void vApplicationIdleHook(void) {}
void vApplicationTickHook(void) {}
