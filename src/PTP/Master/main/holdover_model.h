/* ============================================================================
 *  holdover_model.h  --  temperature model of the crystal for holdover
 *
 *  While the clock is locked to GNSS, the servo's learned frequency
 *  correction (ppb) is recorded against the chip temperature in 1 degC bins
 *  (moving averages). A weighted straight-line fit over the bins gives the
 *  drift per degC. In holdover the held frequency is corrected by
 *  slope * (temperature now - temperature at holdover entry). The bins are
 *  kept in NVS, so the model keeps improving across reboots.
 *  The on-chip temperature sensor is read here (also for the metrics).
 * ============================================================================ */
#ifndef HOLDOVER_MODEL_H
#define HOLDOVER_MODEL_H

#include <stdbool.h>
#include <stdint.h>

typedef struct
{
    int bins;          /* bins with enough samples */
    float t_min, t_max; /* temperature span covered (degC) */
    float slope_ppb_c; /* fitted drift per degC, NAN while unknown */
    float temp_c;      /* last temperature, NAN if unavailable */
    uint32_t samples;  /* samples taken since boot */
} hm_info_t;

void hm_init(void);
bool hm_temp(float *celsius);
/* About once a second from the servo, with its learned frequency
 * correction; locked_good = locked, settled, not in holdover. */
void hm_learn(double freq_ppb, bool locked_good);
/* Frequency change predicted between two temperatures (0 while the model
 * is unusable). */
double hm_comp_ppb(float t_from, float t_to);
void hm_get(hm_info_t *out);
/* Forget the model (e.g. after replacing hardware). */
void hm_reset(void);

#endif /* HOLDOVER_MODEL_H */
