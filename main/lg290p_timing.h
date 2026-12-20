/**
 * @file lg290p_timing.h
 *
 * Quectel LG290P configurator for the ESP32-P4 PTP Grandmaster. Counterpart
 * of allystar_timing.h (TAU1201); main.c selects one via gnss_module.h.
 *
 * Protocol: Quectel PQTM proprietary NMEA sentences, per "LG290P (03) &
 * LGx80P (03) GNSS Protocol Specification" V1.1 (2025-07-25):
 *   $PQTMxxx,W,...*hh    set         -> $PQTMxxx,OK*hh | $PQTMxxx,ERROR,<code>*hh
 *   $PQTMxxx,R[,...]*hh  get         -> $PQTMxxx,OK,<values>*hh
 *   $PQTMSAVEPAR         save to NVM,  $PQTMSRR  system reset
 *
 * Sequence (runs in its own task every boot, idempotent):
 *   1. Detect the module's baud rate (Kconfig value first, then the others)
 *      and switch it to the Kconfig rate (saved in the module) if it differs.
 *   2. Receiver mode: base station when survey-in / fixed position is used
 *      (PQTMCFGSVIN only works in base mode), otherwise rover. A mode change
 *      needs save + reset.
 *   3. Elevation mask, PPS (enabled, rising edge, 100 ms, optionally only with
 *      a fix), survey-in / fixed position, NMEA sentences RMC/GGA/GSV/GSA/ZDA
 *      on and VTG/GLL/GST/GNS/GBS off, RTCM output off on this UART (base mode
 *      enables it), PQTMSVINSTATUS on in survey mode.
 *      Every setting is read back first and written only if it differs; if
 *      anything changed, the configuration is saved and the module reset.
 *   4. Survey-in: follow PQTMSVINSTATUS until the position is valid.
 *
 * Integration (same as allystar_timing.h):
 *   - initialize_lg290p_timing_service(cb) once after the GNSS UART exists.
 *   - lg290p_timing_feed_data(buf, len) from gnss_task for every UART chunk.
 *     Unlike the TAU1201 configurator this keeps running after the sequence
 *     (cheap line scan) so survey progress stays visible.
 */

#ifndef LG290P_TIMING_H
#define LG290P_TIMING_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Shared with the TAU1201 configurator's interface (only one is linked). */
extern volatile bool initialization_sequence_done;
extern const char *volatile g_timing_error_step;
extern volatile bool g_timing_config_ok;

typedef void (*lg290p_timing_error_cb_t)(const char *failed_step_name);

typedef struct
{
    int valid;          /* -1 = no status seen, 0 invalid, 1 in progress, 2 valid */
    uint32_t obs;       /* position observations used so far */
    uint32_t cfg_dur;   /* configured minimum observations */
    float mean_acc_m;   /* current mean position accuracy */
    double x, y, z;     /* current mean ECEF position (m) */
    int64_t age_ms;     /* time since the last status line, -1 = never */
} lg290p_survey_t;

void initialize_lg290p_timing_service(lg290p_timing_error_cb_t error_callback);
void lg290p_timing_feed_data(const uint8_t *buffer, size_t length);
/* Detection (gnss_module.c): does an LG290P answer $PQTMVERNO at the
 * current UART rate? */
bool lg290p_probe(void);

/* Status for web/OLED. Strings are static or owned by the module. */
const char *lg290p_state(void);        /* detect / configure / reset / survey / ready / no-response */
const char *lg290p_version(void);      /* firmware version string, "" until known */
uint32_t lg290p_baud(void);            /* detected baud rate, 0 until known */
void lg290p_get_survey(lg290p_survey_t *out);

/* Diagnostics. lg290p_command sends one PQTM command (body without '$' and
 * checksum, e.g. "PQTMCFGCNST,R") and waits up to 1 s for "$<CMD>,...".
 * Returns 1 OK/data, 0 ERROR, -1 no response, -2 rejected (not PQTM...). */
int lg290p_command(const char *body, char *resp, size_t rlen);
/* Most recent valid sentences, oldest first, '\n'-separated. Returns length. */
size_t lg290p_raw_lines(char *out, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* LG290P_TIMING_H */
