"""grab.py: report Blender's default cube and last operator to check.py.

Blender runs it with --python in a desktop, and FILE is the last word of
Blender's command line, after the double dash that ends Blender's own
options. Five times a second it writes FILE anew, as one line: the last
operator that Blender registered, or `none`, then the cube's location, its
rotation in radians and its scale, nine numbers. check.py works the cube by
the pointer and reads the line once the operator it started is the last.
"""

import os
import sys

import bpy


REPORT = sys.argv[sys.argv.index("--") + 1]


def report():
    """Write the line, and keep the cube selected and active until the first
    operator runs, as a click on it would leave it."""
    operators = bpy.context.window_manager.operators
    last = operators[-1].bl_idname if operators else "none"
    cube = bpy.data.objects["Cube"]
    if not operators:
        layer = bpy.context.scene.view_layers[0]
        cube.select_set(True, view_layer=layer)
        layer.objects.active = cube
    numbers = (*cube.location, *cube.rotation_euler, *cube.scale)
    with open(REPORT + ".new", "w", encoding="ascii") as out:
        out.write(" ".join([last, *(f"{n:.4f}" for n in numbers)]) + "\n")
    os.replace(REPORT + ".new", REPORT)
    return 0.2


bpy.app.timers.register(report, first_interval=0.2, persistent=True)
