#ifndef PFC_TRACE_H
#define PFC_TRACE_H

#include <stdint.h>
#include "pfc_params.h"

// Serial program-flow trace over the Curiosity Nano's on-board debugger CDC
// (virtual COM port). UART1 TX on RC10; see docs/serial-trace.md.
//
// Two-stage by design, because the producer is the 1 kHz Timer2 ISR and the
// MCC UART driver is polling-only with a blocking UART1_Write():
//
//   ISR side    TRACE_EVT()/TRACE_EVT_V()  -> fixed-size record into an SPSC
//                                             queue. No formatting, no divide,
//                                             no blocking, no interrupts off.
//   Main loop   TRACE_Service()            -> formats queued records into a
//                                             character ring and feeds the UART
//                                             only while UART1_IsTxReady().
//
// Nothing here ever disables interrupts, so the 10us Timer1 tick is untouched.
//
// Everything collapses to ((void)0) at PFC_TRACE_LEVEL 0, and the verbose-only
// call sites collapse at level 1, so their format strings cost no flash either.

// Event ids. The payload meaning is per-id; see TRACE_Service() in pfc_trace.c,
// which owns the one format string for each.
typedef enum {
    TRACE_ID_STATE = 0,         // w0 = from state, w1 = to state, w2 = fault code
    TRACE_ID_PREBIAS_STEP,      // w0 = swept DAC code, w1 = AD1CH0DATA
    TRACE_ID_PREBIAS_CROSS,     // w0 = sweep code at crossing, w1 = AD1CH0DATA,
                                // w2 = start code, w3/w4 = ramp inc hi/lo (16.16)
    TRACE_ID_PREBIAS_TOP,       // w0 = VREF_DAC_FINAL, w1 = AD1CH0DATA
    TRACE_ID_SS,                // w0 = g_vref_dac, w1 = state_counter
    TRACE_ID_SS_DONE,           // w0 = g_vref_dac, w1 = state_counter,
                                // w2 = 1 if the timeout backstop ended the ramp
    TRACE_ID_TELEM              // w0 = vavg, w1 = verr, w2 = vref, w3 = ffwd, w4 = duty
} trace_id_t;

// Telemetry is normally a verbose-level feature. PFC_DEBUG_MODE bypasses the
// state machine entirely (it parks in PFC_STATE_DEBUG), so there are no state
// transitions to trace and the telemetry line is the only thing that makes a
// bench session observable - enable it at level 1 too in that case.
#if (PFC_TRACE_LEVEL >= 2) || ((PFC_TRACE_LEVEL >= 1) && PFC_DEBUG_MODE)
  #define PFC_TRACE_TELEM       1
#else
  #define PFC_TRACE_TELEM       0
#endif

#if PFC_TRACE_LEVEL > 0

// --- Boot-time output: blocking, bypasses the ring ---
// Safe only before the converter is live. Spinning on UART1_IsTxReady() means
// the banner is guaranteed delivered and its length is not bounded by the ring.
void TRACE_Banner(void);
void TRACE_InitSummary(uint16_t freq_idx, uint16_t period_int,
                       uint16_t dt1, uint16_t dt5, uint16_t vref_final);
void TRACE_InitFault(uint16_t fault_code);

// Debug-mode only: report what the RB10 frequency divider actually reads, and
// which band it decodes to, alongside the index debug mode forced instead.
// Lets a bench session validate the divider without handing it control.
void TRACE_FreqDividerCheck(uint16_t adc_counts, uint16_t forced_idx);

// --- Main loop: drain the event queue, format, feed the UART. Never blocks. ---
void TRACE_Service(void);

// --- ISR side: enqueue one record. Never blocks, never formats. ---
void TRACE_Event(uint8_t id, uint16_t w0, uint16_t w1,
                 uint16_t w2, uint16_t w3, uint16_t w4);

#define TRACE_EVT(...)                      TRACE_Event(__VA_ARGS__)

#else   // PFC_TRACE_LEVEL == 0

#define TRACE_Banner()                      ((void)0)
#define TRACE_InitSummary(a_,b_,c_,d_,e_)   ((void)0)
#define TRACE_InitFault(c_)                 ((void)0)
#define TRACE_FreqDividerCheck(a_,f_)       ((void)0)
#define TRACE_Service()                     ((void)0)
#define TRACE_EVT(...)                      ((void)0)

#endif

// Verbose-only events: pre-bias sweep detail and soft-start ramp progress.
#if PFC_TRACE_LEVEL >= 2
#define TRACE_EVT_V(...)                    TRACE_Event(__VA_ARGS__)
#else
#define TRACE_EVT_V(...)                    ((void)0)
#endif

// Telemetry pacing. Lives on the ISR side so the five sampled values are
// coherent with each other rather than smeared across a main-loop pass.
#if PFC_TRACE_TELEM
void TRACE_TelemTick(void);
#define TRACE_TELEM_TICK()                  TRACE_TelemTick()
#else
#define TRACE_TELEM_TICK()                  ((void)0)
#endif

#endif // PFC_TRACE_H
