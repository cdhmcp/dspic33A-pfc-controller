#include "pfc_params.h"

// The whole implementation is compiled out at PFC_TRACE_LEVEL 0. The typedef
// below sits outside the guard so the translation unit is never empty, which
// ISO C does not allow.
typedef int pfc_trace_translation_unit_not_empty_t;

#if PFC_TRACE_LEVEL > 0

#include <xc.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stddef.h>
#include "pfc_trace.h"
#include "pfc_app.h"
#include "mcc_generated_files/uart/uart1.h"

// === Event queue: Timer2 ISR -> main loop ===
//
// Single producer (TMR2_TimeoutCallback, priority 1), single consumer
// (PFC_App_Background). Lock-free and interrupt-safe without disabling
// interrupts, which matters: the 10us Timer1 tick must not acquire any jitter
// from the trace. Three properties make that work and all three are load
// bearing, so do not "tidy" them away:
//
//   1. evt_head is written ONLY by the producer, evt_tail ONLY by the consumer.
//   2. PFC_TRACE_EVTQ_SIZE is a power of two, so an index advances by masking.
//      A modulo by a non-power-of-two would be a non-atomic read-modify-write.
//   3. The payload is stored BEFORE evt_head is published. evt_head is volatile,
//      so the compiler cannot sink the payload stores past it.
//
// One slot is always left empty, so usable depth is PFC_TRACE_EVTQ_SIZE - 1.
#define EVTQ_MASK                   (PFC_TRACE_EVTQ_SIZE - 1U)
_Static_assert((PFC_TRACE_EVTQ_SIZE & EVTQ_MASK) == 0U,
               "PFC_TRACE_EVTQ_SIZE must be a power of two");

typedef struct {
    uint8_t  id;
    uint16_t w[5];
} trace_evt_t;

static trace_evt_t      evtq[PFC_TRACE_EVTQ_SIZE];
static volatile uint8_t evt_head;           // producer only
static volatile uint8_t evt_tail;           // consumer only
static volatile uint8_t evt_drops;          // producer only
static uint8_t          evt_drops_reported; // consumer only

// === Character ring: main loop only ===
// Written by the formatter and read by the UART pump, both in PFC_App_Background,
// so this needs no volatile and no atomicity care at all. Usable capacity is
// PFC_TRACE_TXBUF_SIZE - 1.
#define TXBUF_MASK                  (PFC_TRACE_TXBUF_SIZE - 1U)
_Static_assert((PFC_TRACE_TXBUF_SIZE & TXBUF_MASK) == 0U,
               "PFC_TRACE_TXBUF_SIZE must be a power of two");
_Static_assert(PFC_TRACE_LINE_RESERVE < PFC_TRACE_TXBUF_SIZE,
               "PFC_TRACE_LINE_RESERVE must fit inside the character ring");

static uint8_t  tx_buf[PFC_TRACE_TXBUF_SIZE];
static uint16_t tx_head;
static uint16_t tx_tail;

// === Name tables ===
// Indexed by the enums in pfc_app.h. The asserts are the reason PFC_STATE_COUNT
// and PFC_FAULT_COUNT exist: adding a state without a name here fails the build.
static const char * const state_name[] = {
    "INIT", "STANDBY", "RELAY_WAIT", "PREBIAS", "SOFT_START",
    "RUNNING", "FAULT", "DEBUG"
};
_Static_assert((sizeof(state_name) / sizeof(state_name[0])) == (unsigned)PFC_STATE_COUNT,
               "state_name[] is out of step with pfc_state_t");

static const char * const fault_name[] = {
    "NONE", "OVERVOLTAGE", "UNDERVOLTAGE", "OVERCURRENT", "FREQ_SELECT", "BROWNOUT"
};
_Static_assert((sizeof(fault_name) / sizeof(fault_name[0])) == (unsigned)PFC_FAULT_COUNT,
               "fault_name[] is out of step with pfc_fault_code_t");

static const char *StateName(uint16_t s)
{
    return (s < (uint16_t)PFC_STATE_COUNT) ? state_name[s] : "???";
}

static const char *FaultName(uint16_t f)
{
    return (f < (uint16_t)PFC_FAULT_COUNT) ? fault_name[f] : "???";
}

// === Output sinks ===
// The formatter is shared; only the per-character sink differs.
typedef void (*trace_sink_t)(uint8_t ch);

static uint16_t TxUsed(void)
{
    return (uint16_t)((tx_head - tx_tail) & TXBUF_MASK);
}

static uint16_t TxFree(void)
{
    return (uint16_t)(TXBUF_MASK - TxUsed());
}

// Non-blocking sink. Callers reserve PFC_TRACE_LINE_RESERVE bytes before
// formatting, so in practice this never has to drop; the guard is here so a
// miscounted reserve truncates rather than corrupting the ring.
static void SinkRing(uint8_t ch)
{
    uint16_t next = (uint16_t)((tx_head + 1U) & TXBUF_MASK);

    if (next != tx_tail)
    {
        tx_buf[tx_head] = ch;
        tx_head = next;
    }
}

// Blocking sink, boot-time only. UART1_Write() spins while the TX FIFO is full,
// so readiness is checked first and the spin stays here where it is visible.
static void SinkBlocking(uint8_t ch)
{
    while (!UART1_IsTxReady()) { }
    UART1_Write(ch);
}

#if PFC_TRACE_STATUS_LINE
// === In-place status line ===
// The telemetry line is written with a bare CR and no newline, so each sample
// overwrites the previous one instead of scrolling. That keeps the boot banner
// and the state transitions on screen with one live line updating below them.
//
// No ANSI escape codes: "\r" plus a counted run of spaces does the same job and
// survives a capture to a log file and terminals without VT100 handling (MPLAB
// Data Visualizer among them). Needs >= 56 columns, or the line wraps and the
// CR no longer returns to the start of it.
//
// status_len is measured rather than taken from a constant, so editing the
// telemetry format cannot leave a stale erase width behind. Both of these are
// touched only from the main loop, so neither needs volatile.
static uint8_t  status_len;      // chars of status line currently on screen
static uint16_t status_count;    // chars emitted during the current status write

static void SinkRingCounting(uint8_t ch)
{
    SinkRing(ch);
    status_count++;
}

// Wipes the live status line so a scrolling line can be written over it. No-op
// when no status line is on screen, which is the case in every state except
// RUNNING and DEBUG.
static void StatusClear(void)
{
    if (status_len > 0U)
    {
        SinkRing((uint8_t)'\r');
        for (uint8_t i = 0U; i < status_len; i++)
        {
            SinkRing((uint8_t)' ');
        }
        SinkRing((uint8_t)'\r');
        status_len = 0U;
    }
}
#else
#define StatusClear()   ((void)0)
#endif

// === Minimal formatter ===
// Supports %u %d %x %X %s %c %% with optional zero- or space-padded width
// (%8u, %04x). No floats, no %p, no dynamic allocation, no library calls.
//
// No length modifiers, and none are needed: XC-DSC for dsPIC33A has a 32-bit
// int, so a uint16_t argument is promoted to int and a uint32_t argument is
// already int-sized. Both arrive as 32 bits and va_arg(ap, unsigned int) reads
// either correctly. (This is the opposite of the 16-bit xc16 situation, where
// %u would have truncated a uint32_t - do not copy this formatter to a dsPIC33C
// or 33E project without revisiting it.)
#define NUM_BUF_DIGITS              11U     // 10 digits of 2^32-1, plus slack

static void PutNum(trace_sink_t put, uint32_t v, uint8_t base,
                   uint8_t width, char pad, bool upper)
{
    char    buf[NUM_BUF_DIGITS];
    uint8_t n = 0U;
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";

    do
    {
        buf[n] = digits[v % base];
        n++;
        v /= base;
    } while ((v != 0UL) && (n < NUM_BUF_DIGITS));

    while (width > n)
    {
        put((uint8_t)pad);
        width--;
    }

    while (n > 0U)
    {
        n--;
        put((uint8_t)buf[n]);
    }
}

static void Format(trace_sink_t put, const char *fmt, va_list ap)
{
    const char *p = fmt;

    while (*p != '\0')
    {
        if (*p != '%')
        {
            // Dumb terminals want CR before LF; the format strings carry \n only.
            if (*p == '\n')
            {
                put((uint8_t)'\r');
            }
            put((uint8_t)*p);
            p++;
            continue;
        }

        p++;    // past '%'

        char    pad   = ' ';
        uint8_t width = 0U;

        if (*p == '0')
        {
            pad = '0';
            p++;
        }
        while ((*p >= '0') && (*p <= '9'))
        {
            width = (uint8_t)((width * 10U) + (uint8_t)(*p - '0'));
            p++;
        }

        switch (*p)
        {
            case 'u':
                PutNum(put, (uint32_t)va_arg(ap, unsigned int), 10U, width, pad, false);
                break;

            case 'd':
            {
                int sv = va_arg(ap, int);
                if (sv < 0)
                {
                    put((uint8_t)'-');
                    if (width > 0U) { width--; }
                    // Negate in unsigned space: -(int)INT_MIN is undefined
                    // behaviour, but the unsigned wrap gives the magnitude.
                    PutNum(put, 0UL - (uint32_t)sv, 10U, width, pad, false);
                }
                else
                {
                    PutNum(put, (uint32_t)sv, 10U, width, pad, false);
                }
                break;
            }

            case 'x':
                PutNum(put, (uint32_t)va_arg(ap, unsigned int), 16U, width, pad, false);
                break;

            case 'X':
                PutNum(put, (uint32_t)va_arg(ap, unsigned int), 16U, width, pad, true);
                break;

            case 's':
            {
                const char *s = va_arg(ap, const char *);
                if (s == NULL)
                {
                    s = "(null)";
                }
                while (*s != '\0')
                {
                    put((uint8_t)*s);
                    s++;
                }
                break;
            }

            case 'c':
                put((uint8_t)va_arg(ap, int));
                break;

            case '%':
                put((uint8_t)'%');
                break;

            case '\0':
                // Trailing '%' with nothing after it. Do not run off the end.
                return;

            default:
                // Unknown conversion: show it rather than silently swallowing it.
                put((uint8_t)'%');
                put((uint8_t)*p);
                break;
        }

        p++;
    }
}

// Queues a line into the character ring. Caller must have checked TxFree().
static void TracePrintf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    Format(SinkRing, fmt, ap);
    va_end(ap);
}

// Writes a line straight out of the UART, spinning as needed. Boot-time only.
static void TracePrintfB(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    Format(SinkBlocking, fmt, ap);
    va_end(ap);
}

#if PFC_TRACE_STATUS_LINE
// As TracePrintf(), but counts what it emits into status_count so StatusClear()
// knows exactly how wide the line is. The format must not contain a newline.
static void TracePrintfStatus(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    Format(SinkRingCounting, fmt, ap);
    va_end(ap);
}
#endif

// === ISR side ===

void TRACE_Event(uint8_t id, uint16_t w0, uint16_t w1,
                 uint16_t w2, uint16_t w3, uint16_t w4)
{
    uint8_t head = evt_head;
    uint8_t next = (uint8_t)((head + 1U) & EVTQ_MASK);

    if (next == evt_tail)
    {
        // Queue full: the main loop is behind, or the UART is the bottleneck.
        // Drop and count. Never spin here - this runs inside the 1 kHz tick.
        evt_drops++;
        return;
    }

    evtq[head].id   = id;
    evtq[head].w[0] = w0;
    evtq[head].w[1] = w1;
    evtq[head].w[2] = w2;
    evtq[head].w[3] = w3;
    evtq[head].w[4] = w4;

    evt_head = next;    // publish last; see the ordering note at the top
}

// Telemetry word 2 carries the voltage setpoint normally, and the multiplier
// output in bench follower mode where the setpoint is a parked constant. The
// label is a macro so the column heading can never disagree with the value -
// having it read "vref" while printing DAC3 would be worse than not logging it.
#if PFC_DEBUG_MODE && PFC_OPAMP_FOLLOWER_MODE
#define TELEM_W2_LABEL  "dac3"
#else
#define TELEM_W2_LABEL  "vref"
#endif

#if PFC_TRACE_TELEM
// Paces the telemetry line and takes its snapshot on the ISR side, so the five
// values belong to the same tick instead of being smeared across a main-loop
// pass. Called at the end of PFC_StateMachine_Tick().
void TRACE_TelemTick(void)
{
    static uint16_t telem_count = 0U;

    if ((g_pfc_state != PFC_STATE_RUNNING) && (g_pfc_state != PFC_STATE_DEBUG))
    {
        telem_count = 0U;
        return;
    }

    telem_count++;
    if (telem_count >= (uint16_t)PFC_TRACE_TELEM_TICKS)
    {
        telem_count = 0U;
        TRACE_Event((uint8_t)TRACE_ID_TELEM,
                    g_vavg_raw,
                    (uint16_t)AD1CH0DATA,
#if PFC_DEBUG_MODE && PFC_OPAMP_FOLLOWER_MODE
                    // The record is exactly five words and all five are in use,
                    // so rather than widen it for every event this slot is
                    // repurposed in follower mode only. g_vref_dac is parked at
                    // VREF_DAC_FINAL and never moves in this mode, so it costs
                    // nothing to drop; DAC3 is the multiplier output, which is
                    // the single most useful number on the bench and has no
                    // other observable (A1 silicon has no DACOUT pin for DAC3).
                    (uint16_t)DAC3DATbits.DACDAT,
#else
                    g_vref_dac,
#endif
                    g_inv_vavg_sq,
                    (uint16_t)(PG1DC >> 4));    // duty in integer counts
    }
}
#endif

// === Boot-time output (blocking) ===

void TRACE_Banner(void)
{
    TracePrintfB("\n\n=== dsPIC33AK512MPS506 PFC controller ===\n");
    TracePrintfB("build  : %s %s\n", __DATE__, __TIME__);
    TracePrintfB("trace  : level %u, 115200 8N1, UART1 TX on RC10 (CDC)\n",
                 (unsigned int)PFC_TRACE_LEVEL);
#if PFC_DEBUG_MODE
    TracePrintfB("*** PFC_DEBUG_MODE=1: state machine BYPASSED, PWM duty driven\n");
    TracePrintfB("*** straight from OPA3/ADC3. No soft-start, no pre-bias, no faults.\n");
#if PFC_OPAMP_FOLLOWER_MODE
    // Worth a banner line of its own: in this mode verr is a constant, so the
    // multiplier tracks IAC alone and RA2 reads back the DAC1 setpoint rather
    // than any error signal. Reading the telemetry without knowing that is
    // how "verr never moves" gets misdiagnosed as a dead ADC.
    TracePrintfB("*** FOLLOWER MODE: OPA1 buffers UREF onto RA2 (verr is CONSTANT),\n");
    TracePrintfB("*** OPA3 buffers RB5 - drive RB5 or the duty is indeterminate.\n");
#endif
    TracePrintfB("mult   : scale shift %u (DAC3 = iac*verr*ffwd >> %u)\n",
                 (unsigned int)PFC_MULT_SCALE_SHIFT,
                 (unsigned int)(15U - PFC_MULT_SCALE_SHIFT));
#endif
}

void TRACE_InitSummary(uint16_t freq_idx, uint16_t period_int,
                       uint16_t dt1, uint16_t dt5, uint16_t vref_final)
{
    TracePrintfB("freq   : idx %u = %u kHz, period %u counts\n",
                 (unsigned int)freq_idx,
                 (unsigned int)(FREQ_BASE_KHZ + ((uint32_t)freq_idx * FREQ_STEP_KHZ)),
                 (unsigned int)period_int);

    // DT_COUNTS_PER_STEP register counts == 10 ns at the 400 MHz PWM clock.
    TracePrintfB("dtime  : pwm1 %u counts (%u ns), pwm5 %u counts (%u ns)\n",
                 (unsigned int)dt1,
                 (unsigned int)(((uint32_t)dt1 * 10UL) / DT_COUNTS_PER_STEP),
                 (unsigned int)dt5,
                 (unsigned int)(((uint32_t)dt5 * 10UL) / DT_COUNTS_PER_STEP));

    TracePrintfB("vref   : final %u DAC counts for %u mV bus\n",
                 (unsigned int)vref_final,
                 (unsigned int)VOUT_TARGET_MV);

#if PFC_TRACE_LEVEL >= 2
    TracePrintfB("verbose: telemetry %u ms, soft-start samples %u ms\n",
                 (unsigned int)(PFC_TRACE_TELEM_TICKS * TMR2_TICK_US / 1000UL),
                 (unsigned int)(PFC_TRACE_SS_TICKS * TMR2_TICK_US / 1000UL));
#endif

    TracePrintfB("---\n");
}

void TRACE_InitFault(uint16_t fault_code)
{
    TracePrintfB("INIT FAULT: %s - startup aborted\n", FaultName(fault_code));
}

void TRACE_FreqDividerCheck(uint16_t adc_counts, uint16_t forced_idx)
{
    // Same band arithmetic as PFC_FreqSelect_Read(), duplicated rather than
    // shared because that function also consumes SW0 and returns a value the
    // caller is expected to act on. Here the result is purely informational,
    // so a read-only re-decode keeps the two uses from entangling.
    int16_t decoded = -1;
    for (uint8_t i = 0U; i < FREQ_SELECT_POSITIONS; i++)
    {
        uint16_t center = (uint16_t)(FREQ_BAND_OFFSET + ((uint16_t)i * FREQ_BAND_SPACING));
        uint16_t low  = (center > FREQ_BAND_HALF_WIDTH)
                            ? (uint16_t)(center - FREQ_BAND_HALF_WIDTH) : 0U;
        uint16_t high = (uint16_t)(center + FREQ_BAND_HALF_WIDTH);

        if ((adc_counts >= low) && (adc_counts <= high))
        {
            decoded = (int16_t)i;
            break;
        }
    }

    if (decoded < 0)
    {
        // Not a failure here - debug mode does not use this value - but it is
        // what would abort startup in a normal build, so say so plainly.
        TracePrintfB("freqdiv: %u counts = GUARD BAND (would fault a normal build)\n",
                     (unsigned int)adc_counts);
    }
    else
    {
        TracePrintfB("freqdiv: %u counts = idx %u (%u kHz)\n",
                     (unsigned int)adc_counts,
                     (unsigned int)decoded,
                     (unsigned int)(FREQ_BASE_KHZ
                                    + ((uint32_t)decoded * FREQ_STEP_KHZ)));
    }

    if ((decoded < 0) || ((uint16_t)decoded != forced_idx))
    {
        TracePrintfB("freqdiv: NOTE debug mode is forcing idx %u instead\n",
                     (unsigned int)forced_idx);
    }
}

// === Main loop: drain, format, pump ===

void TRACE_Service(void)
{
    uint8_t budget = PFC_TRACE_EVT_PER_SERVICE;

    while ((budget > 0U) && (evt_tail != evt_head))
    {
        // Backpressure rather than truncation: if there is not room for a whole
        // line, leave the record queued and go drain the UART instead. The
        // producer will start counting drops if this persists, which is the
        // signal that the trace is asking for more than the baud rate allows.
        if (TxFree() < PFC_TRACE_LINE_RESERVE)
        {
            break;
        }

        const trace_evt_t *ev = &evtq[evt_tail];

        // Every line below scrolls except TRACE_ID_TELEM, so wipe the live
        // status line first. Cheaper than it looks: StatusClear() is a no-op
        // unless a status line is actually on screen, which only happens in
        // RUNNING and DEBUG.
        if ((trace_id_t)ev->id != TRACE_ID_TELEM)
        {
            StatusClear();
        }

        switch ((trace_id_t)ev->id)
        {
            case TRACE_ID_STATE:
                if (ev->w[1] == (uint16_t)PFC_STATE_FAULT)
                {
                    TracePrintf("STATE %s -> %s (%s)\n",
                                StateName(ev->w[0]), StateName(ev->w[1]),
                                FaultName(ev->w[2]));
                }
                else
                {
                    TracePrintf("STATE %s -> %s\n",
                                StateName(ev->w[0]), StateName(ev->w[1]));
                }
                break;

            case TRACE_ID_PREBIAS_STEP:
                TracePrintf("  prebias step code=%4u ad1=%4u\n",
                            (unsigned int)ev->w[0], (unsigned int)ev->w[1]);
                break;

            case TRACE_ID_PREBIAS_CROSS:
                // inc is the 16.16 ramp increment per tick. Zero here is exactly
                // the stall that SOFT_START_TIMEOUT_TICKS backstops, so it is
                // printed rather than inferred.
                TracePrintf("  prebias CROSS code=%u ad1=%u -> start=%u inc=%u\n",
                            (unsigned int)ev->w[0], (unsigned int)ev->w[1],
                            (unsigned int)ev->w[2],
                            (unsigned int)(((uint32_t)ev->w[3] << 16) | ev->w[4]));
                break;

            case TRACE_ID_PREBIAS_TOP:
                TracePrintf("  prebias TOPPED OUT at code=%u ad1=%u\n",
                            (unsigned int)ev->w[0], (unsigned int)ev->w[1]);
                TracePrintf("  bus already >= target, OR DAC1->UREF->OPA1 chain dead\n");
                break;

            case TRACE_ID_SS:
                TracePrintf("  ss vref=%4u t=%4u\n",
                            (unsigned int)ev->w[0], (unsigned int)ev->w[1]);
                break;

            case TRACE_ID_SS_DONE:
                TracePrintf("  ss DONE vref=%u t=%u timeout=%u\n",
                            (unsigned int)ev->w[0], (unsigned int)ev->w[1],
                            (unsigned int)ev->w[2]);
                break;

            case TRACE_ID_TELEM:
#if PFC_TRACE_STATUS_LINE
                // CR first to get back to column 0, then the same text with no
                // newline, so the next sample lands on top of this one. The
                // field widths are fixed (all five values are bounded), so the
                // new text always covers the old and no erase is needed here -
                // that is only required before a scrolling line.
                SinkRing((uint8_t)'\r');
                status_count = 0U;
                TracePrintfStatus("RUN vavg=%4u verr=%4u " TELEM_W2_LABEL "=%4u ffwd=%5u duty=%5u",
                                  (unsigned int)ev->w[0], (unsigned int)ev->w[1],
                                  (unsigned int)ev->w[2], (unsigned int)ev->w[3],
                                  (unsigned int)ev->w[4]);
                status_len = (uint8_t)status_count;
#else
                TracePrintf("RUN vavg=%4u verr=%4u " TELEM_W2_LABEL "=%4u ffwd=%5u duty=%5u\n",
                            (unsigned int)ev->w[0], (unsigned int)ev->w[1],
                            (unsigned int)ev->w[2], (unsigned int)ev->w[3],
                            (unsigned int)ev->w[4]);
#endif
                break;

            default:
                TracePrintf("?? trace id %u\n", (unsigned int)ev->id);
                break;
        }

        evt_tail = (uint8_t)((evt_tail + 1U) & EVTQ_MASK);
        budget--;
    }

    // Report dropped events once the ring has room again. uint8_t subtraction
    // wraps correctly, so the count survives evt_drops rolling over.
    if ((evt_drops != evt_drops_reported) && (TxFree() >= PFC_TRACE_LINE_RESERVE))
    {
        uint8_t now = evt_drops;
        StatusClear();
        TracePrintf("!! trace dropped %u events\n",
                    (unsigned int)(uint8_t)(now - evt_drops_reported));
        evt_drops_reported = now;
    }

    // Pump. UART1_Write() blocks on a full FIFO, so readiness gates every write
    // and this loop always terminates without spinning.
    while ((tx_tail != tx_head) && UART1_IsTxReady())
    {
        UART1_Write(tx_buf[tx_tail]);
        tx_tail = (uint16_t)((tx_tail + 1U) & TXBUF_MASK);
    }
}

#endif // PFC_TRACE_LEVEL > 0
