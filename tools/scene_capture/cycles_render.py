"""Renders the Cycles reference of a cycles_match.py scene.

    blender -b SCENE.blend --python cycles_render.py -- DIR [--samples 1024]

Uses DIR/scene.json (cycles_match.py) for the camera, the size and the models,
and writes DIR/cycles.exr: a multi-layer EXR with the combined image, the
diffuse and glossy passes (direct, indirect, colour), emission, position,
normal, an object index (1 on the models other than the hangar) and a
material index.

For a hangar, as the probes bake: no light from outside the model (the world
is black), only the .blend's lights and emission.

For a cockpit, only the cockpit's own emission lights it, as in the bake: the
other objects and the lights are hidden, and Cycles traces the direct light
and one diffuse bounce, as the bake does. Each material is set up as
scene.json says: a diffuse surface with the base colour times
(1 - metallic), the colour that the bake's bounce uses; the emission that
the game shows; and light and camera rays going through the materials that
the bake's shadow rays go through. The Diffuse Direct and Indirect passes
then hold the light before the surface colour, which is what scene_capture's
isolate 13 shows. Camera rays go through back faces, as the game culls them.
The material index is 1 on the materials that aren't compared.

The camera keeps its position and direction but takes scene.json's vertical
field of view. The .blend is never saved."""

import json
import math
import os
import re
import sys

import bpy


def link_or_set(tree, value, socket):
    """Links `value` into `socket` when it is an output socket, else sets it."""
    if isinstance(value, bpy.types.NodeSocket):
        tree.links.new(value, socket)
    else:
        socket.default_value = value


def multiply(tree, a, b):
    node = tree.nodes.new("ShaderNodeMath")
    node.operation = 'MULTIPLY'
    link_or_set(tree, a, node.inputs[0])
    link_or_set(tree, b, node.inputs[1])
    return node.outputs[0]


def set_up_cockpit_material(material, setup):
    """Sets material `material` up as `setup` (cycles_match.py's material_setup) says."""
    tree = material.node_tree
    nodes, links = tree.nodes, tree.links
    bsdf = next((n for n in nodes if n.type == 'BSDF_PRINCIPLED'), None)
    output = next((n for n in nodes if n.type == 'OUTPUT_MATERIAL' and n.is_active_output), None)
    if bsdf is None or output is None:
        print(f"cycles_render.py: {material.name} has no Principled BSDF; it is left as imported")
        return False
    feeds = lambda socket: socket.links[0].from_socket if socket.links else socket.default_value
    colour_in, strength_in = bsdf.inputs["Emission Color"], bsdf.inputs["Emission Strength"]
    if setup["kind"] == "static":
        colour = feeds(colour_in)
        colour = colour if isinstance(colour, bpy.types.NodeSocket) else tuple(colour)
        strength = multiply(tree, feeds(strength_in), setup["scale"])
    else:
        frame = nodes.new("ShaderNodeTexImage")
        frame.image = bpy.data.images.load(setup["image"], check_existing=True)
        colour = frame.outputs["Color"]
        if setup["kind"] == "colour frame":
            # The frame over the base colour, by the frame's alpha.
            mix = nodes.new("ShaderNodeMix")
            mix.data_type = 'RGBA'
            links.new(frame.outputs["Alpha"], mix.inputs["Factor"])
            base = feeds(bsdf.inputs["Base Color"])
            link_or_set(tree, base if isinstance(base, bpy.types.NodeSocket) else tuple(base), mix.inputs[6])
            links.new(colour, mix.inputs[7])
            colour = mix.outputs[2]
        strength = setup["scale"]
    geometry = nodes.new("ShaderNodeNewGeometry")
    path = nodes.new("ShaderNodeLightPath")
    if not setup["double_sided"]:
        # No light from the back of a one-sided surface.
        front = nodes.new("ShaderNodeMath")
        front.operation = 'SUBTRACT'
        front.inputs[0].default_value = 1.0
        links.new(geometry.outputs["Backfacing"], front.inputs[1])
        strength = multiply(tree, front.outputs[0], strength)
    if setup["through"]:
        emission = nodes.new("ShaderNodeEmission")
        link_or_set(tree, colour, emission.inputs["Color"])
        link_or_set(tree, strength, emission.inputs["Strength"])
        add = nodes.new("ShaderNodeAddShader")
        links.new(nodes.new("ShaderNodeBsdfTransparent").outputs[0], add.inputs[0])
        links.new(emission.outputs[0], add.inputs[1])
        hold = nodes.new("ShaderNodeMixShader")
        links.new(path.outputs["Is Camera Ray"], hold.inputs[0])
        links.new(add.outputs[0], hold.inputs[1])
        links.new(nodes.new("ShaderNodeHoldout").outputs[0], hold.inputs[2])
        surface = hold.outputs[0]
    else:
        # The colour of the bake's bounce, base colour * (1 - metallic), on a diffuse surface.
        metallic = feeds(bsdf.inputs["Metallic"])
        dielectric = nodes.new("ShaderNodeMath")
        dielectric.operation = 'SUBTRACT'
        dielectric.use_clamp = True
        dielectric.inputs[0].default_value = 1.0
        link_or_set(tree, metallic, dielectric.inputs[1])
        diffuse = nodes.new("ShaderNodeMix")
        diffuse.data_type = 'RGBA'
        diffuse.blend_type = 'MULTIPLY'
        diffuse.clamp_result = True
        diffuse.inputs["Factor"].default_value = 1.0
        base = feeds(bsdf.inputs["Base Color"])
        link_or_set(tree, base if isinstance(base, bpy.types.NodeSocket) else tuple(base), diffuse.inputs[6])
        links.new(dielectric.outputs[0], diffuse.inputs[7])
        for link in list(bsdf.inputs["Base Color"].links):
            links.remove(link)
        links.new(diffuse.outputs[2], bsdf.inputs["Base Color"])
        for name, value in (("Metallic", 0.0), ("Roughness", 1.0),
                            ("Specular IOR Level", 0.0), ("Coat Weight", 0.0), ("Sheen Weight", 0.0),
                            ("Transmission Weight", 0.0), ("Subsurface Weight", 0.0), ("Normal", None)):
            for link in list(bsdf.inputs[name].links):
                links.remove(link)
            if value is not None:
                bsdf.inputs[name].default_value = value
        for link in list(colour_in.links) + list(strength_in.links):
            links.remove(link)
        link_or_set(tree, colour, colour_in)
        link_or_set(tree, strength, strength_in)
        surface = bsdf.outputs[0]
    if not setup["double_sided"]:
        back = nodes.new("ShaderNodeMixShader")
        links.new(multiply(tree, path.outputs["Is Camera Ray"], geometry.outputs["Backfacing"]), back.inputs[0])
        links.new(surface, back.inputs[1])
        links.new(nodes.new("ShaderNodeBsdfTransparent").outputs[0], back.inputs[2])
        surface = back.outputs[0]
    for link in list(output.inputs["Surface"].links):
        links.remove(link)
    links.new(surface, output.inputs["Surface"])
    return True


def set_up_cockpit(scene, scene_info, camera):
    root = bpy.data.objects[scene_info["cockpit"]]
    shown = set(root.children_recursive) | {root, camera}
    for obj in bpy.data.objects:
        if obj not in shown:
            obj.hide_render = True
    setups, done = scene_info["materials"], set()
    for obj in root.children_recursive:
        for slot in obj.material_slots if obj.type == 'MESH' else ():
            material = slot.material
            if not material or material.name in done:
                continue
            done.add(material.name)
            setup = setups.get(re.sub(r"\.\d{3}$", "", material.name))
            compared = bool(setup and material.node_tree and set_up_cockpit_material(material, setup))
            material.pass_index = 0 if compared and setup["compared"] else 1
    scene.cycles.max_bounces = 1
    scene.cycles.diffuse_bounces = 1
    scene.cycles.glossy_bounces = 0
    scene.cycles.transmission_bounces = 0
    scene.cycles.volume_bounces = 0
    scene.cycles.transparent_max_bounces = 16

args = sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else []
if not args:
    sys.exit(__doc__)
out = os.path.abspath(args[0])
samples = int(args[args.index("--samples") + 1]) if "--samples" in args else 1024
scene_info = json.load(open(os.path.join(out, "scene.json")))

scene = bpy.context.scene
world = bpy.data.worlds.new("Reference World")
world.use_nodes = True
for node in world.node_tree.nodes:
    if node.type == 'BACKGROUND':
        node.inputs["Strength"].default_value = 0.0
scene.world = world

camera = bpy.data.objects[scene_info["camera"]]
scene.camera = camera
camera.data.sensor_fit = 'VERTICAL'
camera.data.angle_y = math.radians(scene_info["vertical_fov_degrees"])
camera.data.shift_x = camera.data.shift_y = 0.0
camera.data.clip_start, camera.data.clip_end = scene_info.get("near", 0.1), 10000.0  # metres

for name in scene_info.get("models", []):
    for obj in bpy.data.objects[name].children_recursive:
        obj.pass_index = 1
if "cockpit" in scene_info:
    set_up_cockpit(scene, scene_info, camera)

render = scene.render
render.engine = 'CYCLES'
render.resolution_x, render.resolution_y = scene_info["width"], scene_info["height"]
render.resolution_percentage = 100
render.film_transparent = False
# The compositor would write only the combined image.
render.use_compositing = False
render.use_sequencer = False
scene.cycles.samples = samples
scene.cycles.use_denoising = True
scene.view_settings.view_transform = 'Standard'
scene.view_settings.look = 'None'
scene.view_settings.exposure = 0.0
layer = scene.view_layers[0]
for name in ("use_pass_diffuse_direct", "use_pass_diffuse_indirect", "use_pass_diffuse_color",
             "use_pass_glossy_direct", "use_pass_glossy_indirect", "use_pass_glossy_color",
             "use_pass_emit", "use_pass_normal", "use_pass_position", "use_pass_object_index",
             "use_pass_material_index"):
    setattr(layer, name, True)
settings = render.image_settings
if hasattr(settings, "media_type"):  # Blender 5
    settings.media_type = 'MULTI_LAYER_IMAGE'
settings.file_format = 'OPEN_EXR_MULTILAYER'
settings.color_depth = '32'
render.filepath = os.path.join(out, "cycles.exr")

preferences = bpy.context.preferences.addons["cycles"].preferences
for backend in ("METAL", "OPTIX", "CUDA", "HIP", "ONEAPI"):
    try:
        preferences.compute_device_type = backend
    except TypeError:
        continue
    preferences.get_devices()
    gpus = [d for d in preferences.devices if d.type == backend]
    if gpus:
        for device in preferences.devices:
            device.use = device in gpus
        scene.cycles.device = 'GPU'
        print(f"cycles_render.py: rendering on {backend}")
        break
else:
    print("cycles_render.py: no GPU found, rendering on the CPU")
bpy.ops.render.render(write_still=True)
