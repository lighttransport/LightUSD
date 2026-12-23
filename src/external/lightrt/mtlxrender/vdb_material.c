#include "vdb_material.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mtlx_doc.h"
#include "mtlx_eval.h"
#include "spectrum_parse.h"
#include "tinyvdb_volume.h"

#define MAX_NODES 4096
#define LOBES 4
#define CHANNELS (6 + 3 * LOBES) /* absorption, emission, scattering per lobe; or density, soot, temperature */
#define TOL 1e-4f

typedef struct { VdbMaterial *m; int channel; float scale; } Baked; /* scale * max(channel, 0) */
struct VdbMaterial {
    MtlxDoc *doc;
    int node, light; /* light: light_volume, else volume */
    int grid[TVDB_BRICKS_FIELDS], ngrid;
    const char *name[TVDB_BRICKS_FIELDS];
    double w[3][4]; /* index to the file's space */
    float g[LOBES];
    int nlobe;
    Baked baked[3 * LV_MAX];
    int nbaked;
    /* the scans */
    pthread_mutex_t lock;
    int pass, nch, bad;
    float hi[CHANNELS], lo[CHANNELS], ghi[TVDB_BRICKS_FIELDS], glo[TVDB_BRICKS_FIELDS];
    char differ[CHANNELS][CHANNELS], other[CHANNELS][TVDB_BRICKS_FIELDS];
};

/* ---- the graph --------------------------------------------------------------------------- */
static const MtlxInput *input(const MtlxNode *n, const char *name) {
    for (int i = 0; i < n->ninput; i++)
        if (!strcmp(n->inputs[i].name, name)) return &n->inputs[i];
    return NULL;
}
static void number(ShadeContext *c, const MtlxNode *n, const char *name, int count, float *v) { /* v: the default */
    const MtlxInput *in = input(n, name);
    if (!in || (in->src_node < 0 && !in->has_value)) return;
    const MtlxValue x = mtlx_eval_input(c, in);
    for (int k = 0; k < count; k++) v[k] = count > 1 && x.type == MV_FLOAT ? x.v[0] : x.v[k];
}

typedef struct { const VdbMaterial *m; const float *v; } Fields;
static int geomprop(void *user, const char *name, MtlxType type, MtlxValue *out) {
    const Fields *f = (const Fields *)user;
    if (type != MV_FLOAT) return 0;
    for (int g = 0; g < f->m->ngrid; g++)
        if (!strcmp(name, f->m->name[g])) {
            memset(out, 0, sizeof *out);
            out->type = MV_FLOAT;
            out->v[0] = isfinite(f->v[g]) ? f->v[g] : 0.0f;
            return 1;
        }
    return 0;
}

/* The channels at a voxel. Runs on tinyvdb's threads. */
static void channels(VdbMaterial *m, const int32_t ijk[3], const float *values, float ch[CHANNELS]) {
    MtlxValue memo[m->doc->nnode];
    char done[m->doc->nnode];
    const Fields f = {m, values};
    float P[3];
    for (int r = 0; r < 3; r++) P[r] = (float)(m->w[r][0] * ijk[0] + m->w[r][1] * ijk[1] + m->w[r][2] * ijk[2] + m->w[r][3]);
    ShadeContext c;
    memset(&c, 0, sizeof c);
    c.doc = m->doc;
    c.P = v3_make(P[0], P[1], P[2]);
    c.Ns = c.Ng = c.V = v3_make(0, 0, 1);
    c.geomprop = geomprop;
    c.geomprop_user = (void *)(uintptr_t)&f;
    c.memo = memo;
    c.memo_done = done;
    const MtlxNode *n = &m->doc->nodes[m->node];
    for (int k = 0; k < CHANNELS; k++) ch[k] = 0.0f;
    if (m->light) {
        ch[0] = 1.0f;
        ch[2] = 2000.0f;
        mtlx_eval_begin(&c);
        number(&c, n, "density", 1, &ch[0]);
        number(&c, n, "soot", 1, &ch[1]);
        number(&c, n, "temperature", 1, &ch[2]);
        ch[1] = fminf(ch[1], 1.0f);
    } else {
        MtlxVolumeParams p;
        if (mtlx_eval_volume(&c, m->node, &p)) { __atomic_or_fetch(&m->bad, 1, __ATOMIC_RELAXED); return; }
        const float a[6] = {p.absorption.x, p.absorption.y, p.absorption.z, p.emission.x, p.emission.y, p.emission.z};
        memcpy(ch, a, sizeof a);
        for (int l = 0; l < p.lobe_count; l++) {
            const int known = __atomic_load_n(&m->nlobe, __ATOMIC_ACQUIRE);
            int k = 0;
            while (k < known && fabsf(m->g[k] - p.lobes[l].anisotropy) > 1e-6f) k++;
            if (k == known) { /* first scan only */
                pthread_mutex_lock(&m->lock);
                for (k = 0; k < m->nlobe && fabsf(m->g[k] - p.lobes[l].anisotropy) > 1e-6f; k++) {}
                if (k == m->nlobe && k < LOBES) { m->g[k] = p.lobes[l].anisotropy; __atomic_store_n(&m->nlobe, k + 1, __ATOMIC_RELEASE); }
                pthread_mutex_unlock(&m->lock);
                if (k == LOBES) { __atomic_or_fetch(&m->bad, 2, __ATOMIC_RELAXED); return; }
            }
            ch[6 + 3 * k] += p.lobes[l].scattering.x;
            ch[7 + 3 * k] += p.lobes[l].scattering.y;
            ch[8 + 3 * k] += p.lobes[l].scattering.z;
        }
    }
    for (int k = 0; k < CHANNELS; k++)
        if (!(ch[k] > 0.0f) || !isfinite(ch[k])) ch[k] = 0.0f;
}

static float bake(void *user, const int32_t ijk[3], const float *values) {
    const Baked *b = (const Baked *)user;
    float ch[CHANNELS];
    channels(b->m, ijk, values, ch);
    return b->scale * ch[b->channel];
}

/* First scan: the range of every channel and grid. Second: which are proportional. The result, a
 * constant, is thrown away. */
static float scan(void *user, const int32_t ijk[3], const float *values) {
    VdbMaterial *m = (VdbMaterial *)user;
    float ch[CHANNELS], v[TVDB_BRICKS_FIELDS];
    channels(m, ijk, values, ch);
    for (int g = 0; g < m->ngrid; g++) v[g] = isfinite(values[g]) ? values[g] : 0.0f;
    if (m->pass == 0) {
        pthread_mutex_lock(&m->lock);
        for (int k = 0; k < m->nch; k++) { m->hi[k] = fmaxf(m->hi[k], ch[k]); m->lo[k] = fminf(m->lo[k], ch[k]); }
        for (int g = 0; g < m->ngrid; g++) { m->ghi[g] = fmaxf(m->ghi[g], v[g]); m->glo[g] = fminf(m->glo[g], v[g]); }
        pthread_mutex_unlock(&m->lock);
        return 0.0f;
    }
    for (int a = 0; a < m->nch; a++) {
        if (!(m->hi[a] > 0.0f)) continue;
        const float x = ch[a] / m->hi[a];
        for (int b = 0; b < a; b++)
            if (m->hi[b] > 0.0f && fabsf(x - ch[b] / m->hi[b]) > TOL) m->differ[a][b] = 1;
        for (int g = 0; g < m->ngrid; g++) {
            float y = fmaxf(v[g], 0.0f) / m->ghi[g], z = x;
            if (m->light && a == 2) { /* a temperature may have an offset */
                y = (v[g] - m->glo[g]) / (m->ghi[g] - m->glo[g]);
                z = (ch[a] - m->lo[a]) / (m->hi[a] - m->lo[a]);
            }
            if (!(fabsf(z - y) <= TOL)) m->other[a][g] = 1;
        }
    }
    return 0.0f;
}

/* ---- spectra ----------------------------------------------------------------------------- */
static float d65_white(void) { /* D65 with luminance 1 */
    static float k;
    if (k > 0.0f) return k;
    double y = 0.0;
    for (int j = 0; j < 81; j++) y += SP_CMF[j][1] * sp_d65(SP_LAMBDA_MIN + 5.0f * (float)j);
    return k = (float)(SP_YBAR_INTEGRAL / (5.0 * y));
}
void vdb_part_rgb(VdbPart *p, int k, const float rgb[3]) {
    const float x = fmaxf(rgb[0], fmaxf(rgb[1], rgb[2]));
    float in[3], c[8];
    for (int j = 0; j < 3; j++) in[j] = x > 0.0f ? rgb[j] / x : 0.0f;
    sp_s8_from_rgb(in, c);
    for (int j = 0; j < VDB_NB; j++) {
        const float nm = SP_LAMBDA_MIN + 5.0f * (float)j;
        p->table[k][j] = x * sp_s8_eval(c, nm, 0.0f, 1.0f) * (k == 2 ? d65_white() * sp_d65(nm) : 1.0f);
    }
    for (int j = 0; j < 3; j++) p->rgb[k][j] = rgb[j];
}
/* the colour of a table: of the emitted light, or of the coefficient under D65 */
static void table_rgb(VdbPart *p, int k) {
    float xyz[3] = {0, 0, 0}, rgb[3];
    for (int j = 0; j < VDB_NB; j++)
        for (int c = 0; c < 3; c++) {
            const float w = k == 2 ? 1.0f : d65_white() * sp_d65(SP_LAMBDA_MIN + 5.0f * (float)j);
            xyz[c] += 5.0f * SP_CMF[j][c] * w * p->table[k][j] / SP_YBAR_INTEGRAL;
        }
    sp_xyz_to_rgb(xyz, rgb);
    for (int c = 0; c < 3; c++) p->rgb[k][c] = fmaxf(rgb[c], 0.0f);
}
/* a spectrum input of light_volume_spectral; 1 on an error */
static int spectrum(const MtlxDoc *d, const MtlxNode *n, const char *name, float flat, int refl, float out[VDB_NB]) {
    const MtlxInput *in = input(n, name);
    const char *text = NULL;
    char err[160], buf[32];
    snprintf(buf, sizeof buf, "%g", flat);
    if (!in) text = buf;
    else if (in->src_node >= 0) {
        const MtlxNode *up = &d->nodes[in->src_node];
        const MtlxInput *k = input(up, !strcmp(up->category, "spectrum_curve") ? "knots" : "value");
        if (!strcmp(up->category, "spectrum_curve") && k && k->value.s) text = k->value.s;
        else if (!strcmp(up->category, "spectrum8_constant") && k) { snprintf(buf, sizeof buf, "%g", k->value.v[0]); text = buf; }
    } else if (in->has_value && in->type == MV_SPECTRUM) text = in->value.s;
    SpVar v;
    SpvReport rep;
    SpvBudget budget;
    memset(&budget, 0, sizeof budget);
    budget.max_de = 0.5f;
    budget.max_abs = 0.01f;
    if (!text || spv_parse(text, refl, budget, &v, &rep, err, sizeof err)) {
        fprintf(stderr, "vdb: %s.%s: %s\n", n->name, name, text ? err : "must be a spectrum8 or spectrum_curve value");
        return 1;
    }
    for (int j = 0; j < VDB_NB; j++) out[j] = spv_eval(&v, SP_LAMBDA_MIN + 5.0f * (float)j, 0.0f, refl ? 1.0f : 1e30f);
    return 0;
}

/* ---- loading ----------------------------------------------------------------------------- */
static int is(const char *cat, const char *const *list) {
    for (; *list; list++)
        if (!strcmp(cat, *list)) return 1;
    return 0;
}
/* Marks what a node reads. Returns 1 if it varies in space, -1 after a message. */
static int visit(VdbMaterial *m, const VdbSpec *sp, const tvdb_file_t *f, int id, char *seen) {
    static const char *const surface[] = {"image", "tiledimage", "hextiledimage", "UsdUVTexture", "texcoord", "normal", "tangent", "bitangent",
                                          "viewdirection", "geomcolor", "ambientocclusion", "heighttonormal", "normalmap", "bump", NULL};
    const MtlxNode *n = &m->doc->nodes[id];
    if (seen[id]) return seen[id] == 2;
    seen[id] = 1;
    int varies = !strcmp(n->category, "position");
    if (is(n->category, surface)) {
        fprintf(stderr, "vdb: %s: node '%s' (%s) has no meaning inside a volume\n", sp->mtlx, n->name, n->category);
        return -1;
    }
    if (!strcmp(n->category, "geompropvalue")) {
        const MtlxInput *p = input(n, "geomprop");
        const char *name = p && p->value.s ? p->value.s : "";
        const int g = vdb_spec_grid(sp, f, name);
        int k = 0;
        if (g < 0 || n->type != MV_FLOAT) {
            fprintf(stderr, "vdb: %s: '%s' reads the field '%s', which must be a scalar grid of %s\n", sp->mtlx, n->name, name, sp->path);
            return -1;
        }
        while (k < m->ngrid && strcmp(m->name[k], name)) k++;
        if (k == TVDB_BRICKS_FIELDS) { fprintf(stderr, "vdb: %s reads more than %d grids\n", sp->mtlx, k); return -1; }
        if (k == m->ngrid) { m->grid[k] = g; m->name[k] = name; m->ngrid++; }
        varies = 1;
    }
    for (int i = 0; i < n->ninput; i++) {
        if (n->inputs[i].src_node < 0) {
            if (!n->inputs[i].has_connection || n->inputs[i].has_value) continue;
            fprintf(stderr, "vdb: %s: %s.%s is connected to nothing\n", sp->mtlx, n->name, n->inputs[i].name);
            return -1;
        }
        const int r = visit(m, sp, f, n->inputs[i].src_node, seen);
        if (r < 0) return r;
        varies |= r;
    }
    if (varies) seen[id] = 2;
    return varies;
}

static VdbField field(VdbMaterial *m, int ch, float scale) {
    VdbField r;
    memset(&r, 0, sizeof r);
    if (!(m->hi[ch] > 0.0f)) return r;
    const int temp = m->light && ch == 2;
    if (temp && m->hi[ch] - m->lo[ch] <= TOL * m->hi[ch]) {
        r.kind = VDB_FIELD_CONSTANT;
        r.offset = m->hi[ch];
        return r;
    }
    for (int g = 0; g < m->ngrid; g++) {
        const float lo = temp ? m->glo[g] : 0.0f;
        if (m->other[ch][g] || !(m->ghi[g] > lo)) continue;
        if (temp && lo < 0.0f) continue; /* the tree stores no negative values */
        r.kind = VDB_FIELD_GRID;
        r.grid = m->grid[g];
        r.scale = scale * (m->hi[ch] - (temp ? m->lo[ch] : 0.0f)) / (m->ghi[g] - lo);
        r.offset = temp ? m->lo[ch] - r.scale * lo : 0.0f;
        return r;
    }
    Baked *b = &m->baked[m->nbaked++];
    b->m = m;
    b->channel = ch;
    b->scale = scale;
    r.kind = VDB_FIELD_MAP;
    r.map = bake;
    r.user = b;
    r.scale = 1.0f;
    return r;
}

static int light_part(VdbMaterial *m, const VdbSpec *sp, const char *seen, VdbPart *p) {
    const MtlxNode *n = &m->doc->nodes[m->node];
    const int spectral = !strcmp(n->category, "light_volume_spectral");
    static const char *const vary[] = {"density", "soot", "temperature", NULL};
    for (int i = 0; i < n->ninput; i++)
        if (n->inputs[i].src_node >= 0 && seen[n->inputs[i].src_node] == 2 && !is(n->inputs[i].name, vary)) {
            fprintf(stderr, "vdb: %s: %s.%s must not vary in space (density, soot and temperature may)\n", sp->mtlx, n->name, n->inputs[i].name);
            return 1;
        }
    MtlxValue memo[m->doc->nnode];
    char done[m->doc->nnode];
    ShadeContext c;
    memset(&c, 0, sizeof c);
    c.doc = m->doc;
    c.memo = memo;
    c.memo_done = done;
    mtlx_eval_begin(&c);
    float ext = 1.0f, em = 0.0f, ec[3] = {1, 1, 1}, al[3] = {0.9f, 0.9f, 0.9f}, mc[3] = {1, 1, 1}, ta[VDB_NB];
    p->ks = p->ks_exponent = p->bb = 1.0f;
    number(&c, n, "extinction", 1, &ext);
    number(&c, n, "emission", 1, &em);
    number(&c, n, "anisotropy", 1, &p->g0);
    number(&c, n, "anisotropy2", 1, &p->g1);
    number(&c, n, "anisotropy_mix", 1, &p->gw);
    number(&c, n, "soot_absorption", 1, &p->ks);
    number(&c, n, "soot_exponent", 1, &p->ks_exponent);
    number(&c, n, "blackbody_intensity", 1, &p->bb);
    ext = fmaxf(ext, 0.0f) * sp->density_scale;
    em = fmaxf(em, 0.0f) * sp->density_scale;
    p->ks = fmaxf(p->ks, 0.0f) * sp->density_scale;
    p->bb = fmaxf(p->bb, 0.0f);
    p->gw = fminf(fmaxf(p->gw, 0.0f), 1.0f);
    if (spectral) {
        if (spectrum(m->doc, n, "extinction_color", 1.0f, 0, p->table[1]) || spectrum(m->doc, n, "scattering_albedo", 0.9f, 1, ta) ||
            spectrum(m->doc, n, "emission_color", 1.0f, 0, p->table[2])) return 1;
    } else {
        number(&c, n, "extinction_color", 3, ec);
        number(&c, n, "scattering_albedo", 3, al);
        number(&c, n, "emission_color", 3, mc);
        for (int j = 0; j < 3; j++) {
            ec[j] = fmaxf(ec[j], 0.0f);
            al[j] = fminf(fmaxf(al[j], 0.0f), 1.0f);
            mc[j] = fmaxf(mc[j], 0.0f);
        }
        vdb_part_rgb(p, 0, al);
        memcpy(ta, p->table[0], sizeof ta);
        vdb_part_rgb(p, 1, ec);
        vdb_part_rgb(p, 2, mc);
    }
    for (int j = 0; j < VDB_NB; j++) {
        const float e = ext * p->table[1][j];
        p->table[1][j] = e * ta[j];
        p->table[0][j] = e - p->table[1][j];
        p->table[2][j] *= em;
    }
    if (spectral) for (int k = 0; k < 3; k++) table_rgb(p, k);
    else for (int j = 0; j < 3; j++) {
        p->rgb[0][j] = ext * ec[j] * (1.0f - al[j]);
        p->rgb[1][j] = ext * ec[j] * al[j];
        p->rgb[2][j] = em * mc[j];
    }
    p->rho = field(m, 0, 1.0f);
    if (p->ks > 0.0f) p->soot = field(m, 1, 1.0f);
    if (p->soot.kind != VDB_FIELD_NONE) p->temp = field(m, 2, 1.0f);
    return 0;
}

/* A `volume`: channels that are proportional share a density. */
static int stock_parts(VdbMaterial *m, const VdbSpec *sp, VdbPart *part, int cap) {
    char used[CHANNELS] = {0};
    int n = 0;
    for (int a = 0; a < m->nch; a++) {
        if (used[a] || !(m->hi[a] > 0.0f)) continue;
        float k[2 + LOBES][3] = {{0}}; /* absorption, emission, lobes */
        for (int b = a; b < m->nch; b++) {
            if (used[b] || !(m->hi[b] > 0.0f) || (b > a && m->differ[b][a])) continue;
            used[b] = 1;
            k[b / 3][b % 3] = m->hi[b] * sp->density_scale;
        }
        int first = 1;
        for (int l = 0; l < LOBES; l++) {
            const float s = k[2 + l][0] + k[2 + l][1] + k[2 + l][2];
            if (s <= 0.0f && !(first && l == LOBES - 1)) continue;
            if (n == cap) { fprintf(stderr, "vdb: %s: the volume needs more than %d densities\n", sp->mtlx, LV_MAX); return -1; }
            VdbPart *p = &part[n++];
            float sum[3];
            memset(p, 0, sizeof *p);
            memcpy(sum, k[2 + l], sizeof sum);
            p->g0 = p->g1 = m->g[l];
            for (int q = l + 1; q < LOBES && s > 0.0f; q++) { /* a second lobe of the same colour */
                const float w = (k[2 + q][0] + k[2 + q][1] + k[2 + q][2]) / s;
                int same = w > 0.0f;
                for (int j = 0; j < 3; j++) same = same && fabsf(k[2 + q][j] - w * k[2 + l][j]) <= TOL * w * s;
                if (!same) continue;
                for (int j = 0; j < 3; j++) { sum[j] += k[2 + q][j]; k[2 + q][j] = 0.0f; }
                p->g1 = m->g[q];
                p->gw = w / (1.0f + w);
                break;
            }
            vdb_part_rgb(p, 1, sum);
            if (first) { vdb_part_rgb(p, 0, k[0]); vdb_part_rgb(p, 2, k[1]); }
            p->rho = field(m, a, 1.0f / m->hi[a]);
            first = 0;
        }
    }
    return n;
}

int vdb_material_load(const VdbSpec *sp, tvdb_file_t *f, VdbPart *part, int cap, VdbMaterial **out) {
    VdbMaterial *m = (VdbMaterial *)calloc(1, sizeof *m);
    *out = m;
    if (!m) return -1;
    pthread_mutex_init(&m->lock, NULL);
    m->doc = sp->mtlx_xml ? mtlx_load_string(sp->mtlx_xml) : mtlx_load(sp->mtlx);
    if (!m->doc) { fprintf(stderr, "vdb: cannot read %s\n", sp->mtlx); return -1; }
    if (m->doc->nnode > MAX_NODES) { fprintf(stderr, "vdb: %s has more than %d nodes\n", sp->mtlx, MAX_NODES); return -1; }
    static const char *const kinds[] = {"light_volume", "light_volume_spectral", "volume", NULL};
    m->node = -1;
    for (int i = 0; i < m->doc->nmat && m->node < 0; i++)
        if (m->doc->mats[i].volume_node >= 0 && (!sp->material[0] || !strcmp(m->doc->mats[i].name, sp->material))) m->node = m->doc->mats[i].volume_node;
    for (int pass = 0; pass < 2; pass++) /* those of nodegraphs last: they may be the bodies of definitions */
        for (int i = 0; i < m->doc->nnode && m->node < 0; i++) {
            const MtlxNode *q = &m->doc->nodes[i];
            if ((pass == 0 && q->graph_id >= 0) || (sp->material[0] && strcmp(q->name, sp->material))) continue;
            int at = i;
            for (int k = 0; k < 32 && !strcmp(m->doc->nodes[at].category, "input") && m->doc->nodes[at].ninput == 1 && m->doc->nodes[at].inputs[0].src_node >= 0; k++)
                at = m->doc->nodes[at].inputs[0].src_node; /* an expanded custom node */
            if (is(m->doc->nodes[at].category, kinds)) m->node = at;
        }
    if (m->node < 0 || !is(m->doc->nodes[m->node].category, kinds)) {
        fprintf(stderr, "vdb: %s has no volume shader%s%s (light_volume, light_volume_spectral or volume)\n", sp->mtlx,
                sp->material[0] ? " named " : "", sp->material);
        return -1;
    }
    m->light = strcmp(m->doc->nodes[m->node].category, "volume") != 0;
    char seen[MAX_NODES] = {0};
    if (visit(m, sp, f, m->node, seen) < 0) return -1;
    tvdb_error_t err = {0};
    if (!m->ngrid) { /* fills the density grid's voxels */
        const int g = vdb_spec_grid(sp, f, sp->density[0] ? sp->density : "density");
        m->grid[0] = g > 0 ? g : 0;
        if (!f->num_grids) return -1;
        m->name[0] = f->grids[m->grid[0]].descriptor.grid_name;
        m->ngrid = 1;
    }
    const tvdb_grid_t *more[TVDB_BRICKS_FIELDS];
    for (int g = 0; g < m->ngrid; g++) {
        if (!f->grids[m->grid[g]].tree.nodes && tvdb_read_grid(f, (size_t)m->grid[g], &err) != TVDB_OK) {
            fprintf(stderr, "vdb: %s: grid '%s': %s\n", sp->path, m->name[g], err.message);
            return -1;
        }
        if (g) more[g - 1] = &f->grids[m->grid[g]];
    }
    tvdb_grid_info_t info;
    if (tvdb_grid_get_info(&f->grids[m->grid[0]], &info, &err) != TVDB_OK) { fprintf(stderr, "vdb: %s: %s\n", sp->path, err.message); return -1; }
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 4; c++) m->w[r][c] = info.index_to_world[r][c];
    m->nch = m->light ? 3 : CHANNELS;
    for (int k = 0; k < CHANNELS; k++) m->lo[k] = 1e30f;
    for (int g = 0; g < m->ngrid; g++) { m->glo[g] = 1e30f; m->ghi[g] = -1e30f; }
    for (m->pass = 0; m->pass < 2; m->pass++) {
        tvdb_bricks none;
        const tvdb_bricks_options opt = {.bits = 8, .map = scan, .map_user = m, .more = more, .num_more = m->ngrid - 1};
        if (tvdb_bricks_create(&f->grids[m->grid[0]], &opt, &none, &err) != TVDB_OK) {
            fprintf(stderr, "vdb: %s with %s: %s\n", sp->mtlx, sp->path, err.message);
            return -1;
        }
        tvdb_bricks_free(&none);
        if (m->bad) {
            fprintf(stderr, "vdb: %s: '%s' %s\n", sp->mtlx, m->doc->nodes[m->node].name,
                    m->bad & 1 ? "uses a VDF, EDF or node that is not supported" : "has more than 4 phase functions; anisotropy must not vary in space");
            return -1;
        }
    }
    if (!m->light) return stock_parts(m, sp, part, cap);
    if (cap < 1) { fprintf(stderr, "vdb: at most %d volumes\n", LV_MAX); return -1; }
    memset(&part[0], 0, sizeof part[0]);
    return light_part(m, sp, seen, &part[0]) ? -1 : 1;
}

const int *vdb_material_grids(const VdbMaterial *m, int *n) { *n = m->ngrid; return m->grid; }

void vdb_material_free(VdbMaterial *m) {
    if (!m) return;
    if (m->doc) mtlx_free(m->doc);
    pthread_mutex_destroy(&m->lock);
    free(m);
}
