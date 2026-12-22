#ifndef PFC_PARAMS_H
#define PFC_PARAMS_H

#include <stdint.h>

// === Debug Mode ===
// Set to 1 to bypass the state machine and park in PFC_STATE_DEBUG with the
// multiplier and PWM live, so DAC3 and the duty cycle can be exercised without
// soft-start, pre-bias or the fault states.
//
// What debug mode does NOT substitute any more: frequency select, dead time and
// the 1/VAVG^2 feedforward all read real hardware in every build, because those
// resistor dividers and the VAVG RC network are populated on the bench. Forcing
// them meant the dividers were never validated and the frequency fault path was
// never exercised. Holding SW0 (RC3) at reset still overrides the frequency to
// FREQ_DEBUG_INDEX - that lives in PFC_FreqSelect_Read(), not here.
//
// Still substituted in debug mode: the state machine is bypassed, Vref is parked
// at VREF_DAC_FINAL, the op amps follow PFC_OPAMP_FOLLOWER_MODE below, and
// PG1F1PCI2 is zeroed - so there is NO hardware overcurrent protection.
#define PFC_DEBUG_MODE              1U

// === Op-Amp Follower Mode (bench bring-up only) ===
// Puts OPA1 and OPA3 into unity-gain buffer mode so the signal path can be
// walked end to end before the real compensation networks exist on the board.
// Only has any effect when PFC_DEBUG_MODE is 1 - it is a bring-up aid, not a
// runtime option, and it must be 0 for any build that regulates anything.
//
// Deliberately NOT named PFC_DEBUG_* beyond the gate above: PFC_DEBUG_MODE
// already means "bypass the state machine and force test values", and two
// safety-relevant knobs with DEBUG in the name is a mix-up waiting to happen
// (same reasoning as PFC_TRACE_* - see docs/serial-trace.md).
//
// WHAT EACH AMP DOES IN THIS MODE
//   OPA1: UGE = 1 while REFEN stays 1, so the buffer follows the *internal*
//         UREF node, i.e. DAC1. RA2 therefore reads back VREF_DAC_FINAL.
//         That is useful on purpose: per the 2026-12-09 devlog the
//         DAC1 -> UREF -> OPA1(+) chain is otherwise unobservable (UREFCON
//         OUTSEL = 0, no pin), and a dead chain is indistinguishable from a
//         charged bus. This makes it directly measurable on a scope.
//         Consequence: verr is a CONSTANT, so the multiplier tracks IAC alone.
//   OPA3: UGE = 1 follows its (+) input on RB5. RB5 must be driven - a mid-rail
//         10k/10k divider is enough. Left floating, RA5 and therefore the duty
//         cycle are indeterminate.
#ifndef PFC_OPAMP_FOLLOWER_MODE
#define PFC_OPAMP_FOLLOWER_MODE     1U
#endif

// === Multiplier Output Scaling ===
// The "Scaler" block between the multiplier and DAC3 in
// docs/dspic-functional-blockdiagram-Buck-Boost.png was never implemented.
// Without it the current reference is structurally ~1000x too small to move
// DAC3: with the Q15 feedforward term, iac = verr = full scale and vavg at a
// nominal 1581 counts, (iac*verr >> 12) * inv_vavg_sq >> 15 lands at 3 counts
// out of a 205..3890 usable DAC window. The stage would command essentially
// zero current at every operating point.
//
// This shift restores the missing gain by shortening the final right shift:
//   current_ref = (temp * g_inv_vavg_sq) >> (15 - PFC_MULT_SCALE_SHIFT)
//
// Sized at the bench operating point (IAC a 0-2.0 V rectified sine = 0..2482
// counts, vavg 1581, verr pinned at VREF_DAC_FINAL by follower mode): shift 10
// gives a 0..2065 count swing on DAC3 - about half scale, leaving headroom for
// verr to rise above the follower-mode constant once the real error amplifier
// is wired. Shift 9 halves that, 11 would clip at the sine peak.
//
// PLACEHOLDER: this is a bench-derived number, not a design calculation. The
// real value depends on the current-sense gain and shunt, neither of which
// exists yet. Recompute from the measured Rsense/Zf before trusting it on
// hardware that can deliver current.
#define PFC_MULT_SCALE_SHIFT        10U
_Static_assert(PFC_MULT_SCALE_SHIFT <= 15U,
               "PFC_MULT_SCALE_SHIFT > 15 would make the final shift negative");

// === Serial Trace (Curiosity Nano CDC, UART1 TX on RC10) ===
// Program-flow trace to the on-board debugger's virtual COM port. Full message
// catalogue, terminal setup and the DTR gotcha: docs/serial-trace.md.
//
// Deliberately NOT named PFC_DEBUG_* - PFC_DEBUG_MODE above means "bypass the
// state machine and force test values", which is a far more dangerous switch.
// Two knobs with DEBUG in the name would be an easy and expensive mix-up.
//
//   0 = compiled out entirely (every call site becomes ((void)0))
//   1 = boot banner/summary, state transitions, faults
//   2 = adds telemetry, pre-bias sweep detail, soft-start ramp progress
//
// Guarded so a build can override it with -DPFC_TRACE_LEVEL=n without editing
// this file - which is how the level matrix in docs/serial-trace.md is checked.
#ifndef PFC_TRACE_LEVEL
#define PFC_TRACE_LEVEL             1U
#endif

// Baud rate is configured in MCC (115200), NOT here - one place only, so these
// cannot disagree. 115200 8N1 = 11.5 bytes per 1ms Timer2 tick of budget; see
// the bandwidth table in docs/serial-trace.md. Nothing may print every tick.
#define PFC_TRACE_TXBUF_SIZE        512U    // character ring, power of two
#define PFC_TRACE_EVTQ_SIZE         16U     // event records, power of two

// Formatting work done per TRACE_Service() call, so one pass through the main
// loop cannot be monopolised by a burst of queued events.
#define PFC_TRACE_EVT_PER_SERVICE   4U

// A line is only formatted when at least this much ring space is free, so the
// terminal never receives a half-line. Must exceed the longest single event's
// output plus a status-line erase: the worst case is TRACE_ID_PREBIAS_TOP's two
// lines (~101 bytes) preceded by a StatusClear() (~57), so 192 covers it with
// margin. Those two cannot currently coincide - leaving RUNNING always emits a
// STATE line first, which clears the status - but sizing the buffer so the
// argument is unnecessary is worth 64 bytes of a 512-byte ring.
#define PFC_TRACE_LINE_RESERVE      192U

// Verbose-only rates, derived from the Timer2 tick like every other timing
// constant here. Telemetry at 5 Hz is ~60 bytes/line = 0.3 bytes/ms.
#define PFC_TRACE_TELEM_TICKS       MS_TO_T2_TICKS(200)     // 5 Hz in RUNNING/DEBUG
#define PFC_TRACE_SS_TICKS          MS_TO_T2_TICKS(20)      // soft-start ramp samples

// Telemetry rendering.
//   1 = the RUN line rewrites itself in place using a bare CR, so the boot
//       banner and the state transitions stay on screen with one live line
//       updating below them. Needs a terminal at least 56 columns wide.
//   0 = one scrolling line per sample. At 5 Hz the banner is off a 24-line
//       terminal in ~3 s, so you need the terminal's scrollback to see it.
// Only steady-state telemetry is affected. The pre-bias sweep and soft-start
// ramp lines always scroll - those are sequences you read back, not values you
// watch, and they cannot coincide with telemetry anyway (it only runs in
// RUNNING/DEBUG).
//
// Guarded like PFC_TRACE_LEVEL so a build can override it with
// -DPFC_TRACE_STATUS_LINE=0 without editing this file.
#ifndef PFC_TRACE_STATUS_LINE
#define PFC_TRACE_STATUS_LINE       1U
#endif

// === System Clocks ===
#define FCY                         200000000UL
#define PWM_CLK                     400000000UL

// === ADC / DAC Scaling ===
#define ADC_BITS                    12U
#define ADC_MAX                     4095U
#define ADC_SHIFT                   12U         // For normalizing multiply products
#define DAC_MIN_VALUE               0x0CDU      // 205 - DAC output floor (5% of VDD)
#define DAC_MAX_VALUE               0xF32U      // 3890 - DAC output ceiling (95% of VDD)

// === Multiplier Scaling (Q15) ===
#define VAVG_SQ_NUMERATOR           32767U
#define VAVG_SQ_MIN                 256U

// === Voltage Thresholds (12-bit ADC counts, tune to actual divider ratios) ===
#define VAVG_BROWN_IN_THRESHOLD     750U
#define VAVG_BROWN_OUT_THRESHOLD    600U
// NOTE: ADC1 CH0 reads OPA1's *output* - an inverting, RC-compensated error
// signal, not Vout. Under that polarity a railed-high reading means Vout is far
// BELOW target, so this comparison behaves as an undervoltage trip labelled as
// overvoltage. Pre-existing and unverified since 2026-07-10; see the
// "OV detection polarity" section of docs/vref-softstart-prebias.md for the
// bench test that settles it. Deliberately left alone here.
#define VOUT_OV_THRESHOLD           3750U

// === Output Voltage Setpoint (DAC1 -> UREF -> OPA1(+)) ===
// OPA1's (+) input used to be hard-wired to AVDD/2. It is now driven by DAC1
// through UREF (UREFCON.INSEL = DAC1, AMP1CON1.REFEN = 1), so the regulated bus
// voltage is a software value and the state machine can ramp it.
//
// PLACEHOLDERS - measure the real divider and AVDD on the bench and retune.
// Chosen so VREF_DAC_FINAL lands near 2048, reproducing the AVDD/2 reference
// that was hard-wired to OPA1(+) before this change, i.e. this commit does not
// move the regulation point until these are updated to the real hardware.
#define VOUT_TARGET_MV              400000UL    // regulated bus voltage, mV
#define VOUT_DIV_UPPER_OHM          2400000UL   // divider top leg (bus side)
#define VOUT_DIV_LOWER_OHM          10000UL     // divider bottom leg (OPA1(-) side)
#define DAC_REF_MV                  3300UL      // AVDD = DAC full-scale reference

// Vfb at the target bus voltage = VOUT_TARGET_MV * LOWER / (UPPER + LOWER),
// and the DAC code that reproduces it = Vfb * 4096 / DAC_REF_MV.
// Both are compile-time constant, so the 64-bit intermediate costs nothing at
// runtime. It is needed: the naive 32-bit ordering overflows, as
// 400000 * 10000 = 4e9 is above UINT32_MAX.
#define VOUT_FB_MV_AT_TARGET \
    ((unsigned long long)VOUT_TARGET_MV * VOUT_DIV_LOWER_OHM \
        / ((unsigned long long)VOUT_DIV_UPPER_OHM + VOUT_DIV_LOWER_OHM))
#define VREF_DAC_FINAL \
    ((uint16_t)(VOUT_FB_MV_AT_TARGET * 4096ULL / DAC_REF_MV))

// Catches an inconsistent divider / target / AVDD entry at build time rather
// than as a silently wrong regulation point on the bench.
_Static_assert(VREF_DAC_FINAL >= DAC_MIN_VALUE && VREF_DAC_FINAL <= DAC_MAX_VALUE,
               "VREF_DAC_FINAL outside the DAC's guaranteed-proportional range "
               "- check VOUT_TARGET_MV / VOUT_DIV_*_OHM / DAC_REF_MV");

// ===========================================================================
// TEMPORARY - A1 SILICON DAC OUTPUT OFFSET.  DELETE FOR A2 SILICON.
// ===========================================================================
// Rev A1 silicon does not reproduce the bottom of the DAC output range, so the
// current reference written to DAC3 is lifted by a fixed ~500 mV to keep the
// whole working range inside the region the part actually honours. Note the DAC
// is only specified as proportional from DAC_MIN_VALUE (205) to DAC_MAX_VALUE
// (3890) even on good silicon, and the multiplier legitimately commands values
// below 205 at low demand - the erratum makes that region worse, not merely
// out of spec.
//
// Applied in _AD2CH0Interrupt() (pfc_isr.c) as one unconditional add ahead of
// the existing DAC_MAX_VALUE clamp. DAC1 is deliberately NOT offset: it drives
// UREF -> OPA1(+), so an offset there would move the regulation point and would
// also weaken the pre-bias sweep's "start below the bus" property.
//
// CONSEQUENCES, accepted for bring-up only:
//   - Zero current demand no longer produces zero on DAC3, it produces this
//     offset. On a stage that can actually deliver current that is a standing
//     demand - which is the main reason this must not ship.
//   - DAC3 also sets CMP3's trip threshold (DAC3CMP INPSEL = CMP3C/RA6,
//     INNSEL = CMPFN), so the overcurrent trip point rises by the same amount.
//     That direction is fail-safe - less sensitive, not more - but the
//     threshold is offset for as long as this is in place.
//   - Headroom is adequate at the present bench scaling: with
//     PFC_MULT_SCALE_SHIFT = 10 the peak lands near 2686 of 3890.
#define DAC3_A1_ERRATA_OFFSET_MV    500U
#define DAC3_A1_ERRATA_OFFSET \
    ((uint16_t)(((uint32_t)DAC3_A1_ERRATA_OFFSET_MV * 4096UL) / DAC_REF_MV))

// Useless if it does not clear the proportional floor, and dangerous if it eats
// the usable range. Both bounds are checked so a careless edit to the millivolt
// value fails the build instead of quietly producing a clamped DAC.
_Static_assert(DAC3_A1_ERRATA_OFFSET > DAC_MIN_VALUE,
               "DAC3_A1_ERRATA_OFFSET_MV does not clear the DAC's proportional "
               "floor (DAC_MIN_VALUE) - the offset would not achieve anything");
_Static_assert(DAC3_A1_ERRATA_OFFSET < (DAC_MAX_VALUE / 2U),
               "DAC3_A1_ERRATA_OFFSET_MV eats more than half the DAC range - "
               "the current reference would spend most of its time clamped");
// ===========================================================================

// === Scheduler Tick Rates ===
// Timer1 (10us / 100 kHz): ADC software triggers + VAVG capture only - no counters.
// Timer2 (1ms  / 1 kHz):   state machine, 1/VAVG^2 feedforward, heartbeat.
// Timer peripheral clock is 100 MHz, so period = (PRn + 1) / 100 MHz:
//   PR1 = 999 -> 10us, PR2 = 99999 -> 1ms   (both set in MCC, not here)
#define TMR1_TICK_US                10U
#define TMR2_TICK_US                1000U
#define MS_TO_T2_TICKS(ms)          ((uint32_t)(ms) * 1000UL / TMR2_TICK_US)

// === Timing (1ms ticks @ 1kHz Timer2) ===
// NOTE: before the Timer2 split these were sized for a 40us tick while Timer1 was
// actually running at 25us, so every timeout was 0.625x its label. The values below
// are the real durations.
#define BROWN_IN_TIME_TICKS         MS_TO_T2_TICKS(600)     // 600ms
#define BROWN_OUT_TIME_TICKS        MS_TO_T2_TICKS(30)      // 30ms
#define RELAY_SETTLE_TICKS          MS_TO_T2_TICKS(50)      // 50ms
#define SOFT_START_TICKS            MS_TO_T2_TICKS(200)     // 200ms
#define OV_DEBOUNCE_TICKS           MS_TO_T2_TICKS(3)       // 3ms (3 consecutive samples)
#define FAULT_COOLDOWN_TICKS        MS_TO_T2_TICKS(5000)    // 5s

// === Duty Cycle Limits ===
#define DUTY_MAX_PERCENT            95U
#define DUTY_MIN_DEFAULT            0U
#define DUTY_HEADROOM_COUNTS        200U

// === Pre-Bias Detection ===
// Runs with PWM off, before soft-start. OPA1 is an inverting amp, so while the
// output-bulk divider sits above the setpoint its output is pinned at its low
// rail; it swings up once the swept setpoint overtakes the real bus voltage.
// That crossing is the pre-charge level expressed in DAC counts.
// Worst-case sweep time = (VREF_DAC_FINAL / STEP) * SETTLE_TICKS, so with the
// values below and VREF_DAC_FINAL ~2060 that is 33 steps * 10ms = ~330ms.
#define PREBIAS_SWEEP_STEP          64U     // DAC counts per step
#define PREBIAS_SETTLE_TICKS        MS_TO_T2_TICKS(10)  // per step; must exceed OPA1
                                            // comp-network settling or the sweep
                                            // outruns the amp and OVERestimates
#define PREBIAS_BACKOFF_STEPS       1U      // back off after the crossing, so the
                                            // result always errs low (safe side)

// PREBIAS_RAIL_EXIT_COUNTS is the one constant here that needs a real bench
// measurement: OPA1's low rail is not 0V. Read AD1CH0DATA with the setpoint at 0
// and the bus charged, then set this to roughly 2-3x that reading.
// Err LOW. Too low exits the sweep early -> setpoint below the real Vout -> zero
// demand, which is safe. Too high exits late -> setpoint above Vout -> a current
// demand step the instant PWM is enabled.
#define PREBIAS_RAIL_EXIT_COUNTS    400U    // ADC1 counts meaning "off the low rail"

// === Soft-Start ===
// The duty-cycle clamp no longer ramps - the Vref ramp owns soft-start, since it
// controls where the loop is regulating to rather than just how hard it may
// push. SOFT_START_TICKS below is the Vref ramp duration.
// A 16.16 accumulator is used instead of a flat integer step so the duration is
// exact from any start point: the pre-bias level varies run to run, and the old
// flat-step duty ramp truncated (see docs-not-tracked/timer2-slow-task-migration.md
// section 5, where the 500 kHz case stretched 200ms -> ~250ms).
#define VREF_RAMP_FRAC_BITS         16U

// Backstop on the ramp. vref_ramp_inc is an integer division, so a pre-bias
// detected very close to VREF_DAC_FINAL - or PREBIAS_BACKOFF_STEPS set to 0 -
// can make it 0 and strand SOFT_START forever with PWM live and the duty clamp
// already at maximum. On expiry the setpoint snaps to final and the state
// machine moves on. Reaching this means the ramp arithmetic needs a look.
#define SOFT_START_TIMEOUT_TICKS    (SOFT_START_TICKS * 2UL)

// === Frequency Selection ===
// 12-bit ADC range (0-4095) divided into 20 positions
// Band spacing = 4096/20 = 204.8 ~ 205 counts
// Valid band: center +/- 75 counts (accommodates 1% R tolerance + ADC error)
// Guard band: 55 counts between valid regions
#define FREQ_SELECT_POSITIONS       20U
#define FREQ_BAND_HALF_WIDTH        75U
#define FREQ_BAND_SPACING           205U
#define FREQ_BAND_OFFSET            102U
#define FREQ_BASE_KHZ               25U
#define FREQ_STEP_KHZ               25U
// SW0 (RC3) held at reset overrides the divider to this index - the escape
// hatch for a suspect or out-of-band divider. No longer tied to PFC_DEBUG_MODE,
// which reads the real divider like every other build.
#define FREQ_DEBUG_INDEX            3U          // index into pg1per_table, 3 = 100 kHz

// === Dead-Time Selection ===
// Two resistor dividers select dead time independently: ADC4 CH2 sets PWM1,
// ADC4 CH3 sets PWM5. 10 positions in 10ns steps, read once at startup.
// Band 0 (lowest voltage) = 100ns down to band 9 (highest) = 10ns, so a divider
// that fails low or shorts gives the largest (safest) dead time.
// 12-bit ADC range (0-4095) divided into 10 positions
// Band spacing = 4096/10 = 409.6 ~ 410 counts
// Valid band: center +/- 150 counts, leaving a 110 count guard band between
#define DT_SELECT_POSITIONS         10U
#define DT_BAND_HALF_WIDTH          150U
#define DT_BAND_SPACING             410U
#define DT_BAND_OFFSET              205U

// PGxDT DTH/DTL are in the same fine-edge format as PER/DC: the low 4 bits are
// the high-resolution fraction and read as 0 while HREN = 0. At a 400 MHz PWM
// clock that is 16 counts per 2.5ns tick = 64 counts per 10ns step, so every
// step in the range is an exact whole number of PWM clocks (no rounding error).
#define DT_COUNTS_PER_STEP          64U     // 10ns in PGxDT register units
#define DT_COUNTS_DEFAULT           640U    // 100ns - used in debug mode and on
                                            // an out-of-band divider reading

// === Feedforward Update Rate ===
// 1/VAVG^2 is recomputed once per Timer2 tick (1 kHz). No decimation counter is
// needed - the 1ms tick is already the intended update rate.

// === Heartbeat LED ===
#define HEARTBEAT_PERIOD_TICKS      MS_TO_T2_TICKS(500)     // Toggle every 500ms (1 Hz blink)

// PWM period lookup table (integer counts at 400 MHz, before << 4 shift)
// PG1PER = (400_000_000 / freq_hz - 1) for each frequency step
// Index 0 = 25 kHz, Index 19 = 500 kHz
static const uint16_t pg1per_table[FREQ_SELECT_POSITIONS] = {
    15999U,     //  25 kHz: 400M/25k - 1
    7999U,      //  50 kHz: 400M/50k - 1
    5332U,      //  75 kHz: 400M/75k - 1 (75.006 kHz actual)
    3999U,      // 100 kHz: 400M/100k - 1
    3199U,      // 125 kHz: 400M/125k - 1
    2666U,      // 150 kHz: 400M/150k - 1 (150.02 kHz actual)
    2284U,      // 175 kHz: 400M/175k - 1 (175.04 kHz actual)
    1999U,      // 200 kHz: 400M/200k - 1
    1777U,      // 225 kHz: 400M/225k - 1 (225.03 kHz actual)
    1599U,      // 250 kHz: 400M/250k - 1
    1453U,      // 275 kHz: 400M/275k - 1 (275.29 kHz actual)
    1332U,      // 300 kHz: 400M/300k - 1 (300.08 kHz actual)
    1230U,      // 325 kHz: 400M/325k - 1 (325.02 kHz actual)
    1142U,      // 350 kHz: 400M/350k - 1 (350.09 kHz actual)
    1066U,      // 375 kHz: 400M/375k - 1 (375.12 kHz actual)
    999U,       // 400 kHz: 400M/400k - 1
    940U,       // 425 kHz: 400M/425k - 1 (425.17 kHz actual)
    888U,       // 450 kHz: 400M/450k - 1 (450.05 kHz actual)
    841U,       // 475 kHz: 400M/475k - 1 (475.30 kHz actual)
    799U        // 500 kHz: 400M/500k - 1
};

#endif // PFC_PARAMS_H
