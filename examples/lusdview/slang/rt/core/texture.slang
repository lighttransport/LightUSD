// Backend-independent texture coordinate helpers.
module texture;

public float swWrap(float x, int mode) {
  if (mode == 0 || mode == 3) return clamp(x, 0.0, 1.0);
  return mode == 2 ? (int(floor(x)) & 1) != 0 ? 1.0 - frac(x) : frac(x)
                   : frac(x);
}
