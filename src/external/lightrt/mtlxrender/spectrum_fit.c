#include "spectrum_fit.h"

#include <math.h>
#include <string.h>

#include "spectral_color.h"

SpvBudget spv_default_budget(void) {
    SpvBudget b = {0.02f, 0.5f};
    return b;
}

void spv_resample(const float *wl, const float *v, int n, float target[400]) {
    int seg = 0;
    for (int i = 0; i < 400; ++i) {
        float w = SP_LAMBDA_MIN + (float)i + 0.5f;
        if (n == 1 || w <= wl[0]) target[i] = v[0];
        else if (w >= wl[n - 1]) target[i] = v[n - 1];
        else {
            while (seg + 2 < n && w >= wl[seg + 1]) ++seg;
            float h = wl[seg + 1] - wl[seg];
            target[i] = v[seg] + (h > 0.0f ? (w - wl[seg]) / h : 0.0f) * (v[seg + 1] - v[seg]);
        }
    }
}

static const int k_de_lights[3] = {SC_D65, SC_A, SC_F11};

void spv_measure(const SpVar *s, const float target[400], int refl, SpvReport *r) {
    float fit[400];
    const float hi = refl ? 1.0f : 1e30f;
    r->max_abs = 0.0f;
    for (int i = 0; i < 400; ++i) {
        fit[i] = spv_eval(s, SP_LAMBDA_MIN + (float)i + 0.5f, 0.0f, hi);
        float e = fabsf(fit[i] - target[i]);
        if (e > r->max_abs) r->max_abs = e;
    }
    r->max_de = 0.0f;
    for (int k = 0; k < 3; ++k) {
        double e = sc_de_refl(k_de_lights[k], 0.0f, target, fit);
        if (e > r->max_de) r->max_de = (float)e;
    }
    r->kind = s->kind;
    r->nknots = s->kind == SPV_CURVE ? s->curve.n : 0;
}

/* ---- cosine series --------------------------------------------------------------------- */
float spv_cosine_eval(const float *c, int terms, float nm) {
    float x = cosf(3.14159265f * (nm - SP_LAMBDA_MIN) * 0.0025f), t0 = 1.0f, t1 = x, s = c[0];
    if (terms > 1) s += c[1] * x;
    for (int k = 2; k < terms; ++k) {
        float t = 2.0f * x * t1 - t0;
        s += c[k] * t;
        t0 = t1; t1 = t;
    }
    return s;
}

void spv_cosine_fit(const float target[400], int terms, float *coef) {
    enum { MAXT = 32 };
    if (terms > MAXT) terms = MAXT;
    double g[MAXT][MAXT + 1];
    for (int j = 0; j < terms; ++j) {
        for (int k = 0; k <= terms; ++k) g[j][k] = 0.0;
    }
    for (int i = 0; i < 400; ++i) {
        double t = 3.14159265358979323846 * (i + 0.5) / 400.0, b[MAXT];
        for (int k = 0; k < terms; ++k) b[k] = cos(k * t);
        for (int j = 0; j < terms; ++j) {
            for (int k = 0; k < terms; ++k) g[j][k] += b[j] * b[k];
            g[j][terms] += b[j] * target[i];
        }
    }
    for (int i = 0; i < terms; ++i) { /* Gauss-Jordan with partial pivoting */
        int p = i;
        for (int r = i + 1; r < terms; ++r) if (fabs(g[r][i]) > fabs(g[p][i])) p = r;
        for (int q = 0; q <= terms; ++q) { double t = g[i][q]; g[i][q] = g[p][q]; g[p][q] = t; }
        double d = g[i][i];
        for (int q = 0; q <= terms; ++q) g[i][q] /= d;
        for (int r = 0; r < terms; ++r) {
            if (r == i) continue;
            double f = g[r][i];
            for (int q = 0; q <= terms; ++q) g[r][q] -= f * g[i][q];
        }
    }
    for (int k = 0; k < terms; ++k) coef[k] = (float)g[k][terms];
}

/* ---- knot curve ---------------------------------------------------------------------- */
/* Largest error over the cells covered by segments lo .. hi (inclusive). */
static float segments_error(const SpCurve *c, const float target[400], int lo, int hi, float hi_clamp) {
    float worst = 0.0f;
    float a = c->lam[lo], b = c->lam[hi + 1];
    for (int i = 0; i < 400; ++i) {
        float w = SP_LAMBDA_MIN + (float)i + 0.5f;
        if (w < a || w > b) continue;
        float v = fmaxf(0.0f, fminf(hi_clamp, spv_curve_eval(c, w)));
        float e = fabsf(v - target[i]);
        if (e > worst) worst = e;
    }
    return worst;
}

static void choose_modes(SpCurve *c, const float target[400], float hi_clamp) {
    for (int sweep = 0; sweep < 2; ++sweep) {
        for (int s = 0; s + 1 < c->n; ++s) {
            int lo = s > 0 ? s - 1 : 0, hi = s + 2 < c->n ? s + 1 : s;
            int best = c->mode[s];
            float best_e = 1e30f;
            const int order[3] = {SPV_LINEAR, SPV_HERMITE, SPV_HELD};
            for (int k = 0; k < 3; ++k) {
                c->mode[s] = (uint8_t)order[k];
                spv_curve_finish(c);
                float e = segments_error(c, target, lo, hi, hi_clamp);
                if (e < best_e - 1e-6f) { best_e = e; best = order[k]; }
            }
            c->mode[s] = (uint8_t)best;
        }
    }
    spv_curve_finish(c);
}

static void fit_curve(const float target[400], int refl, SpvBudget budget, int max_knots, SpVar *out) {
    const float hi = refl ? 1.0f : 1e30f;
    SpCurve *c = &out->curve;
    memset(out, 0, sizeof *out);
    out->kind = SPV_CURVE;
    if (max_knots > SPV_MAXK) max_knots = SPV_MAXK;
    if (max_knots < 2) max_knots = 2;
    c->n = 2;
    c->lam[0] = SP_LAMBDA_MIN + 0.5f; c->val[0] = target[0];
    c->lam[1] = SP_LAMBDA_MAX - 0.5f; c->val[1] = target[399];
    for (;;) {
        choose_modes(c, target, hi);
        SpvReport r;
        spv_measure(out, target, refl, &r);
        if ((r.max_abs <= budget.max_abs && r.max_de <= budget.max_de) || c->n >= max_knots) break;
        /* insert at the largest residual that is not already a knot */
        int at = -1;
        float worst = -1.0f;
        for (int i = 0; i < 400; ++i) {
            float w = SP_LAMBDA_MIN + (float)i + 0.5f, e = fabsf(fmaxf(0.0f, fminf(hi, spv_curve_eval(c, w))) - target[i]);
            /* A held (or Hermite) segment can mismatch next to a knot that no insertion there fixes
             * (a plateau after a held run: the largest residual then walks 1 nm at a time). Score a
             * cell by the better of the current form and the straight line between its knots, so a
             * knot goes where neither explains the data. */
            {
                int s = 0;
                while (s + 2 < c->n && c->lam[s + 1] <= w) ++s;
                float t = (w - c->lam[s]) / (c->lam[s + 1] - c->lam[s]);
                float el = fabsf(fmaxf(0.0f, fminf(hi, c->val[s] + t * (c->val[s + 1] - c->val[s]))) - target[i]);
                if (el < e) e = el;
            }
            int near_knot = 0;
            for (int k = 0; k < c->n; ++k) if (fabsf(c->lam[k] - w) < 0.25f) near_knot = 1;
            if (!near_knot && e > worst) { worst = e; at = i; }
        }
        if (at < 0 || worst <= 0.0f) break;
        float w = SP_LAMBDA_MIN + (float)at + 0.5f;
        int pos = 0;
        while (pos < c->n && c->lam[pos] < w) ++pos;
        for (int k = c->n; k > pos; --k) {
            c->lam[k] = c->lam[k - 1]; c->val[k] = c->val[k - 1]; c->mode[k] = c->mode[k - 1];
        }
        c->lam[pos] = w; c->val[pos] = target[at];
        /* the split segment keeps its mode on both halves; choose_modes revisits them */
        c->mode[pos] = c->mode[pos - 1];
        ++c->n;
    }
}

void spv_fit_auto(const float target[400], int refl, SpvBudget budget, int max_knots,
                  int allow_s8, int allow_curve, SpVar *out, SpvReport *report) {
    SpvReport rs, rc;
    SpVar s8, cv;
    int have_s8 = 0, have_cv = 0;
    memset(&rs, 0, sizeof rs); memset(&rc, 0, sizeof rc);
    if (allow_s8) {
        memset(&s8, 0, sizeof s8);
        s8.kind = SPV_S8;
        spv_cosine_fit(target, 8, s8.s8);
        spv_measure(&s8, target, refl, &rs);
        rs.met = rs.max_abs <= budget.max_abs && rs.max_de <= budget.max_de;
        have_s8 = 1;
        if (rs.met || !allow_curve) { *out = s8; *report = rs; return; }
    }
    if (allow_curve) {
        fit_curve(target, refl, budget, max_knots, &cv);
        spv_measure(&cv, target, refl, &rc);
        rc.met = rc.max_abs <= budget.max_abs && rc.max_de <= budget.max_de;
        have_cv = 1;
    }
    if (have_cv && (rc.met || !have_s8 || rc.max_de <= rs.max_de)) { *out = cv; *report = rc; }
    else { *out = s8; *report = rs; }
}
