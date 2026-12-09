# Portable MDL material previews

LightUSD reads standard USD MDL surface bindings and preserves the shader
source asset and definition name. Tydra keeps the existing portable material
preference and can approximate eligible MDL surfaces with its OpenPBR
material record. Native applications can query the source and selection with
`lightusd_render_material_mdl_config`. WASM callers can use
`RenderStream.getMaterialMdlConfig`.

The layer registry accepts named `.mdl` inputs from a file or from memory.
An unambiguous exported material is available through
`/MDL/Materials/<definition>`, including as a USD reference target.
`LightUSDMdlConfigAPI` provides the optional `config:mdl:version` and
`config:mdl:moduleName` metadata. Ordinary NVIDIA-authored MDL shader
bindings use their existing USD attributes.

The portable preview recognizes OmniPBR and direct forwarding wrappers with
literal or parameter arguments. It covers base color and tint, metallic and
roughness values, normal strength, and simple texture bindings. The module
reader inspects declarations and their literal defaults. Tydra reports the
result as an approximation and retains source information for other renderers.
