/*
 * spectrum_parse.h - the text form of a spectrum (MaterialX `spectrum8` / `spectrum_curve`
 * values, .spdcurve files). Whitespace or commas separate tokens:
 *   "0.8"                      flat spectrum
 *   "c0 c1 c2 c3 c4 c5 c6 c7"  the eight cosine coefficients (spectrum8)
 *   "400:0.1:l 450:0.6:c 500:0.2:h 700:0.9"
 *                              knot curve: wavelength:value[:mode] where mode is the segment
 *                              starting at that knot: l = linear (default), h = held (step),
 *                              c = cubic Hermite (monotone tangents)
 *   "fit 380:0.1 385:0.12 ..." dense samples (linear between, ends held): the encoder picks
 *                              cosine-8 or a knot curve to meet the budget. Options after `fit`:
 *                              tol=<dE00> abs=<max abs error> (override the budget) and
 *                              enc=auto|cosine8|knots (force a form)
 */
#ifndef MTLXRENDER_SPECTRUM_PARSE_H_
#define MTLXRENDER_SPECTRUM_PARSE_H_

#include "spectrum_fit.h"

/* 0 on success, else a short message in err. */
int spv_parse(const char *text, int refl, SpvBudget budget, SpVar *out, SpvReport *report,
              char *err, int errcap);

#endif
