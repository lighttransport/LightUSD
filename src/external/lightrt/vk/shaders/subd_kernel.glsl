// subd_kernel.glsl -- GLSL port of lightrt_subd_kernel.h (ray / bicubic Bezier
// patch intersection by Bezier clipping, JCGT 4(1) 2015, Tejima et al.).
//
// Mirrors the C kernel statement by statement; keep the two in step
// (scripts/check_subd_glsl.sh greps the shared constants). GLSL has no
// pointers, so the per-invocation working patches are module-scope arrays:
//   g_rp  ray-space patch of the current BVH ref
//   g_src input of the clip loop (g_rp, or a half-domain child of it)
//   g_mp  cropped sub-patch, g_tp the rotated copy
// Every float result that the C code computes in a fixed order is `precise`,
// which forbids the compiler from contracting it into an fma or reassociating
// it, so Vulkan hits agree with the CPU kernel to rounding.
//
// The includer must declare:
//   float subd_patch_cp(uint pid, uint k)    control point float k (0..47)
//   uint  subd_patch_wcp(uint pid)           transition-edge bits
//
// SPDX-License-Identifier: Apache-2.0

#define LRT_SUBD_CLIP_STACK 40
#define LRT_SUBD_MAX_CLIP_LEVEL 32
#define LRT_SUBD_BVH_STACK 64
#define LRT_SUBD_CLIP_START_LEVEL 4
#define LRT_SUBD_SPLIT_RATIO 0.4
#define LRT_SUBD_UV_EPS (1.0 / 32.0)
#define LRT_SUBD_EDGE_U0 1u
#define LRT_SUBD_EDGE_U1 2u
#define LRT_SUBD_EDGE_V0 4u
#define LRT_SUBD_EDGE_V1 8u

float g_rp[48];
float g_src[48];
float g_mp[48];
float g_tp[48];

struct subd_prm {
  float eps;
  float uv_margin;
  int max_level;
  int any_hit;
  float margin;
};

struct subd_res {
  float t, u, v;
  int level;
  uint fail;
};

// Reversal-invariant crop of one coordinate of a cubic to [s, t].
void subd_crop1(float p0, float p1, float p2, float p3,
                float s, float t, out float r0, out float r1, out float r2, out float r3) {
  precise float T = 1.0 - s;
  precise float S = 1.0 - t;
  precise float ss = 1.0 - T;
  precise float tt = 1.0 - S;
  precise float a0 = (p0 * (T * T) * T + p3 * (ss * ss) * ss) +
                     (p1 * (ss * T) * (3.0 * T) + p2 * (ss * ss) * (3.0 * T));
  precise float a1 = (p0 * (T * T) * S + p3 * (ss * ss) * tt) +
                     (p1 * T * (2.0 * (S * ss) + T * tt) +
                      p2 * ss * (2.0 * (tt * T) + (ss * S)));
  precise float a2 = (p3 * (tt * tt) * ss + p0 * (S * S) * T) +
                     (p2 * tt * (2.0 * (ss * S) + tt * T) +
                      p1 * S * (2.0 * (T * tt) + (S * ss)));
  precise float a3 = (p3 * (tt * tt) * tt + p0 * (S * S) * S) +
                     (p2 * (S * tt) * (3.0 * tt) + p1 * (S * S) * (3.0 * tt));
  r0 = a0; r1 = a1; r2 = a2; r3 = a3;
}

// g_mp = crop(g_src) (rows along u first, then columns).
void subd_crop_src_to_mp(float u0, float u1, float v0, float v1) {
  for (int k = 0; k < 48; ++k) g_mp[k] = g_src[k];
  if (!(u0 == 0.0 && u1 == 1.0)) {
    for (int j = 0; j < 4; ++j)
      for (int c = 0; c < 3; ++c) {
        int b = j * 12 + c;
        float r0, r1, r2, r3;
        subd_crop1(g_mp[b], g_mp[b + 3], g_mp[b + 6], g_mp[b + 9], u0, u1, r0, r1, r2, r3);
        g_mp[b] = r0; g_mp[b + 3] = r1; g_mp[b + 6] = r2; g_mp[b + 9] = r3;
      }
  }
  if (!(v0 == 0.0 && v1 == 1.0)) {
    for (int i = 0; i < 4; ++i)
      for (int c = 0; c < 3; ++c) {
        int b = i * 3 + c;
        float r0, r1, r2, r3;
        subd_crop1(g_mp[b], g_mp[b + 12], g_mp[b + 24], g_mp[b + 36], v0, v1, r0, r1, r2, r3);
        g_mp[b] = r0; g_mp[b + 12] = r1; g_mp[b + 24] = r2; g_mp[b + 36] = r3;
      }
  }
}

// g_src = crop(g_rp) for the conservative half-domain retry.
void subd_crop_rp_to_src(float u0, float u1, float v0, float v1) {
  for (int k = 0; k < 48; ++k) g_src[k] = g_rp[k];
  for (int j = 0; j < 4; ++j)
    for (int c = 0; c < 3; ++c) {
      int b = j * 12 + c;
      float r0, r1, r2, r3;
      subd_crop1(g_src[b], g_src[b + 3], g_src[b + 6], g_src[b + 9], u0, u1, r0, r1, r2, r3);
      g_src[b] = r0; g_src[b + 3] = r1; g_src[b + 6] = r2; g_src[b + 9] = r3;
    }
  for (int i = 0; i < 4; ++i)
    for (int c = 0; c < 3; ++c) {
      int b = i * 3 + c;
      float r0, r1, r2, r3;
      subd_crop1(g_src[b], g_src[b + 12], g_src[b + 24], g_src[b + 36], v0, v1, r0, r1, r2, r3);
      g_src[b] = r0; g_src[b + 12] = r1; g_src[b + 24] = r2; g_src[b + 36] = r3;
    }
}

void subd_basis(float t, out float b[4]) {
  precise float s = 1.0 - t;
  precise float b0 = s * s * s;
  precise float b1 = 3.0 * t * s * s;
  precise float b2 = 3.0 * t * t * s;
  precise float b3 = t * t * t;
  b[0] = b0; b[1] = b1; b[2] = b2; b[3] = b3;
}

// z of g_mp at (u, v) (the C kernel's lrt_subd_eval P[2]).
float subd_eval_mp_z(float u, float v) {
  float bu[4], bv[4];
  subd_basis(u, bu);
  subd_basis(v, bv);
  precise float z = 0.0;
  for (int j = 0; j < 4; ++j)
    for (int i = 0; i < 4; ++i) {
      precise float w = bu[i] * bv[j];
      z += w * g_mp[(4 * j + i) * 3 + 2];
    }
  return z;
}

void subd_ray_frame(vec3 d, out vec3 mx, out vec3 my) {
  int plane = 0;
  if (abs(d[1]) < abs(d[plane])) plane = 1;
  if (abs(d[2]) < abs(d[plane])) plane = 2;
  vec3 x = vec3(plane == 0 ? 1.0 : 0.0, plane == 1 ? 1.0 : 0.0, plane == 2 ? 1.0 : 0.0);
  precise vec3 y = vec3(d[1] * x[2] - d[2] * x[1], d[2] * x[0] - d[0] * x[2],
                        d[0] * x[1] - d[1] * x[0]);
  precise float il = 1.0 / sqrt(y[0] * y[0] + y[1] * y[1] + y[2] * y[2]);
  y = vec3(y[0] * il, y[1] * il, y[2] * il);
  precise vec3 xx = vec3(y[1] * d[2] - y[2] * d[1], y[2] * d[0] - y[0] * d[2],
                         y[0] * d[1] - y[1] * d[0]);
  mx = xx;
  my = y;
}

// g_rp = world patch pid in ray space.
void subd_to_ray_space(uint pid, vec3 org, vec3 mx, vec3 my, vec3 d) {
  for (int k = 0; k < 16; ++k) {
    precise float x = subd_patch_cp(pid, uint(3 * k)) - org[0];
    precise float y = subd_patch_cp(pid, uint(3 * k + 1)) - org[1];
    precise float z = subd_patch_cp(pid, uint(3 * k + 2)) - org[2];
    precise float a = mx[0] * x + mx[1] * y + mx[2] * z;
    precise float b = my[0] * x + my[1] * y + my[2] * z;
    precise float c = d[0] * x + d[1] * y + d[2] * z;
    g_rp[3 * k + 0] = a;
    g_rp[3 * k + 1] = b;
    g_rp[3 * k + 2] = c;
  }
}

// g_tp = g_mp rotated so (dx, dy) lies on +x.
void subd_rotate_mp(float dx, float dy) {
  precise float l2 = dx * dx + dy * dy;
  float cx = 1.0, cy = 0.0;
  if (l2 > 1e-36) {
    precise float il = 1.0 / sqrt(l2);
    precise float a = dx * il;
    precise float b = dy * il;
    cx = a;
    cy = b;
  }
  for (int k = 0; k < 16; ++k) {
    float x = g_mp[3 * k], y = g_mp[3 * k + 1];
    precise float a = cx * x + cy * y;
    precise float b = -cy * x + cx * y;
    g_tp[3 * k + 0] = a;
    g_tp[3 * k + 1] = b;
    g_tp[3 * k + 2] = g_mp[3 * k + 2];
  }
}

void subd_minmax_tp(out vec3 mn, out vec3 mx, float margin) {
  mn = vec3(g_tp[0], g_tp[1], g_tp[2]);
  mx = mn;
  for (int k = 1; k < 16; ++k)
    for (int c = 0; c < 3; ++c) {
      float q = g_tp[3 * k + c];
      mn[c] = q < mn[c] ? q : mn[c];
      mx[c] = q > mx[c] ? q : mx[c];
    }
  precise vec3 a = mn - vec3(margin);
  precise vec3 b = mx + vec3(margin);
  mn = a;
  mx = b;
}

void subd_minmax_src(out vec3 mn, out vec3 mx, float margin) {
  mn = vec3(g_src[0], g_src[1], g_src[2]);
  mx = mn;
  for (int k = 1; k < 16; ++k)
    for (int c = 0; c < 3; ++c) {
      float q = g_src[3 * k + c];
      mn[c] = q < mn[c] ? q : mn[c];
      mx[c] = q > mx[c] ? q : mx[c];
    }
  precise vec3 a = mn - vec3(margin);
  precise vec3 b = mx + vec3(margin);
  mn = a;
  mx = b;
}

float subd_rp_zmin() {
  float z = g_rp[2];
  for (int k = 1; k < 16; ++k) z = g_rp[3 * k + 2] < z ? g_rp[3 * k + 2] : z;
  return z;
}

bool subd_hull_range(float y[4], out vec2 rng) {
  rng = vec2(0.0);
  float x[4] = float[4](0.0, 1.0 / 3.0, 2.0 / 3.0, 1.0);
  float t0 = 2.0, t1 = -1.0;
  for (int i = 0; i < 4; ++i) {
    if (y[i] == 0.0) {
      t0 = x[i] < t0 ? x[i] : t0;
      t1 = x[i] > t1 ? x[i] : t1;
    }
    for (int j = i + 1; j < 4; ++j) {
      if ((y[i] < 0.0 && y[j] > 0.0) || (y[i] > 0.0 && y[j] < 0.0)) {
        precise float r = y[i] / (y[i] - y[j]);
        precise float c = x[i] + (x[j] - x[i]) * r;
        t0 = c < t0 ? c : t0;
        t1 = c > t1 ? c : t1;
      }
    }
  }
  if (t0 > t1) return false;
  rng = vec2(t0, t1);
  return true;
}

bool subd_clip_range(int dir, float tol, out vec2 outr) {
  outr = vec2(0.0);
  float t0 = 1.0, t1 = 0.0;
  for (int a = 0; a < 4; ++a) {
    float y[4], ylo[4], yhi[4];
    vec2 rng;
    bool inside = true;
    for (int b = 0; b < 4; ++b) {
      int i = dir == 0 ? b : a;
      int j = dir == 0 ? a : b;
      y[b] = g_tp[(4 * j + i) * 3 + 1];
      precise float lo_ = y[b] + tol;
      precise float hi_ = y[b] - tol;
      ylo[b] = lo_;
      yhi[b] = hi_;
      if (abs(y[b]) > tol) inside = false;
    }
    bool got = false;
    float r0 = 1.0, r1 = 0.0;
    if (subd_hull_range(ylo, rng)) {
      r0 = rng[0] < r0 ? rng[0] : r0;
      r1 = rng[1] > r1 ? rng[1] : r1;
      got = true;
    }
    if (subd_hull_range(yhi, rng)) {
      r0 = rng[0] < r0 ? rng[0] : r0;
      r1 = rng[1] > r1 ? rng[1] : r1;
      got = true;
    }
    if (inside) {
      r0 = 0.0;
      r1 = 1.0;
    } else if (got) {
      if (abs(y[0]) <= tol) r0 = 0.0;
      if (abs(y[3]) <= tol) r1 = 1.0;
    } else {
      if (abs(y[0]) <= tol || abs(y[3]) <= tol) {
        r0 = abs(y[0]) <= tol ? 0.0 : 1.0;
        r1 = abs(y[3]) <= tol ? 1.0 : 0.0;
        if (r0 > r1) return false;
      } else {
        return false;
      }
    }
    t0 = r0 < t0 ? r0 : t0;
    t1 = r1 > t1 ? r1 : t1;
  }
  outr = vec2(t0, t1);
  return true;
}

float subd_lerp(float a, float b, float u) {
  precise float t = 1.0 - (1.0 - u);
  precise float s = 1.0 - t;
  precise float r = s * a + t * b;
  return r;
}

vec3 subd_mp_pt(int i, int j) {
  int b = (4 * j + i) * 3;
  return vec3(g_mp[b], g_mp[b + 1], g_mp[b + 2]);
}

bool subd_bilinear(vec3 p00, vec3 p10, vec3 p01, vec3 p11, float zmin, float zmax,
                   float margin, out float t, out float u, out float v) {
  t = 0.0; u = 0.0; v = 0.0;
  precise vec3 a = vec3(p11[0] - p10[0] - p01[0] + p00[0], p11[1] - p10[1] - p01[1] + p00[1],
                        p11[2] - p10[2] - p01[2] + p00[2]);
  precise vec3 b = p10 - p00;
  precise vec3 c = p01 - p00;
  vec3 d = p00;
  float A1 = a[0], B1 = b[0], C1 = c[0], D1 = d[0];
  float A2 = a[1], B2 = b[1], C2 = c[1], D2 = d[1];
  precise float F1 = A2 * C1 - A1 * C2;
  precise float F2 = A2 * D1 - A1 * D2 + B2 * C1 - B1 * C2;
  precise float F3 = B2 * D1 - B1 * D2;
  float root[2];
  int nroot = 0;
  if (abs(F1) <= 1.175494351e-38) {
    if (abs(F2) <= 1.175494351e-38) return false;
    precise float r = -F3 / F2;
    root[nroot++] = r;
  } else {
    precise float D = F2 * F2 - 4.0 * F1 * F3;
    if (D < 0.0) return false;
    if (D == 0.0) {
      precise float r = -0.5 * F2 / F1;
      root[nroot++] = r;
    } else {
      precise float sq = sqrt(D);
      precise float q = -0.5 * (F2 + (F2 >= 0.0 ? sq : -sq));
      precise float r0 = q / F1;
      root[nroot++] = r0;
      if (q != 0.0) {
        precise float r1 = F3 / q;
        root[nroot++] = r1;
      }
    }
  }
  bool hit = false;
  for (int r = 0; r < nroot; ++r) {
    float vv = root[r];
    if (!(vv >= -margin && vv <= 1.0 + margin)) continue;
    vv = vv < 0.0 ? 0.0 : (vv > 1.0 ? 1.0 : vv);
    precise float aa = vv * A2 + B2;
    precise float bb = vv * (A2 - A1) + B2 - B1;
    float uu;
    if (abs(bb) >= abs(aa)) {
      if (bb == 0.0) continue;
      precise float q = (vv * (C1 - C2) + D1 - D2) / bb;
      uu = q;
    } else {
      precise float q = (-vv * C2 - D2) / aa;
      uu = q;
    }
    if (!(uu >= -margin && uu <= 1.0 + margin)) continue;
    uu = uu < 0.0 ? 0.0 : (uu > 1.0 ? 1.0 : uu);
    precise float tt = (uu * vv) * a[2] + uu * b[2] + vv * c[2] + d[2];
    if (zmin <= tt && tt <= zmax) {
      t = tt;
      u = uu;
      v = vv;
      zmax = tt;
      hit = true;
    }
  }
  return hit;
}

uint subd_edge_bits(float u0, float u1, float v0, float v1) {
  return (u0 == 0.0 ? LRT_SUBD_EDGE_U0 : 0u) | (u1 == 1.0 ? LRT_SUBD_EDGE_U1 : 0u) |
         (v0 == 0.0 ? LRT_SUBD_EDGE_V0 : 0u) | (v1 == 1.0 ? LRT_SUBD_EDGE_V1 : 0u);
}

bool subd_leaf(float u0, float u1, float v0, float v1, float zmin, float zmax,
               subd_prm prm, int level, inout subd_res res) {
  bool hit = false;
  float bu = 0.0, bv = 0.0;
  const float third = 1.0 / 3.0;
  for (int j = 0; j < 3; ++j) {
    for (int i = 0; i < 3; ++i) {
      float t, u, v;
      if (subd_bilinear(subd_mp_pt(i, j), subd_mp_pt(i + 1, j), subd_mp_pt(i, j + 1),
                        subd_mp_pt(i + 1, j + 1), zmin, zmax, prm.uv_margin, t, u, v)) {
        precise float i0 = float(i) * third, i1 = float(i + 1) * third;
        precise float j0 = float(j) * third, j1 = float(j + 1) * third;
        bu = subd_lerp(i0, i1, u);
        bv = subd_lerp(j0, j1, v);
        zmax = t;
        hit = true;
      }
    }
  }
  if (!hit) {
    res.fail |= subd_edge_bits(u0, u1, v0, v1);
    return false;
  }
  res.t = subd_eval_mp_z(bu, bv);
  res.u = subd_lerp(u0, u1, bu);
  res.v = subd_lerp(v0, v1, bv);
  res.level = level;
  return true;
}

struct subd_entry {
  float u0, u1, v0, v1;
  int level;
  int dir;
};

// Bezier clipping of the ray-space patch in g_src within [zmin, zmax].
bool subd_clip(float zmin, float zmax, subd_prm prm, inout subd_res res) {
  vec3 mn, mx;
  precise float m_eps = prm.eps * 1e-3;
  {
    float s = 0.0;
    for (int k = 0; k < 16; ++k) {
      float ax = abs(g_src[3 * k]), ay = abs(g_src[3 * k + 1]);
      s = ax > s ? ax : s;
      s = ay > s ? ay : s;
    }
    precise float ss = s * 3.814697265625e-06;
    m_eps = ss > m_eps ? ss : m_eps;
    m_eps = prm.margin > m_eps ? prm.margin : m_eps;
  }
  subd_minmax_src(mn, mx, m_eps);
  precise float conv = prm.eps + 2.0 * m_eps;
  if (0.0 < mn[0] || mx[0] < 0.0 || 0.0 < mn[1] || mx[1] < 0.0 || mx[2] < zmin ||
      zmax < mn[2])
    return false;

  int max_level = prm.max_level;
  if (max_level > LRT_SUBD_MAX_CLIP_LEVEL) max_level = LRT_SUBD_MAX_CLIP_LEVEL;
  if (max_level < 1) max_level = 1;

  subd_entry st[LRT_SUBD_CLIP_STACK];
  int sp = 0;
  st[0] = subd_entry(0.0, 1.0, 0.0, 1.0, 0, 0);
  sp = 1;
  bool hit = false;
  precise float tol = 0.25 * m_eps;
  while (sp > 0) {
    subd_entry e = st[--sp];
    subd_crop_src_to_mp(e.u0, e.u1, e.v0, e.v1);
    if (e.dir == 0) {
      precise float lx = (g_mp[36] - g_mp[0]) + (g_mp[45] - g_mp[9]);
      precise float ly = (g_mp[37] - g_mp[1]) + (g_mp[46] - g_mp[10]);
      subd_rotate_mp(lx, ly);
    } else {
      precise float lx = (g_mp[9] - g_mp[0]) + (g_mp[45] - g_mp[36]);
      precise float ly = (g_mp[10] - g_mp[1]) + (g_mp[46] - g_mp[37]);
      subd_rotate_mp(lx, ly);
    }
    subd_minmax_tp(mn, mx, m_eps);
    if (0.0 < mn[0] || mx[0] < 0.0 || 0.0 < mn[1] || mx[1] < 0.0 || mx[2] < zmin ||
        zmax < mn[2]) {
      res.fail |= subd_edge_bits(e.u0, e.u1, e.v0, e.v1);
      continue;
    }
    bool clip_ok = e.level >= LRT_SUBD_CLIP_START_LEVEL;
    precise float ex = mx[0] - mn[0];
    precise float ey = mx[1] - mn[1];
    if (clip_ok && ((ex <= conv && ey <= conv) || e.level >= max_level)) {
      if (subd_leaf(e.u0, e.u1, e.v0, e.v1, zmin, zmax, prm, e.level, res)) {
        zmax = res.t;
        hit = true;
        if (prm.any_hit != 0) return true;
      }
      continue;
    }
    float tt0 = 0.0, tt1 = 1.0, tw = 1.0;
    if (clip_ok) {
      vec2 rng;
      if (subd_clip_range(e.dir, tol, rng)) {
        tt0 = rng[0];
        tt1 = rng[1];
        precise float w = tt1 - tt0;
        tw = w;
      }
    }
    int ndir = e.dir ^ 1;
    if (sp + 2 > LRT_SUBD_CLIP_STACK) continue;
    if (tw >= LRT_SUBD_SPLIT_RATIO) {
      subd_entry a = e, b = e;
      a.level = e.level + 1;
      b.level = e.level + 1;
      a.dir = ndir;
      b.dir = ndir;
      if (e.dir == 0) {
        precise float um = (e.u0 + e.u1) * 0.5;
        precise float um2 = 1.0 - (1.0 - um);
        a.u1 = um2;
        b.u0 = um2;
      } else {
        precise float vm = (e.v0 + e.v1) * 0.5;
        precise float vm2 = 1.0 - (1.0 - vm);
        a.v1 = vm2;
        b.v0 = vm2;
      }
      precise float za, zb;
      if (e.dir == 0) {
        za = g_mp[(4 * 1 + 0) * 3 + 2] + g_mp[(4 * 2 + 1) * 3 + 2];
        zb = g_mp[(4 * 1 + 3) * 3 + 2] + g_mp[(4 * 2 + 2) * 3 + 2];
      } else {
        za = g_mp[(4 * 0 + 1) * 3 + 2] + g_mp[(4 * 1 + 2) * 3 + 2];
        zb = g_mp[(4 * 3 + 1) * 3 + 2] + g_mp[(4 * 2 + 2) * 3 + 2];
      }
      if (za <= zb) {
        st[sp++] = b;
        st[sp++] = a;
      } else {
        st[sp++] = a;
        st[sp++] = b;
      }
    } else {
      precise float w0 = tt0 - LRT_SUBD_UV_EPS;
      precise float w1 = tt1 + LRT_SUBD_UV_EPS;
      tt0 = w0 < 0.0 ? 0.0 : w0;
      tt1 = w1 > 1.0 ? 1.0 : w1;
      subd_entry a = e;
      a.level = e.level + 1;
      a.dir = ndir;
      if (e.dir == 0) {
        a.u0 = subd_lerp(e.u0, e.u1, tt0);
        a.u1 = subd_lerp(e.u0, e.u1, tt1);
      } else {
        a.v0 = subd_lerp(e.v0, e.v1, tt0);
        a.v1 = subd_lerp(e.v0, e.v1, tt1);
      }
      st[sp++] = a;
    }
  }
  return hit;
}

// Full patch test on g_rp: clipping, then the conservative half-domain retry on
// transition edges (paper Sec. 3.4.3).
bool subd_patch_intersect(uint wcp, float zmin, float zmax, subd_prm prm,
                          out subd_res outr) {
  outr = subd_res(zmax, 0.0, 0.0, 0, 0u);
  subd_res r = subd_res(zmax, 0.0, 0.0, 0, 0u);
  for (int k = 0; k < 48; ++k) g_src[k] = g_rp[k];
  bool hit = subd_clip(zmin, zmax, prm, r);
  if (hit) {
    outr = r;
    zmax = r.t;
    if (prm.any_hit != 0) return true;
  }
  if ((r.fail & wcp) == 0u) return hit;
  for (int q = 0; q < 4; ++q) {
    float ou = (q & 2) != 0 ? 0.5 : 0.0;
    float ov = (q & 1) != 0 ? 0.5 : 0.0;
    subd_crop_rp_to_src(ou, ou + 0.5, ov, ov + 0.5);
    subd_res c = subd_res(zmax, 0.0, 0.0, 0, 0u);
    if (subd_clip(zmin, zmax, prm, c)) {
      zmax = c.t;
      outr.t = c.t;
      precise float uu = c.u * 0.5 + ou;
      precise float vv = c.v * 0.5 + ov;
      outr.u = uu;
      outr.v = vv;
      outr.level = c.level;
      hit = true;
      if (prm.any_hit != 0) return true;
    }
  }
  return hit;
}

// Clip-loop eps of one ref: eps0 + eps_cone * (patch-box entry distance).
float subd_ref_eps(float eps0, float eps_cone, float zmin) {
  float pz = subd_rp_zmin();
  float tz = pz > zmin ? pz : zmin;
  precise float e = eps0 + eps_cone * (tz > 0.0 ? tz : 0.0);
  return e;
}
