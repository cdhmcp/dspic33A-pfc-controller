#include <xc.h>
#include "pfc_app.h"
#include "pfc_params.h"
#include "mcc_generated_files/system/pins.h"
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

// === Local State ===
static uint32_t state_counter     = 0U;
static uint16_t brown_in_count    = 0U;
static uint16_t brown_out_count   = 0U;
static uint16_t ov_count          = 0U;
static uint16_t soft_start_step   = 0U;
static uint16_t duty_max_target   = 0U;
static uint16_t heartbeat_counter = 0U;

// === Forward Declarations ===
static int8_t PFC_FreqSelect_Read(void);
static void   PFC_EnterFault(pfc_fault_code_t code);
#if !PFC_DEBUG_MODE
static uint16_t PFC_DeadTime_Decode(uint16_t adc_val);
#endif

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
    PG1CONbits.ON = 0U;
    PG5CONbits.ON = 0U;
    g_pfc_running = 0U;

    CMP3_Calibrate();

#if PFC_DEBUG_MODE
    int8_t freq_index = (int8_t)FREQ_DEBUG_INDEX;
#else
    int8_t freq_index = PFC_FreqSelect_Read();

    if (freq_index < 0)
    {
        g_pfc_state = PFC_STATE_FAULT;
        g_fault_code = PFC_FAULT_FREQ_SELECT;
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

    // Duty cycle limits
    duty_max_target = period_int - DUTY_HEADROOM_COUNTS;
    g_duty_min_int = DUTY_MIN_DEFAULT;
    g_duty_max_int = 0U;

    // Compute soft-start ramp step: (target - initial) / ticks
    if (duty_max_target > SOFT_START_DUTY_INITIAL)
    {
        soft_start_step = (duty_max_target - SOFT_START_DUTY_INITIAL) / SOFT_START_TICKS;
        if (soft_start_step == 0U) soft_start_step = 1U;
    }
    else
    {
        soft_start_step = 1U;
    }
    
    //rev A1 silicon has an errata where you cannot use the DACOUT function (DAC on a pin).
    //So we are routing the DAC output through UREF as a workaround for the nano dev board.
    //A2 silicon does not have this issue.
    UREFCONbits.OUTSEL = 1U;

    // Adjust interrupt priorities: ADC2 (6) > ADC3 (5) > Timer1 (3) > Timer2 (1).
    // Timer1 must sit above Timer2 so the 1ms slow tick (1/VAVG^2 divide + state
    // machine) cannot delay the 10us fast tick - at equal priority Timer1 could not
    // preempt it. MCC leaves both timers at 1; Timer2 keeps that (priority 0 is not
    // usable, it disables the interrupt).
    IPC22bits.AD2CH0IP = 6U;
    IPC25bits.AD3CH0IP = 5U;
    IPC6bits.T1IP      = 3U;

    // Prime ADC4 CH0 pipeline
    AD4SWTRGbits.CH0TRG = 1U;

#if PFC_DEBUG_MODE
    // Debug mode: bypass state machine, enable multiplier immediately
    // PWM timebase runs to trigger ADC1/2/3, but output is forced low
    OPA1_Disable();
    OPA3_UnityGainEnable(true);
    g_pfc_running = 1U;
    g_pfc_state = PFC_STATE_DEBUG;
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
#endif
}

// === Fault Entry ===
static void PFC_EnterFault(pfc_fault_code_t code)
{
    g_pfc_running = 0U;
    PG1CONbits.ON = 0U;
    PG5CONbits.ON = 0U;
    // PG1 and PG5 are in Complementary output mode, so both H and L must be
    // overridden. OVRDAT = 0 drives both pins low (override bypasses the
    // dead-time logic, so the complement is not re-asserted on L).
    PG1IOCON2bits.OVRDAT = 0U;
    PG1IOCON2bits.OVRENH = 1U;
    PG1IOCON2bits.OVRENL = 1U;
    PG5IOCON2bits.OVRDAT = 0U;
    PG5IOCON2bits.OVRENH = 1U;
    PG5IOCON2bits.OVRENL = 1U;

    PG1F1PCI1bits.SWTERM = 1U;

    g_fault_code = code;
    g_pfc_state = PFC_STATE_FAULT;
    state_counter = 0U;
}

// === State Machine (called from Timer2 ISR every 1ms) ===
void PFC_StateMachine_Tick(void)
{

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
                g_pfc_state = PFC_STATE_SOFT_START;
                state_counter = 0U;
                g_duty_max_int = SOFT_START_DUTY_INITIAL;
                PG1IOCON2bits.OVRDAT = 0U;
                PG1IOCON2bits.OVRENH = 0U;
                PG1IOCON2bits.OVRENL = 0U;
                PG5IOCON2bits.OVRDAT = 0U;
                PG5IOCON2bits.OVRENH = 0U;
                PG5IOCON2bits.OVRENL = 0U;
                PG5CONbits.ON = 1U;     // Arm client before PG1 issues its first EOC trigger
                PG1CONbits.ON = 1U;
                g_pfc_running = 1U;
            }
            break;

        case PFC_STATE_SOFT_START:
            state_counter++;
            g_duty_max_int += soft_start_step;
            if (g_duty_max_int >= duty_max_target)
            {
                g_duty_max_int = duty_max_target;
                g_pfc_state = PFC_STATE_RUNNING;
                state_counter = 0U;
                brown_out_count = 0U;
                ov_count = 0U;
            }
            // Check for hardware overcurrent fault during ramp
            if (PG1STATbits.FLT1EVT)
            {
                PFC_EnterFault(PFC_FAULT_OVERCURRENT);
            }
            break;

        case PFC_STATE_RUNNING:
            // Overvoltage detection: ADC1 reading above threshold means Vout too high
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
}

// === Background Task (non-time-critical, called from main loop) ===
void PFC_App_Background(void)
{
    // Placeholder for future diagnostics, communication, or LED status
}
