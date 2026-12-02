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
static uint16_t heartbeat_counter = 0U;

static void PFC_EnterFault(pfc_fault_code_t code);

#if !PFC_DEBUG_MODE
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

static void PFC_StartSwitching(void)
{
    // Acknowledge the previous fault event before rearming the generators.
    PG1STATbits.FLT1EVT = 0U;

    // Prepare both generators while stopped. The duty write requests a
    // buffered update, so release the output overrides before writing duty.
    PG1IOCON2 &= ~(_PG1IOCON2_OVRENH_MASK | _PG1IOCON2_OVRENL_MASK);
    PG5IOCON2 &= ~(_PG5IOCON2_OVRENH_MASK | _PG5IOCON2_OVRENL_MASK);
    PG1DC = 0U;
    PG5DC = 0U;
    PG1STATbits.UPDREQ = 1U;
    PG5STATbits.UPDREQ = 1U;

    g_pfc_running = 1U;
    PG5CONbits.ON = 1U; // Arm the client before PG1 issues its first EOC trigger.
    PG1CONbits.ON = 1U;
}

// === Initialization ===
void PFC_App_Init(void)
{
    PG1CONbits.ON = 0U;
    PG5CONbits.ON = 0U;
    g_pfc_running = 0U;
    // MCC starts DAC1 at its lowest configurable code (205). Use zero
    // for the voltage-loop reference before the application can start PWM.
    DAC1DATbits.DACDAT = 0U;

    CMP3_Calibrate();

#if PFC_DEBUG_MODE
    int8_t freq_index = (int8_t)FREQ_DEBUG_INDEX;
#else
    int8_t freq_index = PFC_FreqSelect_Read();

    if (freq_index < 0)
    {
        PFC_EnterFault(PFC_FAULT_FREQ_SELECT);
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

    // Fixed duty cycle limits apply whenever switching is enabled.
    g_duty_min_int = DUTY_MIN_DEFAULT;
    g_duty_max_int = period_int - DUTY_HEADROOM_COUNTS;

    // Adjust interrupt priorities: ADC2 > ADC3 > Timer1
    IPC22bits.AD2CH0IP = 6U;
    IPC25bits.AD3CH0IP = 5U;

    // Prime ADC4 CH0 pipeline
    AD4SWTRGbits.CH0TRG = 1U;

#if PFC_DEBUG_MODE
    // Bypass the voltage loop to test the multiplier and PWM outputs.
    OPA1_Disable();
    OPA3_UnityGainEnable(true);
    g_inv_vavg_sq = VAVG_SQ_NUMERATOR;
    PG1F1PCI2 = 0x0UL;
    PFC_StartSwitching();
    g_pfc_state = PFC_STATE_DEBUG;
#else
    state_counter = 0U;
    brown_in_count = 0U;
    g_pfc_state = PFC_STATE_STANDBY;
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
    DAC1DATbits.DACDAT = 0U;

    state_counter = 0U;
    g_fault_code = code;
    g_pfc_state = PFC_STATE_FAULT;
}

// === State Machine (called from Timer1 ISR every 25us) ===
void PFC_StateMachine_Tick(void)
{

    // Heartbeat LED 
    heartbeat_counter++;
    if (heartbeat_counter >= HEARTBEAT_PERIOD_TICKS)
    {
        heartbeat_counter = 0U;
        LED_RD0_Toggle();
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
                state_counter = 0U;
                g_pfc_state = PFC_STATE_SOFT_START;
                PFC_StartSwitching();
            }
            break;

        case PFC_STATE_SOFT_START:
        {
            if (PG1STATbits.FLT1EVT)
            {
                PFC_EnterFault(PFC_FAULT_OVERCURRENT);
                break;
            }

            state_counter++;
            uint32_t scaled_reference = state_counter * OPA1_REF_RUN_DAC_CODE;
            uint16_t reference = (uint16_t)(scaled_reference / SOFT_START_TICKS);
            if (DAC1DATbits.DACDAT != reference)
            {
                DAC1DATbits.DACDAT = reference;
            }

            if (state_counter >= SOFT_START_TICKS)
            {
                state_counter = 0U;
                brown_out_count = 0U;
                ov_count = 0U;
                g_pfc_state = PFC_STATE_RUNNING;
            }
            break;
        }

        case PFC_STATE_RUNNING:
            // Existing overvoltage trip uses the OPA1 error output sampled by ADC1.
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
            if (g_fault_code == PFC_FAULT_FREQ_SELECT)
            {
                break; // PWM timing was never configured. Reset to re-read the selector.
            }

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
