// GLSL port of lightrt_ribbon_kernel.h: round tubes and flat strips on
// quadratic segments. Same algorithms, constants and contracts; the comments are
// in the C header. tests/test_lightrt_ribbon_vk.c compares the two as numbers and
// tests/check_ribbon_glsl.py their constants.

// Smallest accepted t (lrt_ribbon_tmin). mag: largest |coordinate| of the ray
// origin and the segments.
float ribTmin(float mag, float len) {
  return max(1e-4 * min(mag, 1.0), 4e-6 * mag) / len;
}

float ribPoly3(vec4 c, float u) { return ((c.w * u + c.z) * u + c.y) * u + c.x; }
int ribTrim(vec4 c, int deg) {
  while (deg > 0) {
    float s = 0.0;
    for (int j = 0; j < deg; ++j) s += abs(c[j]);
    if (abs(c[deg]) > 1e-7 * s) break;
    --deg;
  }
  return deg;
}
int ribRoots2(vec4 c, int deg, inout float roots[3]) {
  if (deg <= 0) return 0;
  if (deg == 1) {
    float x = -c.x / c.y;
    if (!(x >= 0.0 && x <= 1.0)) return 0;
    roots[0] = x;
    return 1;
  }
  float disc = c.y * c.y - 4.0 * c.z * c.x;
  if (!(disc >= 0.0)) return 0;
  float sq = sqrt(disc);
  float q = -0.5 * (c.y + (c.y < 0.0 ? -sq : sq));
  float r0 = 0.0, r1 = 0.0;
  if (q != 0.0) { r0 = q / c.z; r1 = c.x / q; }
  if (r0 > r1) { float tm = r0; r0 = r1; r1 = tm; }
  int n = 0;
  if (r0 >= 0.0 && r0 <= 1.0) roots[n++] = r0;
  if (r1 >= 0.0 && r1 <= 1.0 && (n == 0 || r1 - roots[max(n - 1, 0)] > 1e-6)) roots[n++] = r1;
  return n;
}
int ribRoots3(vec4 c, inout float roots[3]) {
  vec4 ac = abs(c);
  float scl = max(max(ac.x, ac.y), max(ac.z, ac.w));
  if (!(scl > 0.0)) return 0;
  c /= scl;
  int deg = ribTrim(c, 3);
  if (deg <= 2) return ribRoots2(c, deg, roots);
  vec4 dc = vec4(c.y, 2.0 * c.z, 3.0 * c.w, 0.0);
  float crit[3];
  int ncrit = ribRoots2(dc, ribTrim(dc, 2), crit);
  int n = 0;
  float a = 0.0;
  for (int i = 0; i <= ncrit && n < 3; ++i) {
    float b = 1.0;
    if (i < ncrit) b = crit[i];
    if (!(b > a)) continue;
    float fa = ribPoly3(c, a), fb = ribPoly3(c, b);
    if (fa == 0.0) {
      roots[n++] = a;
    } else if (fa * fb <= 0.0) {
      float lo = a, hi = b, x = 0.5 * (a + b);
      for (int it = 0; it < 24; ++it) {
        float f = ribPoly3(c, x), df = (dc.z * x + dc.y) * x + dc.x;
        if (f == 0.0) break;
        if ((f < 0.0) == (fa < 0.0)) lo = x; else hi = x;
        float xn = lo;
        if (df != 0.0) xn = x - f / df;
        if (!(xn > lo && xn < hi)) xn = 0.5 * (lo + hi);
        float dx = abs(xn - x);
        x = xn;
        if (dx <= 1e-7 || hi - lo <= 1e-7) break;
      }
      roots[n++] = x;
    }
    if (i == ncrit && fb == 0.0 && n < 3) roots[n++] = b;
    a = b;
  }
  int m = 0;
  for (int i = 0; i < n; ++i) {
    if (m > 0 && roots[i] - roots[max(m - 1, 0)] <= 1e-6) continue;
    roots[m++] = roots[i];
  }
  return m;
}
bool ribNoRoot(vec4 c) {
  vec4 b = vec4(c.x, c.x + c.y / 3.0, c.x + 2.0 * c.y / 3.0 + c.z / 3.0, c.x + c.y + c.z + c.w);
  return all(greaterThan(b, vec4(0.0))) || all(lessThan(b, vec4(0.0)));
}

// lrt_ribbon_tube_hit; also the hit point.
float ribTubeHit(vec3 p0, vec3 p1, vec3 p2, float r0, float r1, vec3 org, vec3 dir, float tmin,
                 float tmax, out float hitU, out vec3 hitP) {
  hitU = 0.0;
  hitP = vec3(0.0);
  float dr = r1 - r0, dd = dot(dir, dir), dlen = sqrt(dd);
  if (!(dlen > 1e-20)) return -1.0;
  vec3 D = dir / dlen;
  vec3 c1 = 2.0 * (p1 - p0), c2 = p0 - 2.0 * p1 + p2;
  float tref = dot(0.25 * p0 + 0.5 * p1 + 0.25 * p2 - org, dir) / dd;
  if (!(tref > 0.0)) tref = 0.0;
  vec3 O = org + tref * dir;
  vec3 m0 = p0 - O;
  float d0 = dot(m0, D), d1 = dot(c1, D), d2 = dot(c2, D);
  vec3 q0 = m0 - d0 * D, q1 = c1 - d1 * D, q2 = c2 - d2 * D;
  vec4 g = vec4(dot(q0, q1), 2.0 * dot(q0, q2) + dot(q1, q1), 3.0 * dot(q1, q2),
                2.0 * dot(q2, q2));
  float roots[3];
  int nr = ribNoRoot(g) ? 0 : ribRoots3(g, roots);
  bool hit = false;
  float bt = tmax;
  for (int i = 0; i < nr + 2; ++i) {
    bool cap = i >= nr;
    float u = float(i - nr);
    if (!cap) u = roots[i];
    float r = r0 + u * dr;
    if (!(r > 0.0)) continue;
    vec3 x = q0 + (q1 + q2 * u) * u;
    float x2 = dot(x, x);
    if (!(x2 <= r * r)) continue;
    float h = sqrt(r * r - x2), sc = d0 + (d1 + d2 * u) * u;
    vec3 C = m0 + (c1 + c2 * u) * u, ctr = C;  // relative to O
    float s0 = sc - h, w0 = u;
    bool fall = cap;
    if (!cap) {
      vec3 T = c1 + 2.0 * c2 * u;
      float cl = length(T);
      if (!(cl > 1e-20)) continue;
      T /= cl;
      float ct = dot(T, D), st = sqrt(max(0.0, 1.0 - ct * ct));
      if (st > 1e-3) {
        s0 = sc - h / st;
        float axo = dot(D * s0 - C, T);
        w0 = u + axo / cl;
        ctr = C + T * axo;
        fall = w0 >= 0.0 && w0 <= 1.0;
      }
    }
    float s = s0, w = clamp(w0, 0.0, 1.0);
    for (int it = 0; it < 8; ++it) {
      vec3 e = D * s - (m0 + (c1 + c2 * w) * w), t1 = c1 + 2.0 * c2 * w;
      float rw = r0 + w * dr, f1 = dot(e, e) - rw * rw, f2 = dot(e, t1);
      float j11 = 2.0 * dot(e, D), j12 = -2.0 * f2 - 2.0 * rw * dr;
      float j21 = dot(D, t1), j22 = 2.0 * dot(e, c2) - dot(t1, t1);
      float det = j11 * j22 - j12 * j21;
      if (!(abs(det) > 1e-30)) break;
      float ds = (f1 * j22 - j12 * f2) / det;
      s -= ds;
      w -= (j11 * f2 - j21 * f1) / det;
      if (abs(ds) <= 1e-5 * r) break;
    }
    float sh = s0, uh = w0;
    bool ok = false;
    if (w >= 0.0 && w <= 1.0) {
      vec3 e = D * s - (m0 + (c1 + c2 * w) * w), t1 = c1 + 2.0 * c2 * w;
      float rw = r0 + w * dr, tl = length(t1);
      if (abs(length(e) - rw) <= 1e-3 * rw && abs(dot(e, t1)) <= 1e-2 * rw * tl) {
        float den = tl * tl - 2.0 * dot(e, c2);
        float k = den > 1e-3 * tl * tl ? rw * dr / den : 0.0;
        if (dot(e - k * t1, D) <= 0.0) {
          ok = true; sh = s; uh = w; ctr = D * s - e;
        }
      }
    }
    if (!ok && !fall) continue;
    float t = tref + sh / dlen;
    if (!(t >= tmin && t < bt)) continue;
    // A ray leaving this piece's surface does not hit it again.
    vec3 q = org - O - ctr;
    if (dot(q, q) <= 1.0004 * r * r) continue;
    bt = t; hitU = uh; hitP = O + D * sh; hit = true;
  }
  return hit ? bt : -1.0;
}

// lrt_ribbon_tube_normal
vec3 ribTubeNormal(vec3 p0, vec3 p1, vec3 p2, float r0, float r1, vec3 P, float u) {
  vec3 c1 = 2.0 * (p1 - p0), c2 = p0 - 2.0 * p1 + p2;
  vec3 e = P - (p0 + (c1 + c2 * u) * u), t1 = c1 + 2.0 * c2 * u, t2 = 2.0 * c2;
  if (u > 0.0 && u < 1.0) {
    float den = dot(t1, t1) - dot(e, t2);
    if (den > 1e-3 * dot(t1, t1)) e -= (r0 + u * (r1 - r0)) * (r1 - r0) / den * t1;
  }
  return dot(e, e) > 0.0 ? normalize(e) : vec3(0.0, 0.0, 1.0);
}

// lrt_ribbon_strip_hit
float ribStripHit(vec3 p0, vec3 p1, vec3 p2, vec3 w0, vec3 w1, vec3 org, vec3 dir, float tmin,
                  float tmax, out float hitU, out float hitV) {
  hitU = 0.0;
  hitV = 0.0;
  vec3 dw = w1 - w0, c1 = 2.0 * (p1 - p0), c2 = p0 - 2.0 * p1 + p2;
  float dd = dot(dir, dir);
  if (!(dd > 1e-20)) return -1.0;
  float tref = dot(0.25 * p0 + 0.5 * p1 + 0.25 * p2 - org, dir) / dd;
  if (!(tref > 0.0)) tref = 0.0;
  vec3 m0 = p0 - (org + tref * dir);
  vec3 q0 = cross(m0, dir), q1 = cross(c1, dir), q2 = cross(c2, dir);
  vec4 k = vec4(dot(q0, w0), dot(q1, w0) + dot(q0, dw), dot(q2, w0) + dot(q1, dw), dot(q2, dw));
  if (ribNoRoot(k)) return -1.0;
  float roots[3];
  int nr = ribRoots3(k, roots);
  bool hit = false;
  float bt = tmax;
  for (int i = 0; i < nr; ++i) {
    float u = roots[i];
    vec3 Co = m0 + (c1 + c2 * u) * u, w = w0 + dw * u;
    vec3 n = cross(dir, w);
    float den = dot(n, n);
    if (!(den > 1e-12 * dd * dot(w, w))) continue;
    float t = tref + dot(cross(Co, w), n) / den;
    float v = dot(cross(Co, dir), n) / den;
    if (!(v >= -1.0 && v <= 1.0)) continue;
    if (!(t >= tmin && t < bt)) continue;
    bt = t;
    hitU = u;
    hitV = v;
    hit = true;
  }
  return hit ? bt : -1.0;
}

// lrt_ribbon_strip_normal (faces the ray)
vec3 ribStripNormal(vec3 p0, vec3 p1, vec3 p2, vec3 w0, vec3 w1, vec3 dir, float u) {
  vec3 n = cross(2.0 * (p1 - p0) + 2.0 * (p0 - 2.0 * p1 + p2) * u, w0 + (w1 - w0) * u);
  if (!(dot(n, n) > 0.0)) n = -dir;
  n = normalize(n);
  return dot(n, dir) > 0.0 ? -n : n;
}
