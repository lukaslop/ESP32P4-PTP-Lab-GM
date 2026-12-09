/* ============================================================================
 *  gnss_module.h  --  selects the GNSS receiver configurator (Kconfig)
 *
 *  Both configurators share the same small interface: a start function, a
 *  UART-chunk feed function called from gnss_task, and the status flags
 *  initialization_sequence_done / g_timing_error_step / g_timing_config_ok.
 *  Only the selected one is compiled (see main/CMakeLists.txt).
 * ============================================================================ */
#ifndef GNSS_MODULE_H
#define GNSS_MODULE_H

#include "sdkconfig.h"

#if CONFIG_PTP_GNSS_LG290P
#include "lg290p_timing.h"
#define GNSS_MODULE_NAME "LG290P"
#define gnss_timing_start(cb) initialize_lg290p_timing_service(cb)
#define gnss_timing_feed(buf, len) lg290p_timing_feed_data(buf, len)
/* Keep feeding after the sequence: survey progress (PQTMSVINSTATUS) */
#define GNSS_FEED_ALWAYS 1
#if CONFIG_PTP_LG290P_POS_SURVEY
#define GNSS_SURVEY_SECONDS CONFIG_PTP_LG290P_SURVEY_MIN_S
#else
#define GNSS_SURVEY_SECONDS 0
#endif
#elif CONFIG_PTP_GNSS_ZEDF9P
#include "ubx_timing.h"
#define GNSS_MODULE_NAME "ZED-F9P"
#define gnss_timing_start(cb) initialize_ubx_timing_service(cb)
#define gnss_timing_feed(buf, len) ubx_timing_feed_data(buf, len)
#define GNSS_FEED_ALWAYS 1 /* TIM-TP (qErr) and NAV-SVIN keep coming */
#if CONFIG_PTP_UBX_POS_SURVEY
#define GNSS_SURVEY_SECONDS CONFIG_PTP_UBX_SURVEY_MIN_S
#else
#define GNSS_SURVEY_SECONDS 0
#endif
#else
#include "allystar_timing.h"
#define GNSS_MODULE_NAME "TAU1201"
#define gnss_timing_start(cb) initialize_allystar_timing_service(cb)
#define gnss_timing_feed(buf, len) allystar_timing_feed_data(buf, len)
#define GNSS_FEED_ALWAYS 0
#define GNSS_SURVEY_SECONDS ALLYSTAR_SURVEY_MAX_SECONDS
#endif

#endif /* GNSS_MODULE_H */
