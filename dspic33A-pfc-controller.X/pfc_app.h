#ifndef PFC_APP_H
#define PFC_APP_H

#include <stdint.h>

// NOTE: PFC_STATE_PREBIAS was inserted after RELAY_WAIT, which renumbered
// SOFT_START onward. Saved debugger watch expressions comparing g_pfc_state
// against a literal need updating.
typedef enum {
    PFC_STATE_INIT = 0,
    PFC_STATE_STANDBY,
    PFC_STATE_RELAY_WAIT,
    PFC_STATE_PREBIAS,
    PFC_STATE_SOFT_START,
    PFC_STATE_RUNNING,
    PFC_STATE_FAULT,
    PFC_STATE_DEBUG,
    PFC_STATE_COUNT             // appended, so nothing above is renumbered.
                                // Keeps the trace name table in pfc_trace.c
                                // honest via _Static_assert - a state added
                                // without a name string fails the build
                                // instead of printing garbage.
} pfc_state_t;

typedef enum {
    PFC_FAULT_NONE = 0,
    PFC_FAULT_OVERVOLTAGE,
    PFC_FAULT_UNDERVOLTAGE,
    PFC_FAULT_OVERCURRENT,
    PFC_FAULT_FREQ_SELECT,
    PFC_FAULT_BROWNOUT,
    PFC_FAULT_COUNT             // appended; see PFC_STATE_COUNT above
} pfc_fault_code_t;

// Shared variables between ISRs and state machine
extern volatile uint16_t g_inv_vavg_sq;
extern volatile uint8_t  g_pfc_running;
extern volatile uint16_t g_pg1per_cached;
extern volatile uint16_t g_duty_max_int;
extern volatile uint16_t g_duty_min_int;
extern volatile uint16_t g_vavg_raw;

// State accessible for diagnostics
extern volatile pfc_state_t      g_pfc_state;
extern volatile pfc_fault_code_t g_fault_code;

// Voltage setpoint diagnostics. The soft-start and pre-bias behaviour is
// otherwise invisible from outside - UREF has no pin output (OUTSEL = 0), so
// these are the primary bring-up observables.
extern volatile uint16_t g_vref_dac;        // DAC1 code currently driving OPA1(+)
extern volatile uint16_t g_prebias_code;    // detected pre-charge level, DAC counts
extern volatile uint8_t  g_prebias_topped;  // sticky: sweep reached VREF_DAC_FINAL
                                            // without OPA1 leaving its low rail.
                                            // Means the bus was already at/above
                                            // target OR the DAC1->UREF->OPA1 chain
                                            // is dead - ADC1 alone cannot tell them
                                            // apart, so check this during bring-up.

// Application functions
void PFC_App_Init(void);
void PFC_App_Background(void);
void PFC_StateMachine_Tick(void);

#endif // PFC_APP_H
