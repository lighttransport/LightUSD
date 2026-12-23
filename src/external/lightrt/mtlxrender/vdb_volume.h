/* vdb_volume.h - .vdb files as LightVolume media (light_volume.h), for mtlxrender and
 * spectral_pt. Needs deps/tinyvdb (vendor_deps.sh). */
#ifndef VDB_VOLUME_H_
#define VDB_VOLUME_H_

#include <stddef.h>

#include "light_volume.h"
#include "spectral.h"

#define VDB_NB 81 /* 380 to 780 nm in steps of 5 */

typedef struct {
    char path[1024];
    char mtlx[1024], material[128]; /* a MaterialX volume shader (vdb_material.h); of the rest, only density_scale and the placement then apply */
    char density[128], temperature[128]; /* grid names; "": density / temperature, or the first scalar grid */
    float density_scale;  /* extinction per world unit where the grid is 1 */
    float color[3];       /* relative extinction per channel or, spectral, as a smooth spectrum */
    float albedo[3];
    float g0, g1, gw;
    float fire;           /* soot absorption per world unit where the temperature grid is highest; 0: none */
    float soot_exponent;  /* absorption ~ wavelength^-exponent */
    float emission;       /* factor on the black body's radiance */
    int lamp;             /* sample what glows as a light (1); 0: only rays that meet it find it */
    float kelvin;         /* temperature of the grid's largest value; 0: the values are kelvin, or 2200 if none reaches 500 */
    float scale, move[3]; /* world = move + scale * (the file's world) */
    int center;           /* move is where the middle of the volume goes */
    float rotate_x;       /* degrees, first: -90 turns z up into y up */
    /* for a host with a scene of its own (usdVol): */
    int placed;           /* xform (rows, 3x4), after the placement above, leads to the world */
    double xform[12];
    const void *data;     /* the file's bytes, borrowed; path then only names it */
    size_t size;
    const char *mtlx_xml; /* the document, borrowed; mtlx then only names it */
    int nfield;           /* fields by other names than their grids', the index-th grid called grid */
    struct { char name[64], grid[128]; int index; } field[8];
} VdbSpec;

typedef struct VdbVolumes {
    LvScene lv;
    float table[LV_MAX][3][VDB_NB], rgb[LV_MAX][3][3]; /* absorption, scattering, emission at density 1 */
    float ks[LV_MAX], ks_exponent[LV_MAX];             /* soot absorption at 560 nm */
    float bmin[3], bmax[3];
    float voxel; /* smallest voxel size, world units */
    size_t bytes;
    struct { LvField *f; size_t tops, nodes, bricks, cells; } field[3 * LV_MAX]; /* the grids in lv, for copying them to a GPU */
    int nfield;
    void *own;
} VdbVolumes;

/* The coefficients one path sees: at three wavelengths, or in R, G and B (nm = NULL). */
LV_FN void vdb_lanes(const VdbVolumes *v, const float *nm, LvLanes L[LV_MAX]) {
    for (int j = 0; j < 3; j++) {
        const float l = nm ? nm[j] : j == 0 ? 610.0f : j == 1 ? 550.0f : 465.0f;
        const float x = fminf(fmaxf((l - 380.0f) * 0.2f, 0.0f), (float)(VDB_NB - 1) - 1e-3f);
        const int k = (int)x;
        const float f = x - (float)k;
        for (int i = 0; i < v->lv.n; i++) {
            float c[3];
            for (int q = 0; q < 3; q++) c[q] = nm ? v->table[i][q][k] * (1.0f - f) + v->table[i][q][k + 1] * f : v->rgb[i][q][j];
            L[i].st[j] = c[0] + c[1];
            L[i].ss[j] = c[1];
            L[i].em[j] = c[2];
            L[i].ks[j] = v->ks[i] > 0.0f ? v->ks[i] * powf(560.0f / l, v->ks_exponent[i]) : 0.0f;
        }
    }
}

#ifdef __cplusplus
extern "C" {
#endif
void vdb_spec_defaults(VdbSpec *s);
int vdb_spec_grid(const VdbSpec *s, const void *tvdb_file, const char *name); /* the grid a field is, or -1 */
/* 0 on success. budget: bytes for all grids, 0 = no limit; above it values are stored in 16 or 8
 * bits, then at half the resolution, each with a message. */
int vdb_volumes_load(VdbVolumes *v, const VdbSpec *specs, int n, size_t budget);
void vdb_volumes_free(VdbVolumes *v);
/* A command line option "--vdb..." at argv[i]; returns how many arguments it takes, 0 if it is
 * none, -1 on an error. "--vdb file" starts a new volume, the others change the last one. */
int vdb_option(int argc, char **argv, int i, VdbSpec *specs, int *n);
extern const char vdb_usage[];
#ifdef __cplusplus
}
#endif

#endif
