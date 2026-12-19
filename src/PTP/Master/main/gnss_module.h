/* ============================================================================
 *  gnss_module.h  --  GNSS receiver: detection and dispatch to the driver
 *
 *  All configurators are built in. At boot gnss_start() finds out which
 *  receiver is connected (setting gnss.module = auto) by probing, in this
 *  order (the module found last time first):
 *    - u-blox (ZED-F9P ...): answers UBX-MON-VER          -> ubx_timing.c
 *    - Quectel LG290P:       answers $PQTMVERNO            -> lg290p_timing.c
 *    - Allystar TAU1201:     answers a binary NAV-POSLLH   -> allystar_timing.c
 *    - anything else sending NMEA: used as plain NMEA source, not configured
 *  each at all usual baud rates, then hands over to that driver. The result
 *  (module, baud) is kept in NVS so the next boot finds it at once.
 *
 *  The drivers share the status flags below (defined in gnss_module.c).
 * ============================================================================ */
#ifndef GNSS_MODULE_H
#define GNSS_MODULE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "ubx_timing.h"
#include "lg290p_timing.h"
#include "allystar_timing.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    GNSS_MOD_NONE = 0, /* not (yet) detected */
    GNSS_MOD_ZEDF9P,   /* u-blox, UBX protocol */
    GNSS_MOD_LG290P,   /* Quectel, PQTM commands */
    GNSS_MOD_TAU1201,  /* Allystar, binary protocol */
    GNSS_MOD_NMEA,     /* unknown receiver, NMEA only, not configured */
} gnss_mod_t;

/* Shared by all configurators */
extern volatile bool initialization_sequence_done;
extern const char *volatile g_timing_error_step;
extern volatile bool g_timing_config_ok;

typedef void (*gnss_error_cb_t)(const char *failed_step_name);

/* Detection (own task) and start of the matching configurator. */
void gnss_start(gnss_error_cb_t error_callback);
/* Every UART chunk from gnss_task. */
void gnss_feed(const uint8_t *buf, size_t len);
/* Whether gnss_task should keep feeding after the configuration is done. */
bool gnss_feed_always(void);

gnss_mod_t gnss_module(void);
const char *gnss_module_name(void); /* "ZED-F9P", ..., "detecting" */
const char *gnss_state(void);       /* detect / configure / survey / ready / ... */
uint32_t gnss_baud(void);           /* current UART rate, 0 = unknown */
const char *gnss_version(void);     /* firmware string if known, else "" */

/* For the drivers: rate to try first (the detected one) and the rate to
 * switch the module to (setting gnss.baud, auto = module default). */
uint32_t gnss_first_baud(void);
uint32_t gnss_target_baud(gnss_mod_t m);
/* Expected survey duration for the display, 0 when not surveying. */
int gnss_survey_seconds(void);

/* Position setting gnss.position: */
typedef enum
{
    GNSS_POS_AUTO = 0, /* survey once, then keep the result (gnss.fixed_ecef) */
    GNSS_POS_SURVEY,   /* survey at every start */
    GNSS_POS_FIXED,    /* gnss.fixed_ecef */
    GNSS_POS_NONE,     /* navigation mode */
} gnss_pos_mode_t;

/* What the drivers should do now: GNSS_POS_SURVEY, GNSS_POS_FIXED (x/y/z
 * filled, metres ECEF) or GNSS_POS_NONE. */
gnss_pos_mode_t gnss_effective_position(double *x, double *y, double *z);
/* A survey finished: in auto mode keep the position as gnss.fixed_ecef. */
void gnss_survey_result(double x, double y, double z, float acc_m);
/* Parse "X,Y,Z" (metres); false if not three numbers or all zero. */
bool gnss_parse_ecef(const char *s, double *x, double *y, double *z);

#ifdef __cplusplus
}
#endif

#endif /* GNSS_MODULE_H */
