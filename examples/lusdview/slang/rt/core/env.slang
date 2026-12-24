// Backend-independent environment sampling helpers.
module env;

public float3 swPtEnvironmentCellDirection(int cell, float2 jitter) {
  int zCell = cell / 8, phiCell = cell - zCell * 8;
  float z = - 1.0 + 2.0 * (float(zCell) + jitter.y) / 4.0;
  float phi = 6.28318530718 * (float(phiCell) + jitter.x) / 8.0;
  float r = sqrt(max(0.0, 1.0 - z * z));
  return float3(r * cos(phi), r * sin(phi), z);
}
