/*
 * spectrum_fit.h - choose the cheapest accurate form of a sampled spectrum (EXT-004).
 * Host code, run at scene load. See spectrum_var.h for the forms.
 */
#ifndef MTLXRENDER_SPECTRUM_FIT_H_
#define MTLXRENDER_SPECTRUM_FIT_H_

#include "spectrum_var.h"

typedef struct {
    float max_abs;   /* largest absolute error on the 400 one-nm cells */
    float max_de;    /* largest CIEDE2000 under D65, A and F11 */
} SpvBudget;

typedef struct {
    int kind;        /* chosen form */
    int nknots;      /* 0 for SPV_S8 */
    int met;         /* 1 when the budget holds */
    float max_abs, max_de;
} SpvReport;

/* Default budget: absolute error 0.02, CIEDE2000 0.5 (under D65, A and F11 each). */
SpvBudget spv_default_budget(void);

/* Target spectrum on the 400 cells (cell centres 380.5 .. 779.5) from (wavelength, value) bands:
 * linear between bands, end values held. wl ascending, n >= 1. */
void spv_resample(const float *wl, const float *v, int n, float target[400]);

/* Error of a form against the target; reflectance clamp [0,1] when `refl` else [0, inf). */
void spv_measure(const SpVar *s, const float target[400], int refl, SpvReport *r);

/* Fit forms to the target. Order: the 8-term cosine series first, then a knot curve with at
 * most max_knots knots (<= SPV_MAXK), grown greedily at the largest residual with the per-segment
 * mode (linear / held / Hermite) that minimises the segment error. The first form that meets the
 * budget wins; otherwise the lower-error form is returned with report->met = 0.
 * allow_s8 = 0 forces a curve, allow_curve = 0 forces the cosine series. */
void spv_fit_auto(const float target[400], int refl, SpvBudget budget, int max_knots,
                  int allow_s8, int allow_curve, SpVar *out, SpvReport *report);

/* Cosine series with `terms` terms (least squares on the 1 nm grid); terms <= 32. For the
 * comparison tables only; the renderer uses 8. */
void spv_cosine_fit(const float target[400], int terms, float *coef);
float spv_cosine_eval(const float *coef, int terms, float nm);

#endif /* MTLXRENDER_SPECTRUM_FIT_H_ */
