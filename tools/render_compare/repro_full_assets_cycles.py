#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run inside Blender with --background --factory-startup --python."""

import json
import os
from pathlib import Path
import sys
import xml.etree.ElementTree as ET

import bpy


def chess_materials(source):
    sockets = {
        "base_color": "Base Color", "metalness": "Metallic",
        "specular_roughness": "Roughness", "normal": "Normal",
        "transmission": "Transmission Weight", "subsurface": "Subsurface Weight",
        "subsurface_radius": "Subsurface Radius", "subsurface_scale": "Subsurface Scale",
    }
    documents = {}
    used = {}
    approximations = set()
    for path in source.rglob("*.mtlx"):
        document = ET.parse(path).getroot()
        for entry in document.findall("surfacematerial"):
            shader = entry.find("input").get("nodename")
            documents[entry.get("name")] = (
                path, document, document.find(f"standard_surface[@name='{shader}']"))
    materials = {slot.material for obj in bpy.context.scene.objects
                 if obj.type == "MESH" for slot in obj.material_slots if slot.material}
    for material in sorted(materials, key=lambda m: m.name):
        name = material.name.split(".")[0]
        if name not in documents:
            raise RuntimeError(f"unmapped ChessSet material {material.name}")
        path, document, shader = documents[name]
        material.use_nodes = True
        tree = material.node_tree
        tree.nodes.clear()
        output = tree.nodes.new("ShaderNodeOutputMaterial")
        bsdf = tree.nodes.new("ShaderNodeBsdfPrincipled")
        tree.links.new(bsdf.outputs["BSDF"], output.inputs["Surface"])
        ibl_nodes = {}
        for parameter in shader.findall("input"):
            key = parameter.get("name")
            socket = sockets.get(key)
            if not socket:
                approximations.add(key)
                continue
            target = bsdf.inputs[socket]
            if parameter.get("value") is not None:
                values = tuple(map(float, parameter.get("value").split(",")))
                target.default_value = values[0] if len(values) == 1 else (*values, 1)
                continue
            graph = document.find(f"nodegraph[@name='{parameter.get('nodegraph')}']")
            graph_output = graph.find(f"output[@name='{parameter.get('output')}']")
            node_name = graph_output.get("nodename")
            normal = graph.find(f"normalmap[@name='{node_name}']")
            if normal is not None:
                node_name = normal.find("input").get("nodename")
            image = graph.find(f"image[@name='{node_name}']")
            filename = image.find("input[@name='file']")
            texture = (path.parent / filename.get("value")).resolve(strict=True)
            color_space = "sRGB" if filename.get("colorspace") == "srgb_texture" else "Non-Color"
            identity = (texture, color_space)
            if identity not in ibl_nodes:
                texture_node = tree.nodes.new("ShaderNodeTexImage")
                texture_node.image = bpy.data.images.load(str(texture), check_existing=True)
                texture_node.image.colorspace_settings.name = color_space
                ibl_nodes[identity] = texture_node.outputs["Color"]
            link = ibl_nodes[identity]
            if normal is not None:
                normal_map = tree.nodes.new("ShaderNodeNormalMap")
                tree.links.new(link, normal_map.inputs["Color"])
                link = normal_map.outputs["Normal"]
            tree.links.new(link, target)
        used[material.name] = str(path)
    if not used:
        raise RuntimeError("ChessSet import produced no materials")
    return used, sorted(approximations)


def shaderball_materials(asset):
    for material in bpy.data.materials:
        if not material.node_tree:
            continue
        tree = material.node_tree
        for node in list(tree.nodes):
            if node.type != "TEX_IMAGE" or node.image:
                continue
            if material.name == "sss_bars":
                node.image = bpy.data.images.load(str(
                    asset / "maps/sss_bars.ACEScg.exr"), check_existing=True)
            elif material.name == "neutral":
                # This optional emission input is unbound in both USD networks.
                for socket in node.outputs:
                    for link in list(socket.links):
                        link.to_socket.default_value = (0, 0, 0, 1)
                tree.nodes.remove(node)
            else:
                raise RuntimeError(f"unbound image on ShaderBall material {material.name}")
    for image in bpy.data.images:
        if ".ACEScg." in image.filepath:
            image.colorspace_settings.name = "ACEScg"
    # The stage selects the OpenPBR neutral network. Its base_color is the
    # schema default and its specular_weight is zero; the Preview Surface
    # fallback instead reads neutral.ACEScg.exr and is visibly darker.
    neutral = bpy.data.materials.get("neutral")
    if neutral is None or not neutral.node_tree:
        raise RuntimeError("ShaderBall neutral material was not imported")
    bsdf = next((node for node in neutral.node_tree.nodes
                 if node.type == "BSDF_PRINCIPLED"), None)
    if bsdf is None:
        raise RuntimeError("ShaderBall neutral material lacks a Principled BSDF")
    base = bsdf.inputs["Base Color"]
    for link in list(base.links):
        neutral.node_tree.links.remove(link)
    base.default_value = (0.8, 0.8, 0.8, 1.0)
    bsdf.inputs["Specular IOR Level"].default_value = 0.0
    return ["Neutral core uses the authored OpenPBR defaults and zero specular weight",
            "Use authored MaterialX sss_bars image for the unbound Preview Surface texture",
            "Unbound neutral emission is zero"]


def shaderball_look(asset, source):
    path = asset / "example_materials" / Path(source).with_suffix(".mtlx").name
    material_dir = Path(__file__).resolve().parents[2] / "usd-wg/extensions/materials"
    if not material_dir.is_dir():
        material_dir = Path(__file__).resolve().with_name("materials")
    config_path = material_dir / "shaderball-subsurface-anisotropic.json"
    config = json.loads(config_path.read_text(encoding="utf-8"))
    look = next((entry for entry in [config, *config.get("controls", [])]
                 if Path(source).name == Path(entry["scene"]).name), None)
    if look is not None:
        path = config_path.parent / config["material"]
    if not path.is_file():
        return {}, []
    document = ET.parse(path).getroot()
    name = document.find("surfacematerial/input").get("nodename")
    shader = next(node for node in document if node.get("name") == name)
    if look:
        overrides = dict(look.get("overrides", {}))
        for port in shader.findall("input"):
            if port.get("name") in overrides:
                port.set("value", str(overrides.pop(port.get("name"))))
        if overrides:
            raise RuntimeError(f"unknown MaterialX input overrides: {', '.join(overrides)}")
    material = bpy.data.materials.new("ShaderBall " + path.stem)
    material.use_nodes = True
    bsdf = material.node_tree.nodes.get("Principled BSDF")
    sockets = {
        "base_color": "Base Color", "metalness": "Metallic", "base_metalness": "Metallic",
        "specular_roughness": "Roughness", "specular_IOR": "IOR", "specular_ior": "IOR",
        "specular": "Specular IOR Level", "specular_weight": "Specular IOR Level",
        "transmission": "Transmission Weight", "transmission_weight": "Transmission Weight",
        "subsurface": "Subsurface Weight", "subsurface_weight": "Subsurface Weight",
        "subsurface_scale": "Subsurface Scale", "subsurface_radius_scale": "Subsurface Radius",
        "specular_roughness_anisotropy": "Anisotropic",
        "specular_rotation": "Anisotropic Rotation",
    }
    notes = ["MaterialX surface mapped to Cycles Principled BSDF"]
    if look and look.get("overrides"):
        notes.append(f"Material input overrides: {look['overrides']}")
    transmission = next((port for port in shader.findall("input")
                         if port.get("name") in ("transmission", "transmission_weight")), None)
    transmission_color = next((port for port in shader.findall("input")
                               if port.get("name") == "transmission_color"), None)
    base_weight = next((port for port in shader.findall("input")
                        if port.get("name") in ("base", "base_weight")), None)
    map_transmission_color = (transmission is not None
                              and float(transmission.get("value", "0")) > 0.0
                              and transmission_color is not None and base_weight is not None
                              and float(base_weight.get("value", "1")) == 0.0)
    if map_transmission_color:
        color = tuple(map(float, transmission_color.get("value").split(",")))
        bsdf.inputs["Base Color"].default_value = (*color, 1.0)
        notes.append("Transmission color mapped to Principled base color for the glass material")
    for port in shader.findall("input"):
        key = port.get("name")
        if key == "transmission_color" and map_transmission_color:
            continue
        values = tuple(map(float, port.get("value").split(",")))
        socket = sockets.get(key)
        if key == "subsurface_radius":
            socket = "Subsurface Scale" if len(values) == 1 else "Subsurface Radius"
        if not socket:
            notes.append(f"No direct socket for {key}")
            continue
        target = bsdf.inputs[socket]
        target.default_value = (*values, 1) if socket == "Base Color" else (
            values if len(values) > 1 else values[0])
    surfaces = [obj for obj in bpy.context.scene.objects
                if obj.type == "MESH" and obj.name.split(".")[0] == "material_surface"]
    if not surfaces:
        raise RuntimeError("ShaderBall material_surface was not imported")
    for obj in surfaces:
        obj.data.materials.clear()
        obj.data.materials.append(material)
    return {material.name: str(path)}, notes


def main():
    arguments = sys.argv[sys.argv.index("--") + 1:]
    if len(arguments) == 7:
        source, camera, root, output, width, samples, focus = arguments
        height, frame = width, 1 if "/OpenChessSet/" in source else 3
    else:
        source, camera, root, output, width, height, samples, focus, frame = arguments
    output, width, height, samples = Path(output), int(width), int(height), int(samples)
    bpy.ops.wm.read_factory_settings(use_empty=True)
    status = bpy.ops.wm.usd_import(filepath=source, import_cameras=True, import_lights=True,
                                  import_materials=True, import_usd_preview=True,
                                  import_render=True, import_proxy=False,
                                  create_world_material=True)
    if "FINISHED" not in status:
        raise RuntimeError(f"USD import failed: {status}")
    scene = bpy.context.scene
    scene.camera = next((obj for obj in scene.objects if obj.type == "CAMERA"
                         and obj.name == camera.rsplit("/", 1)[-1]), None)
    if scene.camera is None:
        raise RuntimeError(f"authored camera {camera} was not imported")
    chess = "/OpenChessSet/" in source
    scene.render.film_transparent = chess
    scene.frame_set(int(float(frame)))
    if chess:
        mapped, approximations = chess_materials(Path(root) / "full_assets/OpenChessSet")
    elif "/StandardShaderBall/" in source:
        asset = Path(root) / "full_assets/StandardShaderBall"
        approximations = shaderball_materials(asset)
        mapped, notes = shaderball_look(asset, source)
        approximations.extend(notes)
    else:
        mapped, approximations = {}, ["Blender USD import of subdivision geometry and creases"]
    focus = float(focus)
    scene.camera.data.dof.use_dof = focus > 0
    if focus > 0:
        scene.camera.data.dof.aperture_fstop = 4
        scene.camera.data.dof.focus_distance = focus
    scene.render.engine = "CYCLES"
    preferences = bpy.context.preferences.addons["cycles"].preferences
    backend = os.environ.get("LIGHTUSD_CYCLES_DEVICE", "HIP").upper()
    hiprt = backend == "HIP" and os.environ.get("LIGHTUSD_CYCLES_HIPRT", "0") == "1"
    if backend == "CPU":
        scene.cycles.device = "CPU"
        device_name = "CPU"
    elif backend == "HIP":
        preferences.compute_device_type = backend
        preferences.use_hiprt = hiprt
        preferences.refresh_devices()
        devices = [device for device in preferences.devices if device.type == backend]
        if not devices:
            raise RuntimeError("Cycles did not find a HIP GPU")
        for device in preferences.devices:
            device.use = device == devices[0]
        scene.cycles.device = "GPU"
        device_name = devices[0].name
    else:
        raise ValueError(f"Unsupported Cycles device {backend!r}")
    scene.cycles.samples = samples
    scene.cycles.seed = 1
    scene.cycles.max_bounces = 12
    scene.cycles.diffuse_bounces = 12
    scene.cycles.glossy_bounces = 12
    scene.cycles.transmission_bounces = 12
    scene.cycles.use_auto_tile = True
    scene.cycles.tile_size = 256 if max(width, height) <= 256 else 128
    scene.cycles.use_adaptive_sampling = False
    scene.cycles.use_denoising = False
    scene.render.resolution_x = width
    scene.render.resolution_y = height
    scene.render.resolution_percentage = 100
    scene.view_settings.view_transform = "Standard"
    scene.render.image_settings.file_format = "OPEN_EXR"
    scene.render.image_settings.color_depth = "32"
    scene.render.filepath = str(output / "linear.exr")
    bpy.ops.wm.save_as_mainfile(filepath=str(output / "repro.blend"))
    if os.environ.get("LIGHTUSD_CYCLES_PREPARE_ONLY") == "1":
        return
    bpy.ops.render.render(write_still=True)
    scene.render.image_settings.file_format = "PNG"
    bpy.data.images["Render Result"].save_render(str(output / "capture.png"), scene=scene)
    report = {"backend": backend, "device": device_name, "samples": samples,
              "blender": bpy.app.version_string, "hiprt_requested": hiprt,
              "material_sources": mapped,
              "approximations": approximations, "camera": camera}
    (output / "native-report.json").write_text(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
