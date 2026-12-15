# Edit Blender's starting scene, save it, and render it on the CPU.
import sys
from pathlib import Path

import bpy


work = Path(sys.argv[-1])
project = work / "proof.blend"
scene = bpy.context.scene
cube = scene.objects["Cube"]
cube.location.x = 0.7
cube.rotation_euler.z = 0.4
scene.render.engine = "CYCLES"
scene.cycles.device = "CPU"
scene.cycles.samples = 8
scene.cycles.use_denoising = False
scene.cycles.use_adaptive_sampling = False
scene.render.resolution_x = 64
scene.render.resolution_y = 64
scene.render.resolution_percentage = 100
scene.render.image_settings.file_format = "PNG"
scene.render.filepath = str(work / "first.png")
bpy.ops.wm.save_as_mainfile(filepath=str(project))
bpy.ops.render.render(write_still=True)

bpy.ops.wm.open_mainfile(filepath=str(project))
scene = bpy.context.scene
assert abs(scene.objects["Cube"].location.x - 0.7) < 0.0001
assert abs(scene.objects["Cube"].rotation_euler.z - 0.4) < 0.0001
assert scene.cycles.device == "CPU"
scene.render.filepath = str(work / "second.png")
bpy.ops.render.render(write_still=True)

# PNG metadata can name the open project. Compare the rendered pixels.
first = bpy.data.images.load(str(work / "first.png"))
second = bpy.data.images.load(str(work / "second.png"))
assert first.pixels[:] == second.pixels[:]
