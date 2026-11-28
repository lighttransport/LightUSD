"""Runtime C-API validation smoke test that needs no pip/venv.

Loads build_ninja/src/liblightusd_c.so with ctypes, converts a generated cube
scene, and calls lightusd_render_scene_validate / lightusd_render_mesh_validate.
"""
import ctypes
import os
import sys

LIB = os.environ.get("LIGHTUSD_C_SHARED", "build_ninja/src/liblightusd_c.so")
lib = ctypes.CDLL(os.path.abspath(LIB))

class RenderConfig(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("triangulate", ctypes.c_uint8),
        ("compute_normals", ctypes.c_uint8),
        ("compute_tangents", ctypes.c_uint8),
        ("build_vertex_indices", ctypes.c_uint8),
        ("load_textures", ctypes.c_uint8),
        ("allow_missing_textures", ctypes.c_uint8),
        ("target_color_space", ctypes.c_uint8),
        ("duplicate_instance_meshes", ctypes.c_uint8),
        ("triangulation_method", ctypes.c_uint8),
        ("tangent_method", ctypes.c_uint8),
        ("discard_geometry", ctypes.c_uint8),
        ("disable_animation", ctypes.c_uint8),
        ("time_code", ctypes.c_double),
        ("max_threads", ctypes.c_int32),
        ("discard_instance_source_arrays", ctypes.c_uint8),
        ("use_default_asset_resolver", ctypes.c_uint8),
        ("material_binding_purpose", ctypes.c_uint8),
        ("_pad1", ctypes.c_uint8),
        ("max_resident_bytes", ctypes.c_uint64),
        ("max_render_records", ctypes.c_uint64),
        ("max_render_depth", ctypes.c_uint64),
        ("max_value_clip_samples", ctypes.c_uint64),
    ]

class Validation(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("valid", ctypes.c_uint8),
        ("reserved", ctypes.c_uint8 * 3),
        ("issue_count", ctypes.c_uint64),
    ]

lib.lightusd_stage_load_from_memory.argtypes = [
    ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p,
    ctypes.POINTER(ctypes.c_void_p)]
lib.lightusd_stage_load_from_memory.restype = ctypes.c_int
lib.lightusd_stage_destroy.argtypes = [ctypes.c_void_p]
lib.lightusd_render_config_init.argtypes = [ctypes.POINTER(RenderConfig)]
lib.lightusd_render_convert.argtypes = [
    ctypes.c_void_p, ctypes.POINTER(RenderConfig),
    ctypes.POINTER(ctypes.c_void_p)]
lib.lightusd_render_convert.restype = ctypes.c_int
lib.lightusd_render_scene_destroy.argtypes = [ctypes.c_void_p]
lib.lightusd_render_lookup.argtypes = [
    ctypes.c_void_p, ctypes.c_int32, ctypes.c_char_p]
lib.lightusd_render_lookup.restype = ctypes.c_int32
lib.lightusd_render_scene_validate.argtypes = [
    ctypes.c_void_p, ctypes.POINTER(Validation)]
lib.lightusd_render_scene_validate.restype = ctypes.c_int
lib.lightusd_render_mesh_validate.argtypes = [
    ctypes.c_void_p, ctypes.c_int32, ctypes.POINTER(Validation)]
lib.lightusd_render_mesh_validate.restype = ctypes.c_int

SOURCE = b'''#usda 1.0
def Mesh "M" {
  point3f[] points = [(0,0,0),(1,0,0),(0,1,0)]
  int[] faceVertexCounts = [3]
  int[] faceVertexIndices = [0,1,2]
  float3[] extent = [(0,0,0),(1,1,0)]
}
'''

stage = ctypes.c_void_p()
status = lib.lightusd_stage_load_from_memory(SOURCE, len(SOURCE), None,
                                             ctypes.byref(stage))
assert status == 0, status
config = RenderConfig()
lib.lightusd_render_config_init(ctypes.byref(config))
assert config.struct_size == ctypes.sizeof(config)
scene = ctypes.c_void_p()
status = lib.lightusd_render_convert(stage, ctypes.byref(config),
                                     ctypes.byref(scene))
assert status == 0, status
assert scene

sv = Validation()
sv.struct_size = ctypes.sizeof(sv)
assert lib.lightusd_render_scene_validate(scene, ctypes.byref(sv)) == 0
assert sv.valid == 1 and sv.issue_count == 0, (sv.valid, sv.issue_count)

mesh_id = lib.lightusd_render_lookup(scene, 0, b"/M")
assert mesh_id >= 0, mesh_id
mv = Validation()
mv.struct_size = ctypes.sizeof(mv)
assert lib.lightusd_render_mesh_validate(scene, mesh_id,
                                         ctypes.byref(mv)) == 0
assert mv.valid == 1 and mv.issue_count == 0, (mv.valid, mv.issue_count)
assert lib.lightusd_render_mesh_validate(scene, 99, ctypes.byref(mv)) == -4
assert lib.lightusd_render_scene_validate(None, ctypes.byref(mv)) == -1

lib.lightusd_render_scene_destroy(scene)
lib.lightusd_stage_destroy(stage)
print("ctypes C-API validation runtime OK")
