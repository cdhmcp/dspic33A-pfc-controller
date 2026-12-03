#ifndef PFC_PARAMS_H
#define PFC_PARAMS_H

#include <stdint.h>

// === Debug Mode ===
// Set to 1 to bypass state machine and test multiplier output on DAC3 and PWM output
#define PFC_DEBUG_MODE              1U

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
#define VOUT_OV_THRESHOLD           3750U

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

// === Soft-Start ===
#define SOFT_START_DUTY_INITIAL     100U        // Integer PWM counts (~2.5% at 100kHz)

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
#define FREQ_DEBUG_INDEX            3U          // Debug override frequency (index into table, 3 = 100kHz)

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
