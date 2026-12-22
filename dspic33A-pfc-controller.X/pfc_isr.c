#include <xc.h>
#include "pfc_app.h"
#include "pfc_params.h"
#include "mcc_generated_files/system/pins.h"

// ADC2 ISR: Master multiplier - computes current reference and writes DAC3
// ADC1, ADC2 and ADC4 are all software-triggered from TMR1_TimeoutCallback
// (AD2CH0CON1 TRG1SRC = software trigger), so this runs at the Timer1 rate -
// 100 kHz, not the switching frequency. Budget: 2000 cycles at 200 MHz FCY.
void __attribute__((__interrupt__, no_auto_psv)) _AD2CH0Interrupt(void)
{
    uint16_t iac_raw  = (uint16_t)AD2CH0DATA;
    uint16_t verr_raw = (uint16_t)AD1CH0DATA;
    
    if (g_pfc_running)
    {
        uint32_t temp = __builtin_muluu(iac_raw, verr_raw) >> ADC_SHIFT;
        // The >> (15 - PFC_MULT_SCALE_SHIFT) is the "Scaler" block from the
        // block diagram, folded into the Q15 normalisation instead of being a
        // separate multiply - it costs nothing at run time. Without it the
        // product is ~1000x too small to move DAC3 at all; see the derivation
        // above PFC_MULT_SCALE_SHIFT in pfc_params.h.
        uint32_t current_ref = __builtin_muluu((uint16_t)temp, g_inv_vavg_sq)
                                   >> (15U - PFC_MULT_SCALE_SHIFT);

        // TEMPORARY - A1 SILICON ONLY. DELETE FOR A2.
        // A1 does not reproduce the bottom of the DAC output range, so lift the
        // whole reference clear of it. Added before the clamp below so the
        // ceiling still bounds the result. Raises the zero-demand floor off
        // zero, and with it CMP3's overcurrent threshold - see the block above
        // DAC3_A1_ERRATA_OFFSET in pfc_params.h for why that is acceptable here
        // and why DAC1 is deliberately left alone.
        current_ref += DAC3_A1_ERRATA_OFFSET;

        //per datasheet DAC data is only guaranteed proportional from 0xCD and 0xF32 (about 5%-95% of VDD)
        if (current_ref > DAC_MAX_VALUE)
            current_ref = DAC_MAX_VALUE;
        //clamping to min value won't allow the current reference to go to zero (or near zero)
//        else if (current_ref < DAC_MIN_VALUE)
//            current_ref = DAC_MIN_VALUE;


        DAC3DATbits.DACDAT = (uint16_t) current_ref;
    }
    else
    {
        // Deliberately NOT offset by DAC3_A1_ERRATA_OFFSET, unlike the running
        // branch above. Stopped means zero demand, and since DAC3 doubles as
        // CMP3's threshold a floor of 0 is the most sensitive trip setting -
        // the safe direction while the stage is not supposed to be delivering
        // anything. The A1 erratum only costs output accuracy here, and an
        // inaccurate zero while stopped is harmless.
        DAC3DATbits.DACDAT = 0;
        //should we turn off DAC here?
    }

    IFS5bits.AD2CH0IF = 0U;
    LED_RC8_SetLow();
}

// ADC3 ISR: Current compensator output to PWM duty cycle
// AD3CH0CON1 TRG1SRC = PWM1 Trigger1 (PG1TRIGA), so this is the only ADC ISR that
// genuinely runs at the switching frequency - up to 500 kHz, a 400 cycle budget at
// 200 MHz FCY. Maps OPA3 output linearly to PG1DC/PG5DC.
// PG5 shares the period via MPER (MPERSEL) and is given the same duty as PG1.
void __attribute__((__interrupt__, no_auto_psv)) _AD3CH0Interrupt(void)
{
    uint16_t comp_out = (uint16_t)AD3CH0DATA;

    if (g_pfc_running)
    {
        uint32_t duty = (__builtin_muluu(comp_out, g_pg1per_cached) >> ADC_SHIFT) << 4;

        uint32_t duty_min = (uint32_t)g_duty_min_int << 4;
        uint32_t duty_max = (uint32_t)g_duty_max_int << 4;

        if (duty < duty_min)
        {
            duty = duty_min;
        }
        else if (duty > duty_max)
        {
            duty = duty_max;
        }

        duty &= 0x000FFFF0UL;
        PG1DC = duty;
        PG5DC = duty;
    }

    IFS6bits.AD3CH0IF = 0U;
}

// Timer1 callback: 10us fast tick (100 kHz)
// Overrides the weak TMR1_TimeoutCallback defined in MCC tmr1.c.
// The MCC ISR (_T1Interrupt) calls this and clears the interrupt flag.
// Fast path only: capture VAVG and fire the software ADC triggers. No counters,
// no division - everything slow lives in TMR2_TimeoutCallback below.
void TMR1_TimeoutCallback(void)
{
    LED_RC8_SetHigh();
    // Read ADC4 result from previous cycle before triggering new conversions.
    // VAVG is only consumed by the 1 kHz Timer2 tick, but sampling it here keeps
    // all four software triggers in one burst and guarantees Timer2 a fresh value.
    if (AD4STATbits.CH0RDY)
    {
        g_vavg_raw = (uint16_t)AD4CH0DATA;
    }

    // Trigger all software-triggered ADCs together.
    // AD2 has the ISR where all ADC values are read, so we trigger that last.
    // Maybe need to add NOP()'s before the AD2 trigger if it seems AD1 or AD4
    // values are not ready by the time the ADC2 ISR hits.
    AD1SWTRGbits.CH0TRG = 1U;
    AD4SWTRGbits.CH0TRG = 1U;
    AD2SWTRGbits.CH0TRG = 1U;
}

// Timer2 callback: 1ms slow tick (1 kHz)
// Overrides the weak TMR2_TimeoutCallback defined in MCC tmr2.c.
// The MCC ISR (_T2Interrupt) calls this and clears the interrupt flag.
// Runs at priority 1, below Timer1 (3), so the 32-bit divide and the state
// machine here can never delay the 10us fast tick. See PFC_App_Init().
void TMR2_TimeoutCallback(void)
{
    // The 1/VAVG^2 feedforward runs in every build now that the VAVG RC network
    // is populated. Debug mode used to compile this out and pin g_inv_vavg_sq at
    // VAVG_SQ_NUMERATOR (32767) instead - a fixed unity gain roughly 600x the
    // real term at a nominal 1581-count VAVG, which with the multiplier scaler
    // in place would peg DAC3 at its clamp and hide any VAVG behaviour entirely.
    //
    // NOTE the VAVG_SQ_MIN floor makes the feedforward FLAT below ~1024 counts
    // (0.825 V): (1024^2) >> 12 == 256 == VAVG_SQ_MIN exactly. Keep VAVG above
    // that on the bench or 1/VAVG^2 looks broken when it is only clamped.
    uint32_t vavg_sq = __builtin_muluu(g_vavg_raw, g_vavg_raw) >> ADC_SHIFT;
    if (vavg_sq < VAVG_SQ_MIN)
    {
        vavg_sq = VAVG_SQ_MIN;
    }
    g_inv_vavg_sq = (uint16_t)(VAVG_SQ_NUMERATOR / (vavg_sq + 1U));

    PFC_StateMachine_Tick();
    LED_RD0_Toggle();
}
