#include <xc.h>
#include "pfc_app.h"
#include "pfc_params.h"
#include "pfc_trace.h"
#include "mcc_generated_files/system/pins.h"
#include "mcc_generated_files/cmp/cmp1.h"
#include "mcc_generated_files/cmp/cmp3.h"
#include "mcc_generated_files/opa/opa1.h"
#include "mcc_generated_files/opa/opa3.h"

// === Shared Variables ===
volatile uint16_t g_inv_vavg_sq   = 0U;
volatile uint8_t  g_pfc_running   = 0U;
volatile uint16_t g_pg1per_cached = 0U;
volatile uint16_t g_duty_max_int  = 0U;
volatile uint16_t g_duty_min_int  = 0U;
volatile uint16_t g_vavg_raw      = 0U;

volatile pfc_state_t      g_pfc_state  = PFC_STATE_INIT;
volatile pfc_fault_code_t g_fault_code = PFC_FAULT_NONE;

volatile uint16_t g_vref_dac       = 0U;
volatile uint16_t g_prebias_code   = 0U;
volatile uint8_t  g_prebias_topped = 0U;

// === Local State ===
static uint32_t state_counter     = 0U;
static uint16_t brown_in_count    = 0U;
static uint16_t brown_out_count   = 0U;
static uint16_t ov_count          = 0U;
static uint16_t duty_max_target   = 0U;
static uint16_t heartbeat_counter = 0U;

// Pre-bias sweep: current swept DAC code, and the per-step settle countdown.
static uint16_t prebias_sweep     = 0U;
static uint16_t prebias_settle    = 0U;

// Vref soft-start ramp, 16.16 fixed point. vref_ramp_inc is recomputed on every
// entry to SOFT_START because the start point (g_prebias_code) varies run to run.
static uint32_t vref_ramp_acc     = 0U;
static uint32_t vref_ramp_inc     = 0U;

#if PFC_TRACE_LEVEL >= 2
// Decimates the soft-start ramp trace. The ramp is 200 ticks; sampling every
// tick would be 200 lines in 200ms, which the 115200 link cannot carry.
static uint16_t trace_ss_count    = 0U;
#endif

// === Forward Declarations ===
static int8_t PFC_FreqSelect_Read(void);
static void   PFC_EnterFault(pfc_fault_code_t code);
static void   PFC_Vref_Set(uint16_t code);
static void   PFC_PwmEnable(void);
#if !PFC_DEBUG_MODE
static uint16_t PFC_DeadTime_Decode(uint16_t adc_val);
#endif

// === Output Voltage Setpoint ===
// Writes the OPA1 reference via DAC1 -> UREF. Uses the generated
// CMP1_DACDataWrite() rather than poking DAC1DATbits directly, because it also
// waits out DAC1CONbits.UPDATE. That spin is bounded to a few DAC clocks, which
// is fine in the 1 kHz Timer2 tick where every caller below lives - unlike the
// 100 kHz ADC2 ISR, which is why the DAC3 write in pfc_isr.c stays a bare
// register write.
static void PFC_Vref_Set(uint16_t code)
{
    // Clamp so no path can command a setpoint above the regulation target.
    if (code > VREF_DAC_FINAL)
    {
        code = VREF_DAC_FINAL;
    }

    g_vref_dac = code;
    CMP1_DACDataWrite(code);
}

// === PWM Enable ===
// Clears the output overrides on both generators and starts them. Shared by the
// PREBIAS exit paths (both SOFT_START and the topped-out jump to RUNNING), which
// is why it moved out of the RELAY_WAIT transition it used to be inlined in.
static void PFC_PwmEnable(void)
{
    PG1IOCON2bits.OVRDAT = 0U;
    PG1IOCON2bits.OVRENH = 0U;
    PG1IOCON2bits.OVRENL = 0U;
    PG5IOCON2bits.OVRDAT = 0U;
    PG5IOCON2bits.OVRENH = 0U;
    PG5IOCON2bits.OVRENL = 0U;

    // The duty clamp is no longer a soft-start mechanism - the Vref ramp owns
    // that - so it goes straight to its final limit.
    g_duty_max_int = duty_max_target;

    // PG5 takes its start-of-cycle from PG1's trigger output (PG5CON SOCS = PG1,
    // PG1EVT1 PGTRGSEL = EOC), so it must be armed before PG1's first EOC.
    PG5CONbits.ON = 1U;
    PG1CONbits.ON = 1U;
    g_pfc_running = 1U;
}

// === Frequency Selection ===
static int8_t PFC_FreqSelect_Read(void)
{
    // If switch SW0 is held at startup, override to debug frequency
    if (SW0_RC3_GetValue() == 0U)
    {
        return (int8_t)FREQ_DEBUG_INDEX;
    }

    AD4SWTRGbits.CH1TRG = 1U;
    while (!AD4STATbits.CH1RDY) { }
    uint16_t adc_val = (uint16_t)AD4CH1DATA;

    for (uint8_t i = 0U; i < FREQ_SELECT_POSITIONS; i++)
    {
        uint16_t center = FREQ_BAND_OFFSET + (uint16_t)i * FREQ_BAND_SPACING;
        uint16_t low  = (center > FREQ_BAND_HALF_WIDTH) ? (center - FREQ_BAND_HALF_WIDTH) : 0U;
        uint16_t high = center + FREQ_BAND_HALF_WIDTH;

        if (adc_val >= low && adc_val <= high)
        {
            return (int8_t)i;
        }
    }

    return -1;
}

// === Dead-Time Selection ===
#if !PFC_DEBUG_MODE
// Maps a dead-time divider reading to a PGxDT register value.
// Band 0 (lowest voltage) = 100ns, band 9 = 10ns. A reading that falls in a
// guard band between positions returns the 100ns default rather than faulting,
// so a miswired or out-of-tolerance divider degrades to the safest dead time.
static uint16_t PFC_DeadTime_Decode(uint16_t adc_val)
{
    for (uint8_t i = 0U; i < DT_SELECT_POSITIONS; i++)
    {
        uint16_t center = DT_BAND_OFFSET + (uint16_t)i * DT_BAND_SPACING;
        uint16_t low  = (center > DT_BAND_HALF_WIDTH) ? (center - DT_BAND_HALF_WIDTH) : 0U;
        uint16_t high = center + DT_BAND_HALF_WIDTH;

        // Extend the two end bands to the rails. Band 9's window would otherwise
        // stop at 4045, so a divider sitting near VDD would miss it and revert to
        // the 100ns default - the opposite end of the range from the 10ns asked for.
        if (i == 0U)
        {
            low = 0U;
        }
        else if (i == (DT_SELECT_POSITIONS - 1U))
        {
            high = ADC_MAX;
        }

        if (adc_val >= low && adc_val <= high)
        {
            // Descending: band 0 -> 10 steps (100ns), band 9 -> 1 step (10ns)
            return (uint16_t)((DT_SELECT_POSITIONS - i) * DT_COUNTS_PER_STEP);
        }
    }

    return DT_COUNTS_DEFAULT;
}
#endif

// === Initialization ===
void PFC_App_Init(void)
{
    // The trace is TX-only, so the receiver is switched off here. RC11 *is* wired
    // up - U1RX is mapped to it and its pull-up is enabled (PINS_Initialize sets
    // RPINR13.U1RXR = 44 and CNPUC bit 11), so the line idles high rather than
    // floating. Only the receiver itself is disabled.
    //
    // Why bother: nothing drains the RX FIFO. The debugger's CDC bridges whatever
    // is typed in the terminal, so with RXEN set the 8-deep FIFO would fill and
    // latch RXFOIF, making UART1_ErrorGet() report permanent overruns - dead
    // state that lies about the health of the link. Transmission is unaffected
    // either way (UART1_IsTxReady() reads only TXBF and TXEN), and the data sheet
    // is explicit that unused pin-selectable peripherals should be disabled.
    //
    // THIS LINE IS NOT REDUNDANT, do not delete it as cleanup. RXEN = 1 is
    // hardcoded at the end of UART1_Initialize() and cannot be switched off in
    // MCC: the generator's template line is a bare `${rxEnableBit} = 1;` with no
    // conditional around it. MCC's own RXEN setting only feeds the U1CON register
    // word - where it correctly resolves to 0 - and the template then overrides
    // it. There is no checkbox to look for, and regeneration will bring it back.
    //
    // To add a command interface later: set RXEN = 1 here instead and poll
    // UART1_IsRxReady() from TRACE_Service(). No MCC round trip needed, since the
    // pin is already mapped.
    U1CONbits.RXEN = 0U;

    // Blocking, and deliberately first: SYSTEM_Initialize() has already set up
    // UART1 and enabled interrupts, so the banner is the earliest thing that can
    // prove the CDC link works. Nothing is switching yet.
    TRACE_Banner();

    PG1CONbits.ON = 0U;
    PG5CONbits.ON = 0U;
    g_pfc_running = 0U;

    // DACCTRL1's INL/DNL trim and RREN are shared across the whole DAC module,
    // so this one call calibrates DAC1 as well as DAC3. CMP1_Calibrate() would
    // write the identical bits - do not add a second call.
    CMP3_Calibrate();

    // MCC leaves DAC1DAT at its 205-count (~5% of VDD) default, which is a live
    // setpoint on OPA1(+) before any of the code below runs. Zero it first.
    PFC_Vref_Set(0U);

#if PFC_DEBUG_MODE
    int8_t freq_index = (int8_t)FREQ_DEBUG_INDEX;

    // Debug mode forces the frequency, so the RB10 divider is never consulted
    // and a miswired or mis-valued one would go unnoticed. Read it anyway and
    // report both numbers: the decode is a pure function of the ADC result, so
    // this observes the divider without letting it change any behaviour.
    // PFC_FreqSelect_Read() also consumes SW0, which is why it is not reused.
    AD4SWTRGbits.CH1TRG = 1U;
    while (!AD4STATbits.CH1RDY) { }
    TRACE_FreqDividerCheck((uint16_t)AD4CH1DATA, (uint16_t)freq_index);
#else
    int8_t freq_index = PFC_FreqSelect_Read();

    if (freq_index < 0)
    {
        g_pfc_state = PFC_STATE_FAULT;
        g_fault_code = PFC_FAULT_FREQ_SELECT;
        // Blocking, not queued: this path returns immediately and the FAULT case
        // in the tick does nothing but count down, so there is no later event to
        // ride on - and this is the one startup failure a terminal must show.
        TRACE_InitFault((uint16_t)PFC_FAULT_FREQ_SELECT);
        return;
    }
#endif

    uint16_t period_int = pg1per_table[freq_index];
    uint32_t period_reg = (uint32_t)period_int << 4;

    // PG1 and PG5 both have MPERSEL set (see PWM_Initialize), so the period comes
    // from the master period register and their timebases stay synchronized.
    // PG1PER/PG5PER are ignored while MPERSEL = 1.
    MPER = period_reg & 0x000FFFF0UL;
    g_pg1per_cached = period_int;

    // ADC trigger at ~50% of period for mid-inductor-current sampling
    uint32_t trig_point = (period_reg >> 1) & 0x000FFFF0UL;
    PG1TRIGA = trig_point;

    // Dead time, set independently per generator from its own resistor divider.
    // Debug mode skips the reads and uses the 100ns default.
#if PFC_DEBUG_MODE
    uint16_t dt_pwm1 = DT_COUNTS_DEFAULT;
    uint16_t dt_pwm5 = DT_COUNTS_DEFAULT;
#else
    AD4SWTRGbits.CH2TRG = 1U;
    while (!AD4STATbits.CH2RDY) { }
    uint16_t dt_pwm1 = PFC_DeadTime_Decode((uint16_t)AD4CH2DATA);

    AD4SWTRGbits.CH3TRG = 1U;
    while (!AD4STATbits.CH3RDY) { }
    uint16_t dt_pwm5 = PFC_DeadTime_Decode((uint16_t)AD4CH3DATA);
#endif

    // DTH and DTL get the same value: symmetric dead time on both edges.
    // Written while both generators are off, so PGxSTAT.UPDATE is clear.
    PG1DT = ((uint32_t)dt_pwm1 << 16) | (uint32_t)dt_pwm1;
    PG5DT = ((uint32_t)dt_pwm5 << 16) | (uint32_t)dt_pwm5;

    // Duty cycle limits. g_duty_max_int stays at 0 until PFC_PwmEnable() raises
    // it to duty_max_target - it no longer ramps, the Vref ramp owns soft-start.
    duty_max_target = period_int - DUTY_HEADROOM_COUNTS;
    g_duty_min_int = DUTY_MIN_DEFAULT;
    g_duty_max_int = 0U;

    // UREFCON.OUTSEL is deliberately left at 0 (no pin output) by UREF_Initialize().
    //
    // There used to be a `UREFCONbits.OUTSEL = 1U;` here: rev A1 silicon has an
    // errata where the DACOUT function (DAC on a pin) does not work, so DAC3 was
    // routed out through UREF as a workaround to scope the current reference on
    // the nano dev board. That no longer applies - UREFCON.INSEL moved from DAC3
    // to DAC1, so the pin would publish the *voltage setpoint* and load the
    // reference node feeding OPA1(+), not show DAC3 at all.
    //
    // DAC3 pin observability is therefore gone until A2 silicon. To watch the
    // setpoint instead, read UREF back through a spare ADC channel - every ADC
    // core exposes it as ADnAN7 ("Uref Input") - or watch g_vref_dac.


    // MCC REGENERATION GUARD - not redundant, do not delete as cleanup.
    // All four ADC4 channels are software-triggered (TRG1SRC = 1). MCC's
    // generated adc4.c currently gets this right, but it has silently shipped
    // TRG1SRC = 0 before: the 2026-07-22 devlog records exactly that for CH0,
    // and the fixup added then was later removed once MCC's output looked
    // correct - leaving no guard at all. The failure mode is the nastiest kind:
    // AD4CH0 is VAVG, so a zeroed trigger means g_vavg_raw never leaves 0, the
    // state machine sits in STANDBY forever waiting for brown-in, and there is
    // no fault and no trace line to point at it. Four register writes are
    // cheaper than rediscovering that.
    AD4CH0CON1bits.TRG1SRC = 1U;    // VAVG        (AD4AN2 / RB7)
    AD4CH1CON1bits.TRG1SRC = 1U;    // freq select (AD4AN4 / RB10)
    AD4CH2CON1bits.TRG1SRC = 1U;    // dead time 1 (AD4AN0 / RB4)
    AD4CH3CON1bits.TRG1SRC = 1U;    // dead time 5 (AD4AN1 / RB6)

    // Prime ADC4 CH0 pipeline
    AD4SWTRGbits.CH0TRG = 1U;

    // Blocking, and the last thing before either branch starts the PWM - so the
    // resistor-divider reads above are on the terminal before anything switches.
    TRACE_InitSummary((uint16_t)freq_index, period_int, dt_pwm1, dt_pwm5,
                      (uint16_t)VREF_DAC_FINAL);

#if PFC_DEBUG_MODE
    // Debug mode: bypass state machine, enable multiplier immediately
    // PWM timebase runs to trigger ADC1/2/3, but output is forced low
#if PFC_OPAMP_FOLLOWER_MODE
    // Bench bring-up: both amps become unity-gain buffers so the signal path is
    // walkable before the real compensation networks exist. See the long note
    // above PFC_OPAMP_FOLLOWER_MODE in pfc_params.h for what each one follows.
    //
    // OPA1 stays ENABLED here (unlike the non-follower path below, which
    // disables it): with UGE = 1 and REFEN still 1 it buffers the internal UREF
    // node onto RA2, which is the only way to see the DAC1 -> UREF -> OPA1(+)
    // chain on a pin. Leaving it enabled is the entire point - a disabled amp
    // leaves RA2 undriven and the datasheet does not say what it reads then.
    OPA1_UnityGainEnable(true);
    OPA3_UnityGainEnable(true);
#else
    OPA1_Disable();
    OPA3_UnityGainEnable(true);
#endif
    // Park the reference at the final setpoint. In follower mode that value is
    // what OPA1 buffers onto RA2, so it is directly measurable. In the
    // non-follower path OPA1 is disabled and the reference has no effect on any
    // loop - parking it still makes the chain measurable by reading UREF back on
    // a spare ADC channel as ADnAN7, without running the state machine.
    PFC_Vref_Set(VREF_DAC_FINAL);
    g_pfc_running = 1U;
    g_pfc_state = PFC_STATE_DEBUG;
    // The state machine hook only sees transitions made inside the tick, so the
    // handoff out of INIT is logged explicitly here and in the #else below.
    TRACE_EVT((uint8_t)TRACE_ID_STATE, (uint16_t)PFC_STATE_INIT,
              (uint16_t)PFC_STATE_DEBUG, 0U, 0U, 0U);
    // Debug mode compiles the 1/VAVG^2 computation out of TMR2_TimeoutCallback
    // entirely, so the feedforward stays at this fixed unity gain for the whole run.
    g_inv_vavg_sq = VAVG_SQ_NUMERATOR;
    g_duty_max_int = duty_max_target;
    PG1F1PCI2 = 0x0UL;
    PG1IOCON2bits.OVRDAT = 0U;
    PG1IOCON2bits.OVRENH = 0U;          // Allow PWM output (test duty from ADC3 input)
    PG1IOCON2bits.OVRENL = 0U;
    PG5IOCON2bits.OVRDAT = 0U;
    PG5IOCON2bits.OVRENH = 0U;
    PG5IOCON2bits.OVRENL = 0U;
    PG1STATbits.UPDREQ = 1U;            // Latch buffered PER/TRIGA/DC into active registers
    PG5STATbits.UPDREQ = 1U;
    // PG5 takes its start-of-cycle from PG1's trigger output (PG5CON SOCS = PG1,
    // PG1EVT1 PGTRGSEL = EOC), so it must be armed before PG1's first EOC.
    PG5CONbits.ON = 1U;                 // Waits for PG1 EOC; same period (MPER) and duty
    PG1CONbits.ON = 1U;                 // Start PWM timebase (triggers ADCs)
#else
    g_pfc_state = PFC_STATE_STANDBY;
    state_counter = 0U;
    brown_in_count = 0U;
    TRACE_EVT((uint8_t)TRACE_ID_STATE, (uint16_t)PFC_STATE_INIT,
              (uint16_t)PFC_STATE_STANDBY, 0U, 0U, 0U);
#endif
}

// === Fault Entry ===
static void PFC_EnterFault(pfc_fault_code_t code)
{
    g_pfc_running = 0U;
    PG1CONbits.ON = 0U;
    PG5CONbits.ON = 0U;
    // Collapse the voltage setpoint too, not just the PWM. On the retry out of
    // the cooldown the pre-bias sweep has to start from zero to measure the bus.
    PFC_Vref_Set(0U);
    // PG1 and PG5 are in Complementary output mode, so both H and L must be
    // overridden. OVRDAT = 0 drives both pins low (override bypasses the
    // dead-time logic, so the complement is not re-asserted on L).
    PG1IOCON2bits.OVRDAT = 0U;
    PG1IOCON2bits.OVRENH = 1U;
    PG1IOCON2bits.OVRENL = 1U;
    PG5IOCON2bits.OVRDAT = 0U;
    PG5IOCON2bits.OVRENH = 1U;
    PG5IOCON2bits.OVRENL = 1U;

    // Both generators now have their own Fault-1 PCI fed from CMP3 (PG5's was
    // added in the 2026-12-16 MCC change), and each latch has to be terminated
    // separately. Clearing only PG1's would leave PG5's latched forever, so the
    // buck leg would stay dead after the first fault while the boost leg
    // recovered out of the cooldown - a failure that only shows up on the
    // *second* start attempt.
    PG1F1PCI1bits.SWTERM = 1U;
    PG5F1PCI1bits.SWTERM = 1U;

    g_fault_code = code;
    g_pfc_state = PFC_STATE_FAULT;
    state_counter = 0U;
}

// === State Machine (called from Timer2 ISR every 1ms) ===
void PFC_StateMachine_Tick(void)
{
    // Snapshot on entry, diff on exit (see the end of this function). One hook
    // covers every transition in the switch below, so a new transition - or a
    // whole new state - cannot be added without being traced, and there is no
    // row of near-identical trace calls to keep in step.
#if PFC_TRACE_LEVEL > 0
    const pfc_state_t entry_state = g_pfc_state;
#endif

    // Heartbeat LED
    heartbeat_counter++;
    if (heartbeat_counter >= HEARTBEAT_PERIOD_TICKS)
    {
        heartbeat_counter = 0U;
        //LED_RD0_Toggle();
    }


    switch (g_pfc_state)
    {
        case PFC_STATE_INIT:
            break;

        case PFC_STATE_STANDBY:
            if (g_vavg_raw > VAVG_BROWN_IN_THRESHOLD)
            {
                brown_in_count++;
                if (brown_in_count >= BROWN_IN_TIME_TICKS)
                {
                    g_pfc_state = PFC_STATE_RELAY_WAIT;
                    state_counter = 0U;
                }
            }
            else
            {
                brown_in_count = 0U;
            }
            break;

        case PFC_STATE_RELAY_WAIT:
            state_counter++;
            if (state_counter >= RELAY_SETTLE_TICKS)
            {
                // Go measure the bus before enabling PWM. The PWM enable that
                // used to live here has moved into the PREBIAS exit paths - the
                // sweep is only valid with the stage idle.
                g_pfc_state = PFC_STATE_PREBIAS;
                state_counter = 0U;
                prebias_sweep = 0U;
                prebias_settle = PREBIAS_SETTLE_TICKS;
                g_prebias_code = 0U;
                g_prebias_topped = 0U;
                PFC_Vref_Set(0U);
            }
            break;

        case PFC_STATE_PREBIAS:
            // Sweep the setpoint up with PWM off and watch OPA1's output. While
            // the bus divider sits above the setpoint the (inverting) amp is
            // pinned at its low rail; the swing up marks the crossing, which is
            // the pre-charge level in DAC counts.
            //
            // Nothing can deliver current meanwhile: g_pfc_running is still 0,
            // so the ADC2 ISR holds DAC3 at 0. ADC1 keeps sampling regardless,
            // since Timer1 triggers it unconditionally.

            // A sagging line during the sweep means the start attempt is void.
            if (g_vavg_raw < VAVG_BROWN_OUT_THRESHOLD)
            {
                PFC_Vref_Set(0U);
                g_pfc_state = PFC_STATE_STANDBY;
                brown_in_count = 0U;
                state_counter = 0U;
                break;
            }

            if (prebias_settle > 0U)
            {
                prebias_settle--;
                break;
            }
            prebias_settle = PREBIAS_SETTLE_TICKS;

            // One read, reused by the comparison and the trace below, so the
            // logged value is exactly the one the decision was made on.
            uint16_t prebias_ad1 = (uint16_t)AD1CH0DATA;

            if (prebias_ad1 > PREBIAS_RAIL_EXIT_COUNTS)
            {
                // Crossed. Back off a step so the ramp starts at or below the
                // real bus voltage - erring low costs a little ramp time, erring
                // high is a current demand step the instant PWM comes on.
                uint16_t backoff = (uint16_t)(PREBIAS_BACKOFF_STEPS * PREBIAS_SWEEP_STEP);
                g_prebias_code = (prebias_sweep > backoff)
                                    ? (uint16_t)(prebias_sweep - backoff) : 0U;

                PFC_Vref_Set(g_prebias_code);

                // Arm the 16.16 ramp. Worst case (VREF_DAC_FINAL - 0) << 16 is
                // about 135M for a 2060-count setpoint, well inside uint32_t.
                vref_ramp_acc = 0UL;
                vref_ramp_inc = ((uint32_t)(VREF_DAC_FINAL - g_prebias_code)
                                    << VREF_RAMP_FRAC_BITS) / SOFT_START_TICKS;

                // inc is logged because a zero here is exactly the stall that
                // SOFT_START_TIMEOUT_TICKS exists to backstop - worth seeing
                // directly rather than inferring it from a long ramp.
                TRACE_EVT_V((uint8_t)TRACE_ID_PREBIAS_CROSS, prebias_sweep,
                            prebias_ad1, g_prebias_code,
                            (uint16_t)(vref_ramp_inc >> 16),
                            (uint16_t)(vref_ramp_inc & 0xFFFFUL));

                PFC_PwmEnable();
                g_pfc_state = PFC_STATE_SOFT_START;
                state_counter = 0U;
                break;
            }

            if (prebias_sweep >= VREF_DAC_FINAL)
            {
                // Swept all the way to the target and OPA1 never left its rail.
                // Either the bus is already at/above the setpoint, or the
                // DAC1 -> UREF -> OPA1 chain is not working. ADC1 cannot tell
                // them apart, so latch a diagnostic and start anyway: there is
                // no ramp left to do, and a boost stage cannot pull the bus
                // down. Duty sits at minimum until the bus droops to target.
                g_prebias_topped = 1U;
                g_prebias_code = VREF_DAC_FINAL;
                PFC_Vref_Set(VREF_DAC_FINAL);
                // Traced at level 1, not 2: per the devlog this is the first
                // thing bring-up needs to see, and a dead DAC1->UREF->OPA1 chain
                // presents as this on every single start.
                TRACE_EVT((uint8_t)TRACE_ID_PREBIAS_TOP, (uint16_t)VREF_DAC_FINAL,
                          prebias_ad1, 0U, 0U, 0U);
                PFC_PwmEnable();
                g_pfc_state = PFC_STATE_RUNNING;
                state_counter = 0U;
                brown_out_count = 0U;
                ov_count = 0U;
                break;
            }

            prebias_sweep += PREBIAS_SWEEP_STEP;
            if (prebias_sweep > VREF_DAC_FINAL)
            {
                prebias_sweep = VREF_DAC_FINAL;
            }
            PFC_Vref_Set(prebias_sweep);
            TRACE_EVT_V((uint8_t)TRACE_ID_PREBIAS_STEP, prebias_sweep,
                        prebias_ad1, 0U, 0U, 0U);
            break;

        case PFC_STATE_SOFT_START:
            // Ramp the *setpoint*, not the duty clamp. The loop therefore starts
            // with near-zero error whether the bus was flat or pre-charged, and
            // the 16.16 accumulator gives the same SOFT_START_TICKS duration
            // from any start point.
            state_counter++;
            vref_ramp_acc += vref_ramp_inc;
            PFC_Vref_Set((uint16_t)(g_prebias_code
                            + (uint16_t)(vref_ramp_acc >> VREF_RAMP_FRAC_BITS)));

#if PFC_TRACE_LEVEL >= 2
            trace_ss_count++;
            if (trace_ss_count >= (uint16_t)PFC_TRACE_SS_TICKS)
            {
                trace_ss_count = 0U;
                TRACE_EVT_V((uint8_t)TRACE_ID_SS, g_vref_dac,
                            (uint16_t)state_counter, 0U, 0U, 0U);
            }
#endif

            if ((g_vref_dac >= VREF_DAC_FINAL)
                    || (state_counter >= SOFT_START_TIMEOUT_TICKS))
            {
#if PFC_TRACE_LEVEL >= 2
                // Which of the two terms ended the ramp has to be captured
                // before the setpoint snaps to final - afterwards they are
                // indistinguishable, and "the backstop fired" means the ramp
                // arithmetic needs a look.
                uint16_t by_timeout = (g_vref_dac < VREF_DAC_FINAL) ? 1U : 0U;
                trace_ss_count = 0U;
#endif
                PFC_Vref_Set(VREF_DAC_FINAL);
                TRACE_EVT_V((uint8_t)TRACE_ID_SS_DONE, g_vref_dac,
                            (uint16_t)state_counter, by_timeout, 0U, 0U);
                g_pfc_state = PFC_STATE_RUNNING;
                state_counter = 0U;
                brown_out_count = 0U;
                ov_count = 0U;
                // Leave immediately. Without this break the overcurrent check
                // below also ran in the same tick, so a single tick could go
                // SOFT_START -> RUNNING -> FAULT; because the trace hook at the
                // end of this function diffs against the state on *entry*, that
                // logged "SOFT_START -> FAULT" and the RUNNING pass through was
                // invisible. RUNNING does its own FLT1EVT check on the next tick.
                break;
            }
            // Check for hardware overcurrent fault during ramp
            if (PG1STATbits.FLT1EVT)
            {
                PFC_EnterFault(PFC_FAULT_OVERCURRENT);
            }
            break;

        case PFC_STATE_RUNNING:
            // Overvoltage detection. NOTE: this assumes a high ADC1 reading means
            // Vout is high, but ADC1 reads OPA1's output - an inverting error amp -
            // so the polarity is probably backwards. Unverified since 2026-07-10,
            // deliberately left alone; see VOUT_OV_THRESHOLD in pfc_params.h and
            // section 7 of docs/vref-softstart-prebias.md for the bench test.
            if ((uint16_t)AD1CH0DATA > VOUT_OV_THRESHOLD)
            {
                ov_count++;
                if (ov_count >= OV_DEBOUNCE_TICKS)
                {
                    PFC_EnterFault(PFC_FAULT_OVERVOLTAGE);
                    break;
                }
            }
            else
            {
                ov_count = 0U;
            }

            // Brownout detection
            if (g_vavg_raw < VAVG_BROWN_OUT_THRESHOLD)
            {
                brown_out_count++;
                if (brown_out_count >= BROWN_OUT_TIME_TICKS)
                {
                    PFC_EnterFault(PFC_FAULT_BROWNOUT);
                    break;
                }
            }
            else
            {
                brown_out_count = 0U;
            }

            // Hardware overcurrent fault latch check
            if (PG1STATbits.FLT1EVT)
            {
                PFC_EnterFault(PFC_FAULT_OVERCURRENT);
            }
            break;

        case PFC_STATE_FAULT:
            state_counter++;
            if (state_counter >= FAULT_COOLDOWN_TICKS)
            {
                g_fault_code = PFC_FAULT_NONE;
                g_pfc_state = PFC_STATE_STANDBY;
                brown_in_count = 0U;
                state_counter = 0U;
            }
            break;

        case PFC_STATE_DEBUG:
            break;

        default:
            PFC_EnterFault(PFC_FAULT_FREQ_SELECT);
            break;
    }

#if PFC_TRACE_LEVEL > 0
    if (g_pfc_state != entry_state)
    {
        // PFC_EnterFault() sets g_fault_code before the state, so the fault
        // detail is already valid here and rides along on the same record.
        TRACE_EVT((uint8_t)TRACE_ID_STATE, (uint16_t)entry_state,
                  (uint16_t)g_pfc_state, (uint16_t)g_fault_code, 0U, 0U);
    }
#endif

    TRACE_TELEM_TICK();
}

// === Background Task (non-time-critical, called from main loop) ===
void PFC_App_Background(void)
{
    // The trace's only consumer: drains the event queue the Timer2 ISR fills,
    // formats the lines, and feeds UART1 while it has FIFO room. Never blocks,
    // so the tight while(1) in main() is free to keep spinning.
    TRACE_Service();
}
