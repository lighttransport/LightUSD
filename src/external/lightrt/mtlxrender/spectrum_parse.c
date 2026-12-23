#include "spectrum_parse.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXTOK 2048

static int fail(char *err, int cap, const char *msg) {
    if (err && cap > 0) snprintf(err, (size_t)cap, "%s", msg);
    return 1;
}

int spv_parse(const char *text, int refl, SpvBudget budget, SpVar *out, SpvReport *report,
              char *err, int errcap) {
    memset(out, 0, sizeof *out);
    if (report) memset(report, 0, sizeof *report);
    if (!text) return fail(err, errcap, "empty spectrum");
    int fit = 0, ncolon = 0, ntok = 0;
    float wl[MAXTOK], val[MAXTOK];
    char mode[MAXTOK];
    const char *p = text;
    while (*p && (isspace((unsigned char)*p) || *p == ',')) ++p;
    int enc = 0; /* 0 auto, 1 cosine8, 2 knots */
    if (!strncmp(p, "fit", 3) && (isspace((unsigned char)p[3]) || p[3] == ',')) {
        fit = 1; p += 3;
        for (;;) { /* options: tol=<dE00>  abs=<max abs error>  enc=auto|cosine8|knots */
            while (*p && (isspace((unsigned char)*p) || *p == ',')) ++p;
            if (!strncmp(p, "tol=", 4)) { budget.max_de = strtof(p + 4, (char **)&p); }
            else if (!strncmp(p, "abs=", 4)) { budget.max_abs = strtof(p + 4, (char **)&p); }
            else if (!strncmp(p, "enc=", 4)) {
                p += 4;
                if (!strncmp(p, "auto", 4)) { enc = 0; p += 4; }
                else if (!strncmp(p, "cosine8", 7)) { enc = 1; p += 7; }
                else if (!strncmp(p, "knots", 5)) { enc = 2; p += 5; }
                else return fail(err, errcap, "enc= is auto, cosine8 or knots");
            } else break;
        }
    }
    float plain[MAXTOK];
    int nplain = 0;
    for (;;) {
        while (*p && (isspace((unsigned char)*p) || *p == ',')) ++p;
        if (!*p) break;
        char *end;
        float a = strtof(p, &end);
        if (end == p) return fail(err, errcap, "expected a number");
        if (*end == ':') {
            if (ntok >= MAXTOK) return fail(err, errcap, "too many knots");
            char *e2;
            float b = strtof(end + 1, &e2);
            if (e2 == end + 1) return fail(err, errcap, "expected a value after ':'");
            char m = 'l';
            if (*e2 == ':') {
                m = (char)tolower((unsigned char)e2[1]);
                if (m != 'l' && m != 'h' && m != 'c') return fail(err, errcap, "segment mode must be l, h or c");
                e2 += 2;
            }
            if (ntok > 0 && !(a > wl[ntok - 1])) return fail(err, errcap, "wavelengths must increase");
            wl[ntok] = a; val[ntok] = b; mode[ntok] = m;
            ++ntok; ++ncolon;
            p = e2;
        } else {
            if (nplain >= MAXTOK) return fail(err, errcap, "too many numbers");
            plain[nplain++] = a;
            p = end;
        }
    }
    if (ncolon && nplain) return fail(err, errcap, "mixed plain numbers and knots");
    if (!ncolon) {
        out->kind = SPV_S8;
        if (nplain == 1) { sp_s8_flat(plain[0], out->s8); return 0; }
        if (nplain == 8) { memcpy(out->s8, plain, sizeof out->s8); return 0; }
        return fail(err, errcap, "a spectrum is 1 value, 8 coefficients or wavelength:value knots");
    }
    if (ntok < 2 && !fit) return fail(err, errcap, "a knot curve needs at least two knots");
    if (fit) {
        float t[400];
        spv_resample(wl, val, ntok, t);
        SpvReport r;
        spv_fit_auto(t, refl, budget, SPV_MAXK, enc != 2, enc != 1, out, report ? report : &r);
        return 0;
    }
    if (ntok > SPV_MAXK) return fail(err, errcap, "too many knots (use 'fit' for dense samples)");
    out->kind = SPV_CURVE;
    SpCurve *c = &out->curve;
    c->n = ntok;
    for (int i = 0; i < ntok; ++i) {
        c->lam[i] = wl[i]; c->val[i] = val[i];
        c->mode[i] = mode[i] == 'h' ? SPV_HELD : mode[i] == 'c' ? SPV_HERMITE : SPV_LINEAR;
    }
    spv_curve_finish(c);
    if (report) { report->kind = SPV_CURVE; report->nknots = ntok; report->met = 1; }
    return 0;
}
