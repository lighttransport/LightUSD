/* vdb_material.h - MaterialX volume shaders over the grids of a .vdb file, as parts that
 * light_volume.h can trace: `light_volume` and `light_volume_spectral` (EXT-007), and `volume` with
 * absorption_vdf, anisotropic_vdf, their sums, mixes and products. `geompropvalue` nodes read the
 * grids by name. Used by vdb_volume.c. */
#ifndef VDB_MATERIAL_H_
#define VDB_MATERIAL_H_

#include "light_volume.h"
#include "tinyvdb_bricks.h"
#include "vdb_volume.h"

typedef struct {
    enum { VDB_FIELD_NONE, VDB_FIELD_GRID, VDB_FIELD_MAP, VDB_FIELD_CONSTANT } kind;
    int grid;            /* GRID: the grid itself; its value is offset + scale * v */
    float scale, offset; /* CONSTANT: offset */
    tvdb_bricks_map map; /* MAP: a grid computed voxel by voxel */
    void *user;
} VdbField;

/* One volume of the kernel. Coefficients per unit of length where the density is 1. */
typedef struct {
    VdbField rho, soot, temp;
    float table[3][VDB_NB], rgb[3][3]; /* absorption, scattering, emission */
    float ks, ks_exponent, bb;         /* soot absorption at 560 nm where soot is 1, black-body factor */
    float g0, g1, gw;
    int normalize; /* soot is 1 where the grid is highest, and kelvin (0: as in VdbSpec) is its temperature there */
    float kelvin;
} VdbPart;

typedef struct VdbMaterial VdbMaterial;
/* The volume shader sp->mtlx [sp->material] on the grids of f, which it decodes as needed. Fills
 * part[] (at most cap) and returns how many, or -1 after a message. The grids a MAP reads are
 * vdb_material_grids. */
int vdb_material_load(const VdbSpec *sp, tvdb_file_t *f, VdbPart *part, int cap, VdbMaterial **out);
const int *vdb_material_grids(const VdbMaterial *m, int *n);
void vdb_material_free(VdbMaterial *m);

/* Coefficient k (0 absorption, 1 scattering, 2 emission) of a part from linear Rec.709 */
void vdb_part_rgb(VdbPart *p, int k, const float rgb[3]);

#endif
