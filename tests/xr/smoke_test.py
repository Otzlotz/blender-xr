# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Does a build start and is its VR add-on usable, without a headset or an OpenXR runtime?

With ``--background`` only the add-on is loaded, with a window its interface is drawn too, VR is
started (which has to fail with a message, not a crash) and a file is saved and loaded::

   blender --background --factory-startup --python-exit-code 1 --python tests/xr/smoke_test.py
   blender --factory-startup --python-exit-code 1 --python tests/xr/smoke_test.py -- OUTPUT_DIR

The last line of a successful run is ``XR_SMOKE PASSED``.
"""

import os
import sys
import tempfile
import traceback

import bpy

ADDON = "viewport_vr_preview"
OPERATORS = (
    # C++.
    "xr_session_toggle",
    "xr_navigation_grab",
    "xr_transform_grab",
    "xr_ui_panel_toggle",
    "xr_ui_layout_save",
    "xr_ui_layout_load",
    "xr_ui_layout_template",
    # Add-on.
    "xr_mode_switch",
)

args = sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else []
output_dir = args[0] if args else tempfile.mkdtemp()
os.makedirs(output_dir, exist_ok=True)


def log(*values):
    print("XR_SMOKE", *values, flush=True)


def check(name, ok, info=""):
    log("ok" if ok else "FAILED", name, info)
    if not ok:
        raise AssertionError(name)


def test_files():
    # Files that are stored in Git LFS are small text files if a build misses to fetch them. Then
    # there are no brushes, for example.
    pointers = []
    for name in ("datafiles", "scripts"):
        for path, _, files in os.walk(os.path.join(bpy.utils.resource_path('LOCAL'), name)):
            for file in files:
                with open(os.path.join(path, file), "rb") as f:
                    if f.read(40).startswith(b"version https://git-lfs"):
                        pointers.append(file)
    check("data files are complete", not pointers, pointers)


def test_addon():
    import addon_utils
    log(bpy.app.version_string, bpy.app.build_platform.decode(), bpy.app.build_type.decode())
    check("built with OpenXR", bpy.app.build_options.xr_openxr)
    # Twice, disabling must leave nothing behind.
    for _ in range(2):
        check("enable add-on", addon_utils.enable(ADDON, default_set=True) is not None)
        for name in OPERATORS:
            getattr(bpy.ops.wm, name).get_rna_type()  # Raises an exception if it doesn't exist.
        check("add-on preferences", bpy.context.preferences.addons[ADDON].preferences is not None)
        addon_utils.disable(ADDON, default_set=True)
        check("disable add-on", not hasattr(bpy.types, "WM_OT_xr_mode_switch"))
    addon_utils.enable(ADDON, default_set=True)


def view3d_override():
    win = bpy.context.window_manager.windows[0]
    area = next(area for area in win.screen.areas if area.type == 'VIEW_3D')
    region = next(region for region in area.regions if region.type == 'WINDOW')
    return bpy.context.temp_override(window=win, screen=win.screen, area=area, region=region)


def show_sidebar():
    import gpu
    log("GPU:", gpu.platform.backend_type_get(), gpu.platform.renderer_get(), gpu.platform.version_get())
    with view3d_override():
        bpy.context.space_data.show_region_ui = True


def show_vr_tab():
    with view3d_override():
        region = next(region for region in bpy.context.area.regions if region.type == 'UI')
        region.active_panel_category = "VR"
        bpy.context.area.tag_redraw()


def start_vr():
    # Without a runtime this reports an error, which Python raises as an exception.
    for name in ("xr_session_toggle", "xr_mode_switch"):
        try:
            with view3d_override():
                log(name, getattr(bpy.ops.wm, name)())
        except RuntimeError as ex:
            log(name, "reported:", str(ex).strip())
    check("no session without runtime", bpy.context.window_manager.xr_session_state is None)


def edit():
    with view3d_override():
        bpy.ops.mesh.primitive_uv_sphere_add(location=(0.0, 0.0, 2.0))
        bpy.context.object.name = "Smoke"
        bpy.ops.object.mode_set(mode='EDIT')
        bpy.ops.mesh.subdivide()
        bpy.ops.object.mode_set(mode='OBJECT')
        bpy.ops.wm.window_new()


def save_and_load():
    path = os.path.join(output_dir, "smoke.blend")
    with view3d_override():
        bpy.ops.wm.save_as_mainfile(filepath=path)
        bpy.ops.wm.open_mainfile(filepath=path)


def after_load():
    check("object after loading", "Smoke" in bpy.data.objects)
    with view3d_override():
        bpy.ops.screen.screenshot(filepath=os.path.join(output_dir, "smoke.png"))


# Time for a few redraws after each step.
steps = [show_sidebar, show_vr_tab, start_vr, edit, save_and_load, after_load]


def run_steps():
    if not steps:
        log("PASSED")
        bpy.ops.wm.quit_blender()
        return None
    try:
        steps.pop(0)()
    except Exception:
        # Exceptions in timers don't end Blender.
        traceback.print_exc()
        sys.stdout.flush()
        os._exit(1)
    return 2.0


test_addon()
test_files()
if bpy.app.background:
    log("PASSED")
else:
    bpy.app.timers.register(run_steps, first_interval=2.0, persistent=True)
