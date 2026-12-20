/**
 * @file ubx_timing.h
 *
 * u-blox ZED-F9P configurator (UBX protocol, configuration database).
 * Counterpart of allystar_timing.h / lg290p_timing.h, selected via
 * gnss_module.h. Key IDs and message layouts per "u-blox F9 HPG 1.32
 * Interface Description" (UBX-22008968).
 *
 * Sequence (own task, every boot, idempotent):
 *   1. Find the module: UBX-MON-VER poll at CONFIG_PTP_GNSS_BAUD, then
 *      38400 (factory default) and the other common rates.
 *   2. Switch UART1 to CONFIG_PTP_GNSS_BAUD (CFG-UART1-BAUDRATE).
 *   3. Read the wanted configuration items from the RAM layer
 *      (CFG-VALGET) and write only those that differ (CFG-VALSET to
 *      RAM + BBR; the ZED-F9P has no configuration flash):
 *      time mode (survey-in / fixed ECEF / off), stationary dynamic model,
 *      elevation mask, timepulse (1 Hz, 100 ms, rising, only when locked,
 *      GPS time grid), NMEA RMC/GGA/GSV/GSA/ZDA on and the rest off,
 *      UBX-TIM-TP and UBX-NAV-SVIN on.
 *   4. Survey-in: follow UBX-NAV-SVIN until valid.
 *
 * UBX-TIM-TP arrives before every pulse with its GPS time of week and the
 * quantisation error (qErr, ps) of that pulse. ubx_qerr_lookup() hands it
 * to the servo, which corrects the PPS offset (sawtooth correction).
 */
#ifndef UBX_TIMING_H
#define UBX_TIMING_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

extern volatile bool initialization_sequence_done;
extern const char *volatile g_timing_error_step;
extern volatile bool g_timing_config_ok;

typedef void (*ubx_timing_error_cb_t)(const char *failed_step_name);

typedef struct
{
    int valid;          /* -1 = no status yet, 0 = not valid, 1 = in progress, 2 = valid */
    uint32_t obs;       /* observations used */
    uint32_t dur_s;     /* survey-in duration so far */
    uint32_t min_dur_s; /* configured minimum duration */
    float mean_acc_m;   /* mean position accuracy */
    double x, y, z;     /* mean ECEF position so far (m) */
    int64_t age_ms;     /* since last NAV-SVIN, -1 = never */
} ubx_survey_t;

void initialize_ubx_timing_service(ubx_timing_error_cb_t error_callback);
void ubx_timing_feed_data(const uint8_t *buffer, size_t length);
/* Detection (gnss_module.c): does a u-blox receiver answer MON-VER at the
 * current UART rate? */
bool ubx_probe(void);

const char *ubx_state(void);   /* detect / configure / survey / ready / no-response / error */
const char *ubx_version(void); /* e.g. "HPG 1.32", "" until known */
uint32_t ubx_baud(void);
void ubx_get_survey(ubx_survey_t *out);

/* NAV-PVT (0x07), NAV-SAT (0x35), NAV-DOP (0x04) and NAV-TIMEGPS (0x20)
 * frames are handed to this callback (gnss_task context): with the ZED-F9P
 * the receiver data comes as UBX only, NMEA output is switched off. */
typedef void (*ubx_nav_cb_t)(uint8_t id, const uint8_t *payload, uint16_t len);
void ubx_set_nav_callback(ubx_nav_cb_t cb);

/* qErr (ps) of the pulse at GPS time-of-week tow_ms, if a valid UBX-TIM-TP
 * for exactly that pulse was received in the last few seconds. */
bool ubx_qerr_lookup(uint32_t tow_ms, int32_t *qerr_ps);
/* Diagnostics: TIM-TP frames received, last towMS and flags. */
void ubx_tp_diag(uint32_t *rx, uint32_t *last_tow, uint8_t *last_flags);
int32_t ubx_tp_last_qerr_raw(void);

#ifdef __cplusplus
}
#endif

#endif /* UBX_TIMING_H */
