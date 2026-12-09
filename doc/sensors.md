# usd-sensors: ground-truth camera AOVs, LiDAR and rangefinders

CPU ray casting against the composed stage (`src/tydra/sensor-cast.hh`): every visible Mesh (triangles in a BVH) and the
analytic Sphere, Cube, Cylinder and Capsule (exact under non-uniform scale). Prims with purpose `guide` / `proxy`
(MJCF sites, the convex parts of `usd-collision-gen`) or visibility `invisible` are ignored.

```
usd-sensors camera robot.usda --camera /World/cam --size 640x480 [--time 0 --time1 0.1] -o out/frame
usd-sensors lidar  robot.usda --sensor /World/lidar --rings 16 --elev -15:15 --azimuth-count 1800 \
                   --range 0.1:50 --noise 0.02 --dropout 0.01 --seed 1 -o out/scan.ply
usd-sensors range  robot.usda /World/Links/rig/s_up /World/Links/rig/s_px --cutoff 10
```

**Camera** (looking down -Z, +Y up; perspective is a pinhole with the horizontal FOV from `focalLength` /
`horizontalAperture`; `orthographic` casts parallel rays over a view `horizontalAperture / 10` scene units wide; the
vertical extent follows the image aspect. Aperture offsets shift the view, and an authored `clippingRange` limits
z-depth (USD's fallback near plane of 1 unit is not applied)): writes
`_depth.pfm` (z-depth), `_range.pfm` (distance along the ray), `_normal.pfm` (world, facing the ray), `_instance.pgm` and
`_semantic.pgm`, `_affordance.pgm` (16-bit; 0 = background, affordance = the prim or ancestor carrying `LusdAffordanceAPI`), `_legend.json` (id to prim path / label) and, with `--time1`, `_flow.pfm`
(pixels, from prim motion, mesh deformation, skinning and camera motion between the two times). Semantic labels come from
`semantics:labels:*` token arrays on the prim or an ancestor. The flow pass needs the same prims and mesh
topology at both times.

All sensors cast meshes with their points at the requested time and UsdSkel skinning applied (the tool fails on a skin
it cannot evaluate rather than showing the bind pose). Blend shapes are not applied.

**LiDAR**: sensor frame x forward, y left, z up. One ring per elevation, `--azimuth-count` steps over the azimuth range.
PLY output has x y z range intensity ring (intensity = cosine of the incidence angle). Noise is seeded and keyed by the ray
index, so scans repeat exactly: gaussian range noise, dropout probability, and a cutoff that clips the value.

**Rangefinder**: MuJoCo convention, from the site along its +Z; the distance or -1. `tests/sensor-rangefinder-mujoco.py`
compares it to MuJoCo's `rangefinder` sensor on a converted scene of primitives (9 sensors, hits and misses) to 1e-6.
Unlike MuJoCo it does not exclude the site's own body, so keep the sensor body free of visible geometry.

Depth, normal and primId AOVs of the full renderer remain available through `lusdrender --aov`; this tool is the
dependency-free path that also does semantic ids, flow and range sensors.
