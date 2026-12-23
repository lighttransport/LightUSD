#include "vdb_volume.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spectral.h"
#include "tinyvdb_bricks.h"
#include "vdb_material.h"

const char vdb_usage[] =
    "  --vdb <file.vdb>       add a volume (up to 8); the options below change the last one:\n"
    "  --vdb-density <s>      extinction per world unit where the density grid is 1 (default 1)\n"
    "  --vdb-color r,g,b      relative extinction (default 1,1,1)\n"
    "  --vdb-albedo r,g,b     scattering albedo (default 0.9,0.9,0.9)\n"
    "  --vdb-g g[,g2,w]       phase function: Henyey-Greenstein g, or w of g2 and 1 - w of g (default 0)\n"
    "  --vdb-fire <s>         hot soot: absorption per world unit where the temperature is highest\n"
    "  --vdb-kelvin <K>       temperature of the grid's largest value (default: the values are kelvin, or\n"
    "                         2200 if none reaches 500)\n"
    "  --vdb-soot-exponent a  soot absorption ~ wavelength^-a (default 1)\n"
    "  --vdb-emission <s>     factor on the emission (default 1; 2000 K has luminance 1)\n"
    "  --vdb-grid <name>      density grid; --vdb-temperature-grid <name>\n"
    "  --vdb-mtlx <file.mtlx>  its light_volume or volume shader instead of the options above, but\n"
    "                         --vdb-density scales it; --vdb-material <name> if there are several\n"
    "  --vdb-scale <s>, --vdb-rotate-x <deg>, then --vdb-move x,y,z, or --vdb-center x,y,z: where\n"
    "                         the middle of the volume goes\n";

void vdb_spec_defaults(VdbSpec *s) {
    memset(s, 0, sizeof *s);
    s->density_scale = s->emission = s->scale = s->soot_exponent = 1.0f;
    for (int c = 0; c < 3; c++) { s->color[c] = 1.0f; s->albedo[c] = 0.9f; }
}

int vdb_option(int argc, char **argv, int i, VdbSpec *specs, int *n) {
    const char *a = argv[i];
    if (strncmp(a, "--vdb", 5)) return 0;
    const char *v = i + 1 < argc ? argv[i + 1] : NULL;
    if (!v) { fprintf(stderr, "%s: missing value\n", a); return -1; }
    if (!strcmp(a, "--vdb")) {
        if (*n >= LV_MAX) { fprintf(stderr, "--vdb: at most %d volumes\n", LV_MAX); return -1; }
        vdb_spec_defaults(&specs[*n]);
        if (strlen(v) >= sizeof specs[0].path) { fprintf(stderr, "--vdb: path too long\n"); return -1; }
        strcpy(specs[(*n)++].path, v);
        return 2;
    }
    if (*n == 0) { fprintf(stderr, "%s: no --vdb before it\n", a); return -1; }
    VdbSpec *s = &specs[*n - 1];
    float *f = NULL;
    int want = 1, got;
    float x[3] = {0, 0, 0};
    if (!strcmp(a, "--vdb-grid") || !strcmp(a, "--vdb-temperature-grid")) {
        snprintf(a[6] == 'g' ? s->density : s->temperature, sizeof s->density, "%s", v);
        return 2;
    }
    if (!strcmp(a, "--vdb-mtlx") || !strcmp(a, "--vdb-material")) {
        const size_t cap = a[7] == 't' ? sizeof s->mtlx : sizeof s->material;
        if ((size_t)snprintf(a[7] == 't' ? s->mtlx : s->material, cap, "%s", v) >= cap) { fprintf(stderr, "%s: too long\n", a); return -1; }
        return 2;
    }
    if (!strcmp(a, "--vdb-density")) f = &s->density_scale;
    else if (!strcmp(a, "--vdb-color")) { f = s->color; want = 3; }
    else if (!strcmp(a, "--vdb-albedo")) { f = s->albedo; want = 3; }
    else if (!strcmp(a, "--vdb-g")) f = &s->g0;
    else if (!strcmp(a, "--vdb-fire")) f = &s->fire;
    else if (!strcmp(a, "--vdb-kelvin")) f = &s->kelvin;
    else if (!strcmp(a, "--vdb-soot-exponent")) f = &s->soot_exponent;
    else if (!strcmp(a, "--vdb-emission")) f = &s->emission;
    else if (!strcmp(a, "--vdb-scale")) f = &s->scale;
    else if (!strcmp(a, "--vdb-rotate-x")) f = &s->rotate_x;
    else if (!strcmp(a, "--vdb-move")) { f = s->move; want = 3; s->center = 0; }
    else if (!strcmp(a, "--vdb-center")) { f = s->move; want = 3; s->center = 1; }
    else return 0;
    got = sscanf(v, "%f,%f,%f", &x[0], &x[1], &x[2]);
    int ok = got == want || (f == &s->g0 && got == 3);
    for (int c = 0; c < 3; c++) ok = ok && isfinite(x[c]);
    if (f == s->albedo) for (int c = 0; c < 3; c++) ok = ok && x[c] >= 0.0f && x[c] <= 1.0f;
    if (f == s->color) for (int c = 0; c < 3; c++) ok = ok && x[c] >= 0.0f;
    if (f == &s->g0) ok = ok && fabsf(x[0]) < 1.0f && fabsf(x[1]) < 1.0f && x[2] >= 0.0f && x[2] <= 1.0f;
    if (f == &s->density_scale || f == &s->fire || f == &s->emission || f == &s->kelvin) ok = ok && x[0] >= 0.0f;
    if (f == &s->scale) ok = ok && x[0] > 0.0f;
    if (!ok) { fprintf(stderr, "%s: invalid value '%s'\n", a, v); return -1; }
    if (f == &s->g0) { s->g0 = x[0]; s->g1 = x[1]; s->gw = x[2]; }
    else for (int c = 0; c < want; c++) f[c] = x[c];
    return 2;
}

#define VDB_BB_N 481
#define VDB_BB_STEP 25.0f
typedef struct { tvdb_bricks b[3 * LV_MAX]; int n; float bb[3 * VDB_BB_N]; } Own;

int vdb_spec_grid(const VdbSpec *s, const void *file, const char *name) {
    const tvdb_file_t *f = (const tvdb_file_t *)file;
    int nth = 0;
    for (int k = 0; k < s->nfield; k++)
        if (!strcmp(s->field[k].name, name)) { name = s->field[k].grid; nth = s->field[k].index; break; }
    for (size_t g = 0; g < f->num_grids; g++) {
        const char *q = f->grids[g].descriptor.grid_name;
        if (!strcmp(q ? q : "", name) && nth-- == 0) return (int)g;
    }
    return -1;
}

static int find_grid(const VdbSpec *sp, const tvdb_file_t *f, const char *name, const char *standard, int any) {
    if (sp->nfield) return vdb_spec_grid(sp, f, name[0] ? name : standard); /* a host names all fields */
    for (int pass = 0; pass < (name[0] ? 1 : any ? 2 : 1); pass++)
        for (size_t g = 0; g < f->num_grids; g++) {
            const tvdb_grid_descriptor_t *d = &f->grids[g].descriptor;
            const char *type = d->grid_type ? d->grid_type : "";
            const int scalar = strstr(type, "float") || strstr(type, "double");
            if (pass == 0 ? d->grid_name && !strcmp(d->grid_name, name[0] ? name : standard) : scalar) return (int)g;
        }
    return -1;
}

/* A field of a part as a brick tree in out; top: its largest value, before the field's scale. */
static int load_field(Own *own, tvdb_file_t *f, const VdbField *in, const VdbMaterial *mat, const char *use, VdbSpec *sp, size_t limit,
                      LvField *out, float *top, VdbVolumes *v) {
    tvdb_error_t err = {0};
    const tvdb_grid_t *more[TVDB_BRICKS_FIELDS];
    int nmore = 0, gi = in->grid;
    if (in->kind == VDB_FIELD_MAP) {
        const int *g = vdb_material_grids(mat, &nmore);
        gi = g[0];
        nmore--;
        for (int k = 0; k < nmore; k++) more[k] = &f->grids[g[k + 1]];
    }
    const char *name = in->kind == VDB_FIELD_MAP ? use : f->grids[gi].descriptor.grid_name;
    tvdb_bricks *b = &own->b[own->n];
    if (!f->grids[gi].tree.nodes && tvdb_read_grid(f, (size_t)gi, &err) != TVDB_OK) {
        fprintf(stderr, "vdb: %s: grid '%s': %s\n", sp->path, name, err.message);
        return 1;
    }
    static const struct { int bits, stride; } steps[] = {{32, 1}, {16, 1}, {8, 1}, {16, 2}, {8, 2}, {8, 4}};
    tvdb_status_t st = TVDB_ERROR_OUT_OF_MEMORY;
    int k;
    for (k = 0; k < 6; k++) {
        const tvdb_bricks_options opt = {.bits = steps[k].bits, .stride = steps[k].stride, .max_bytes = limit,
                                         .map = in->map, .map_user = in->user, .more = more, .num_more = nmore};
        st = tvdb_bricks_create(&f->grids[gi], &opt, b, &err);
        if (st != TVDB_ERROR_OUT_OF_MEMORY) break;
    }
    if (st != TVDB_OK) {
        fprintf(stderr, "vdb: %s: grid '%s': %s\n", sp->path, name, err.message);
        return 1;
    }
    v->field[v->nfield].f = out;
    v->field[v->nfield].tops = b->tops;
    v->field[v->nfield].nodes = b->nodes;
    v->field[v->nfield].bricks = b->bricks;
    v->nfield++;
    own->n++;
    v->bytes += b->bytes;
    if (k) fprintf(stderr, "vdb: grid '%s' stored in %d bits%s to fit %.0f MB\n", name, steps[k].bits,
                   steps[k].stride == 4 ? " at a quarter of the resolution" : steps[k].stride == 2 ? " at half the resolution" : "", (double)limit / 1048576);
    out->g = b->view;
    *top = b->max_value;
    /* world = move + scale * Rx * file */
    const double a = sp->rotate_x * (3.14159265358979323846 / 180.0), c = cos(a), s = sin(a);
    double w[3][4], x = 1e30;
    for (int j = 0; j < 4; j++) {
        const double *const m[3] = {b->index_to_world[0], b->index_to_world[1], b->index_to_world[2]};
        w[0][j] = sp->scale * m[0][j];
        w[1][j] = sp->scale * (c * m[1][j] - s * m[2][j]);
        w[2][j] = sp->scale * (s * m[1][j] + c * m[2][j]);
    }
    if (sp->center) { /* the first grid decides, for all grids of the file */
        for (int r = 0; r < 3; r++)
            for (int j = 0; j < 4; j++) sp->move[r] -= (float)(w[r][j] * (j < 3 ? 0.5 * ((double)b->view.box_lo[j] + b->view.box_hi[j]) : 1.0));
        sp->center = 0;
    }
    for (int r = 0; r < 3; r++) w[r][3] += sp->move[r];
    double inv[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}; /* of xform */
    if (sp->placed) {
        const double *m = sp->xform;
        double z[3][4];
        for (int r = 0; r < 3; r++)
            for (int j = 0; j < 4; j++) z[r][j] = m[4 * r] * w[0][j] + m[4 * r + 1] * w[1][j] + m[4 * r + 2] * w[2][j] + (j == 3 ? m[4 * r + 3] : 0.0);
        memcpy(w, z, sizeof w);
        const double det = m[0] * (m[5] * m[10] - m[6] * m[9]) - m[1] * (m[4] * m[10] - m[6] * m[8]) + m[2] * (m[4] * m[9] - m[5] * m[8]);
        if (!(fabs(det) > 1e-300) || !isfinite(det)) { fprintf(stderr, "vdb: %s: singular transform\n", sp->path); return 1; }
        for (int r = 0; r < 3; r++)
            for (int j = 0; j < 3; j++) {
                const int a = (j + 1) % 3, e = (j + 2) % 3, p = (r + 1) % 3, q = (r + 2) % 3;
                inv[4 * r + j] = (m[4 * a + p] * m[4 * e + q] - m[4 * a + q] * m[4 * e + p]) / det;
            }
        for (int r = 0; r < 3; r++) inv[4 * r + 3] = -(inv[4 * r] * m[3] + inv[4 * r + 1] * m[7] + inv[4 * r + 2] * m[11]);
    }
    /* inverse: index = file^-1 * Rx^T * (world - move) / scale */
    for (int r = 0; r < 3; r++) {
        const double *m = b->world_to_index[r];
        const double q[3] = {m[0] / sp->scale, (c * m[1] - s * m[2]) / sp->scale, (s * m[1] + c * m[2]) / sp->scale};
        const double off = m[3] - q[0] * sp->move[0] - q[1] * sp->move[1] - q[2] * sp->move[2];
        for (int j = 0; j < 4; j++) out->w2i[4 * r + j] = (float)(q[0] * inv[j] + q[1] * inv[4 + j] + q[2] * inv[8 + j] + (j == 3 ? off : 0.0));
    }
    for (int j = 0; j < 3; j++) x = fmin(x, sqrt(w[0][j] * w[0][j] + w[1][j] * w[1][j] + w[2][j] * w[2][j]));
    v->voxel = v->voxel > 0.0f ? fminf(v->voxel, (float)x) : (float)x;
    for (int q = 0; q < 8; q++)
        for (int r = 0; r < 3; r++) {
            const double p = w[r][3] + w[r][0] * (q & 1 ? out->g.box_hi[0] : out->g.box_lo[0]) +
                             w[r][1] * (q & 2 ? out->g.box_hi[1] : out->g.box_lo[1]) + w[r][2] * (q & 4 ? out->g.box_hi[2] : out->g.box_lo[2]);
            v->bmin[r] = fminf(v->bmin[r], (float)p);
            v->bmax[r] = fmaxf(v->bmax[r], (float)p);
        }
    fprintf(stderr, "vdb: %s: %s'%s' %zu bricks, %.1f MB, largest value %.4g\n", sp->path, in->kind == VDB_FIELD_MAP ? "computed " : "", name,
            b->bricks, (double)b->bytes / 1048576, b->max_value);
    return 0;
}

/* What the options describe, without a material. */
static int option_part(const VdbSpec *sp, const tvdb_file_t *f, VdbPart *p) {
    const int fire = sp->fire > 0.0f;
    const int gd = find_grid(sp, f, sp->density, "density", !fire), gt = fire ? find_grid(sp, f, sp->temperature, "temperature", 0) : -1;
    if ((gd < 0 && (!fire || sp->density[0])) || (fire && gt < 0)) {
        fprintf(stderr, "vdb: %s has no %s grid '%s'; it has:", sp->path, fire && gt < 0 ? "temperature" : "density",
                fire && gt < 0 ? sp->temperature : sp->density);
        for (size_t g = 0; g < f->num_grids; g++) fprintf(stderr, " %s", f->grids[g].descriptor.grid_name);
        fprintf(stderr, "\n");
        return -1;
    }
    float c[2][3], sum[VDB_NB];
    memset(p, 0, sizeof *p);
    for (int j = 0; j < 3; j++) { c[0][j] = sp->color[j]; c[1][j] = fminf(sp->albedo[j], 1.0f); }
    vdb_part_rgb(p, 0, c[0]);
    memcpy(sum, p->table[0], sizeof sum);
    vdb_part_rgb(p, 1, c[1]);
    for (int j = 0; j < VDB_NB; j++) {
        p->table[1][j] *= sp->density_scale * sum[j];
        p->table[0][j] = fmaxf(sp->density_scale * sum[j] - p->table[1][j], 0.0f);
    }
    for (int j = 0; j < 3; j++) {
        p->rgb[1][j] = sp->density_scale * c[0][j] * c[1][j];
        p->rgb[0][j] = sp->density_scale * c[0][j] - p->rgb[1][j];
    }
    p->g0 = sp->g0; p->g1 = sp->g1; p->gw = sp->gw;
    if (gd >= 0) { p->rho.kind = VDB_FIELD_GRID; p->rho.grid = gd; p->rho.scale = 1.0f; }
    if (fire) {
        p->soot.kind = p->temp.kind = VDB_FIELD_GRID;
        p->soot.grid = p->temp.grid = gt;
        p->soot.scale = p->temp.scale = 1.0f;
        p->ks = sp->fire;
        p->ks_exponent = sp->soot_exponent;
        p->bb = sp->emission;
        p->normalize = 1;
        p->kelvin = sp->kelvin;
    }
    return 1;
}

static int same_grid(const VdbField *a, const VdbField *b) { return a->kind == VDB_FIELD_GRID && b->kind == VDB_FIELD_GRID && a->grid == b->grid; }

int vdb_volumes_load(VdbVolumes *v, const VdbSpec *specs, int n, size_t budget) {
    memset(v, 0, sizeof *v);
    Own *own = (Own *)calloc(1, sizeof *own);
    tvdb_file_t *files = (tvdb_file_t *)calloc(LV_MAX, sizeof *files);
    VdbMaterial *mats[LV_MAX] = {0};
    VdbPart *part = (VdbPart *)calloc(LV_MAX, sizeof *part);
    if (!own || !files || !part) { free(own); free(files); free(part); return 1; }
    v->own = own;
    for (int r = 0; r < 3; r++) { v->bmin[r] = 1e30f; v->bmax[r] = -1e30f; }
    int count[LV_MAX] = {0}, first[LV_MAX] = {0}, total = 0, grids = 0, bad = 0, opened = 0;
    for (int i = 0; i < n && !bad; i++) {
        tvdb_error_t err = {0};
        if ((specs[i].data ? tvdb_file_open_memory(&files[i], (const uint8_t *)specs[i].data, specs[i].size, NULL, &err)
                           : tvdb_file_open(&files[i], specs[i].path, NULL, &err)) != TVDB_OK) {
            fprintf(stderr, "vdb: cannot open %s: %s\n", specs[i].path, err.message);
            bad = 1;
            break;
        }
        opened = i + 1;
        first[i] = total;
        count[i] = specs[i].mtlx[0] || specs[i].mtlx_xml ? vdb_material_load(&specs[i], &files[i], part + total, LV_MAX - total, &mats[i])
                   : total < LV_MAX ? option_part(&specs[i], &files[i], part + total) : -1;
        if (count[i] < 0) { bad = 1; break; }
        for (int k = total; k < total + count[i]; k++) {
            const VdbPart *p = &part[k];
            grids += p->rho.kind != VDB_FIELD_NONE;
            grids += p->soot.kind != VDB_FIELD_NONE;
            grids += p->temp.kind > VDB_FIELD_NONE && p->temp.kind != VDB_FIELD_CONSTANT && !same_grid(&p->soot, &p->temp);
        }
        total += count[i];
    }
    for (int i = 0; i < n && !bad; i++) {
        VdbSpec one = specs[i], *sp = &one;
        for (int k = first[i]; k < first[i] + count[i] && !bad; k++) {
            const VdbPart *p = &part[k];
            LvVolume *lv = &v->lv.v[k];
            float top = 0.0f;
#define LIMIT (budget ? (budget > v->bytes ? budget - v->bytes : 1) / (size_t)(grids > 0 ? grids-- : 1) + 1 : 0)
            lv->soot_max = 1.0f;
            if (p->rho.kind != VDB_FIELD_NONE) {
                bad |= load_field(own, &files[i], &p->rho, mats[i], "density", sp, LIMIT, &lv->rho, &top, v);
                memcpy(v->table[k], p->table, sizeof p->table);
                memcpy(v->rgb[k], p->rgb, sizeof p->rgb);
                for (int q = 0; q < 3; q++) {
                    for (int j = 0; j < VDB_NB; j++) v->table[k][q][j] *= p->rho.scale;
                    for (int j = 0; j < 3; j++) v->rgb[k][q][j] *= p->rho.scale;
                }
            }
            if (!bad && p->soot.kind != VDB_FIELD_NONE) {
                bad |= load_field(own, &files[i], &p->soot, mats[i], "soot", sp, LIMIT, &lv->soot, &top, v);
                lv->temp_is_soot = same_grid(&p->soot, &p->temp);
                lv->soot_max = p->normalize ? top : 1.0f / p->soot.scale;
                lv->t_scale = p->temp.scale;
                lv->t_off = p->temp.offset;
                if (p->normalize) {
                    const float kelvin = p->kelvin > 0.0f ? p->kelvin : top >= 500.0f ? 0.0f : 2200.0f;
                    lv->t_scale = kelvin > 0.0f && top > 0.0f ? kelvin / top : 1.0f;
                    fprintf(stderr, "vdb: the largest temperature is %.0f K\n", lv->t_scale * top);
                } else if (!bad && !lv->temp_is_soot && p->temp.kind != VDB_FIELD_CONSTANT && p->temp.kind != VDB_FIELD_NONE)
                    bad |= load_field(own, &files[i], &p->temp, mats[i], "temperature", sp, LIMIT, &lv->temp, &top, v);
                v->ks[k] = p->ks;
                v->ks_exponent[k] = p->ks_exponent;
            }
#undef LIMIT
            if (lv->soot_max <= 0.0f) lv->soot_max = 1.0f;
            lv->bb = p->bb;
            lv->g0 = p->g0; lv->g1 = p->g1; lv->gw = p->gw;
            v->lv.n = k + 1;
        }
    }
    for (int i = 0; i < LV_MAX; i++) vdb_material_free(mats[i]);
    for (int i = 0; i < opened; i++) tvdb_file_close(&files[i]);
    free(files);
    free(part);
    if (bad) { vdb_volumes_free(v); return 1; }
    /* black body: luminance 1 at LV_BB_REF; in RGB, the colour of the spectrum, negative parts cut */
    double y = 0;
    for (int j = 0; j <= 80; j++) y += SP_CMF[j][1] * lv_planck(SP_LAMBDA_MIN + 5.0f * (float)j, LV_BB_REF);
    v->lv.bb_norm = (float)(SP_YBAR_INTEGRAL / (5.0 * y));
    for (int t = 1; t < VDB_BB_N; t++) {
        float xyz[3] = {0, 0, 0}, rgb[3];
        for (int j = 0; j <= 80; j++)
            for (int c = 0; c < 3; c++)
                xyz[c] += 5.0f * SP_CMF[j][c] * v->lv.bb_norm * lv_planck(SP_LAMBDA_MIN + 5.0f * (float)j, VDB_BB_STEP * (float)t) / SP_YBAR_INTEGRAL;
        sp_xyz_to_rgb(xyz, rgb);
        for (int c = 0; c < 3; c++) own->bb[3 * t + c] = fmaxf(rgb[c], 0.0f);
    }
    v->lv.bb = own->bb; /* a spectral renderer sets this to NULL */
    v->lv.bb_n = VDB_BB_N;
    v->lv.bb_step = VDB_BB_STEP;
    return 0;
}

void vdb_volumes_free(VdbVolumes *v) {
    Own *own = (Own *)v->own;
    if (own) for (int i = 0; i < own->n; i++) tvdb_bricks_free(&own->b[i]);
    free(own);
    memset(v, 0, sizeof *v);
}
