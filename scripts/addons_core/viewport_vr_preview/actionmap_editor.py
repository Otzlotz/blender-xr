# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Editor for the XR action maps (which controller button runs which operator).

The action maps only exist while a VR session runs. Changes take effect when the next VR session
starts. Saving writes them to the user configuration, from where they are loaded instead of the
add-on defaults (see ``defaults.vr_ensure_default_actionmaps``).
"""

if "bpy" in locals():
    import importlib
    importlib.reload(action_map)
    importlib.reload(defaults)
else:
    from . import action_map, defaults

import os

import bpy
from bpy.props import StringProperty
from bpy.types import Operator, Panel, UIList
from bpy_extras.io_utils import ExportHelper, ImportHelper

from .gui import VRButtonsPanel


def _session_state(context):
    return context.window_manager.xr_session_state


def _selected_actionmap(context):
    session_state = _session_state(context)
    if not session_state or len(session_state.actionmaps) == 0:
        return None
    index = session_state.selected_actionmap
    if 0 <= index < len(session_state.actionmaps):
        return session_state.actionmaps[index]
    return None


def _selected_item(context):
    am = _selected_actionmap(context)
    if not am or len(am.actionmap_items) == 0:
        return None
    index = am.selected_item
    if 0 <= index < len(am.actionmap_items):
        return am.actionmap_items[index]
    return None


def _selected_binding(context):
    ami = _selected_item(context)
    if not ami or len(ami.bindings) == 0:
        return None
    index = ami.selected_binding
    if 0 <= index < len(ami.bindings):
        return ami.bindings[index]
    return None


def _unique_name(collection, base):
    names = {elem.name for elem in collection}
    if base not in names:
        return base
    i = 1
    while "{:s}.{:03d}".format(base, i) in names:
        i += 1
    return "{:s}.{:03d}".format(base, i)


class _SessionRunningPoll:
    @classmethod
    def poll(cls, context):
        return _session_state(context) is not None


# -----------------------------------------------------------------------------
# Lists.

class VIEW3D_UL_vr_actionmaps(UIList):
    def draw_item(self, context, layout, _data, item, icon, _active_data, _active_propname, _index):
        layout.label(text=item.name, icon='KEYINGSET')


class VIEW3D_UL_vr_actionmap_items(UIList):
    def draw_item(self, context, layout, _data, item, icon, _active_data, _active_propname, _index):
        row = layout.row(align=True)
        row.label(text=item.name)
        row.label(text=item.op if item.type != 'POSE' else "(Pose)")


class VIEW3D_UL_vr_actionmap_bindings(UIList):
    def draw_item(self, context, layout, _data, item, icon, _active_data, _active_propname, _index):
        layout.label(text=item.name)


# -----------------------------------------------------------------------------
# Operators.

class VIEW3D_OT_vr_actionmap_item_add(_SessionRunningPoll, Operator):
    bl_idname = "view3d.vr_actionmap_item_add"
    bl_label = "Add VR Action"
    bl_description = "Add an action (a controller input that runs an operator) to the action map"
    bl_options = {'REGISTER', 'UNDO'}

    def execute(self, context):
        am = _selected_actionmap(context)
        if not am:
            return {'CANCELLED'}
        ami = am.actionmap_items.new(_unique_name(am.actionmap_items, "action"), False)
        if not ami:
            return {'CANCELLED'}
        ami.type = 'FLOAT'
        ami.user_paths.new("/user/hand/left")
        ami.user_paths.new("/user/hand/right")
        ami.op_mode = 'PRESS'
        am.selected_item = len(am.actionmap_items) - 1
        return {'FINISHED'}


class VIEW3D_OT_vr_actionmap_item_remove(_SessionRunningPoll, Operator):
    bl_idname = "view3d.vr_actionmap_item_remove"
    bl_label = "Remove VR Action"
    bl_description = "Remove the selected action"
    bl_options = {'REGISTER', 'UNDO'}

    def execute(self, context):
        am = _selected_actionmap(context)
        ami = _selected_item(context)
        if not am or not ami:
            return {'CANCELLED'}
        am.actionmap_items.remove(ami)
        am.selected_item = max(0, min(am.selected_item, len(am.actionmap_items) - 1))
        return {'FINISHED'}


class VIEW3D_OT_vr_actionmap_binding_add(_SessionRunningPoll, Operator):
    bl_idname = "view3d.vr_actionmap_binding_add"
    bl_label = "Add VR Binding"
    bl_description = "Add a binding (controller type and input paths) to the selected action"
    bl_options = {'REGISTER', 'UNDO'}

    def execute(self, context):
        ami = _selected_item(context)
        if not ami:
            return {'CANCELLED'}
        amb = ami.bindings.new(_unique_name(ami.bindings, "binding"), False)
        if not amb:
            return {'CANCELLED'}
        amb.profile = "/interaction_profiles/oculus/touch_controller"
        for _path in ami.user_paths:
            amb.component_paths.new("/input/trigger/value")
        amb.threshold = 0.3
        ami.selected_binding = len(ami.bindings) - 1
        return {'FINISHED'}


class VIEW3D_OT_vr_actionmap_binding_remove(_SessionRunningPoll, Operator):
    bl_idname = "view3d.vr_actionmap_binding_remove"
    bl_label = "Remove VR Binding"
    bl_description = "Remove the selected binding"
    bl_options = {'REGISTER', 'UNDO'}

    def execute(self, context):
        ami = _selected_item(context)
        amb = _selected_binding(context)
        if not ami or not amb:
            return {'CANCELLED'}
        ami.bindings.remove(amb)
        ami.selected_binding = max(0, min(ami.selected_binding, len(ami.bindings) - 1))
        return {'FINISHED'}


class VIEW3D_OT_vr_actionmaps_save(_SessionRunningPoll, Operator):
    bl_idname = "view3d.vr_actionmaps_save"
    bl_label = "Save VR Action Maps"
    bl_description = (
        "Save the action maps to the user configuration, they are used instead of the defaults "
        "from the next VR session on"
    )

    def execute(self, context):
        filepath = defaults.vr_get_user_config_path(create=True)
        action_map.vr_save_actionmaps(_session_state(context), filepath)
        self.report({'INFO'}, "Saved VR action maps to " + filepath)
        return {'FINISHED'}


class VIEW3D_OT_vr_actionmaps_reset(Operator):
    bl_idname = "view3d.vr_actionmaps_reset"
    bl_label = "Reset VR Action Maps"
    bl_description = (
        "Remove the saved action maps from the user configuration, the defaults are used from the "
        "next VR session on"
    )

    def invoke(self, context, event):
        return context.window_manager.invoke_confirm(self, event)

    def execute(self, context):
        filepath = defaults.vr_get_user_config_path()
        if os.path.exists(filepath):
            os.remove(filepath)
        self.report({'INFO'}, "VR action maps reset, restart the VR session to use the defaults")
        return {'FINISHED'}


class VIEW3D_OT_vr_actionmaps_export(_SessionRunningPoll, Operator, ExportHelper):
    bl_idname = "view3d.vr_actionmaps_export"
    bl_label = "Export VR Action Maps"
    bl_description = "Export the action maps to a Python file"

    filename_ext = ".py"
    filter_glob: StringProperty(default="*.py", options={'HIDDEN'})

    def execute(self, context):
        action_map.vr_save_actionmaps(_session_state(context), self.filepath)
        return {'FINISHED'}


class VIEW3D_OT_vr_actionmaps_import(Operator, ImportHelper):
    bl_idname = "view3d.vr_actionmaps_import"
    bl_label = "Import VR Action Maps"
    bl_description = (
        "Use action maps from a Python file (exported before) from the next VR session on, they "
        "are copied to the user configuration"
    )

    filename_ext = ".py"
    filter_glob: StringProperty(default="*.py", options={'HIDDEN'})

    def execute(self, context):
        import shutil
        if not os.path.exists(self.filepath):
            self.report({'ERROR'}, "File not found")
            return {'CANCELLED'}
        shutil.copyfile(self.filepath, defaults.vr_get_user_config_path(create=True))
        self.report({'INFO'}, "VR action maps imported, restart the VR session to use them")
        return {'FINISHED'}


# -----------------------------------------------------------------------------
# Panels.

class VIEW3D_PT_vr_actionmaps_editor(VRButtonsPanel, Panel):
    bl_label = "Edit Action Maps"
    bl_parent_id = "VIEW3D_PT_vr_actionmaps"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        session_state = _session_state(context)

        row = layout.row(align=True)
        row.operator("view3d.vr_actionmaps_import", text="Import", icon='IMPORT')
        row.operator("view3d.vr_actionmaps_export", text="Export", icon='EXPORT')
        row = layout.row(align=True)
        row.operator("view3d.vr_actionmaps_save", text="Save", icon='FILE_TICK')
        row.operator("view3d.vr_actionmaps_reset", text="Reset", icon='LOOP_BACK')

        if os.path.exists(defaults.vr_get_user_config_path()):
            layout.label(text="Using saved action maps", icon='INFO')

        if not session_state:
            layout.label(text="Start the VR session to edit the action maps", icon='INFO')
            return

        layout.label(text="Changes take effect when the VR session is restarted")

        layout.template_list(
            "VIEW3D_UL_vr_actionmaps", "", session_state, "actionmaps",
            session_state, "selected_actionmap", rows=2)

        am = _selected_actionmap(context)
        if not am:
            return

        layout.label(text="Actions")
        row = layout.row()
        row.template_list(
            "VIEW3D_UL_vr_actionmap_items", "", am, "actionmap_items", am, "selected_item", rows=6)
        col = row.column(align=True)
        col.operator("view3d.vr_actionmap_item_add", icon='ADD', text="")
        col.operator("view3d.vr_actionmap_item_remove", icon='REMOVE', text="")

        ami = _selected_item(context)
        if not ami:
            return

        box = layout.box()
        box.use_property_split = True
        box.use_property_decorate = False
        box.prop(ami, "name")
        box.prop(ami, "type")
        box.label(text="Hands")
        for path in ami.user_paths:
            box.prop(path, "path", text="")
        if ami.type == 'POSE':
            box.prop(ami, "pose_is_controller_grip")
            box.prop(ami, "pose_is_controller_aim")
        elif ami.type != 'VIBRATION':
            box.prop(ami, "op", text="Operator")
            box.prop(ami, "op_mode", text="Mode")
            box.prop(ami, "bimanual")
            box.prop(ami, "haptic_name", text="Haptic")
            if ami.haptic_name:
                box.prop(ami, "haptic_match_user_paths")
                box.prop(ami, "haptic_duration")
                box.prop(ami, "haptic_frequency")
                box.prop(ami, "haptic_amplitude")
                box.prop(ami, "haptic_mode")

        layout.label(text="Bindings (one per controller type)")
        row = layout.row()
        row.template_list(
            "VIEW3D_UL_vr_actionmap_bindings", "", ami, "bindings", ami, "selected_binding", rows=4)
        col = row.column(align=True)
        col.operator("view3d.vr_actionmap_binding_add", icon='ADD', text="")
        col.operator("view3d.vr_actionmap_binding_remove", icon='REMOVE', text="")

        amb = _selected_binding(context)
        if not amb:
            return

        box = layout.box()
        box.use_property_split = True
        box.use_property_decorate = False
        box.prop(amb, "name")
        box.prop(amb, "profile")
        box.label(text="Inputs (one per hand, same order as the hands)")
        for path in amb.component_paths:
            box.prop(path, "path", text="")
        if ami.type == 'POSE':
            box.prop(amb, "pose_location")
            box.prop(amb, "pose_rotation")
        else:
            box.prop(amb, "threshold")
            box.prop(amb, "axis0_region")
            box.prop(amb, "axis1_region")


classes = (
    VIEW3D_UL_vr_actionmaps,
    VIEW3D_UL_vr_actionmap_items,
    VIEW3D_UL_vr_actionmap_bindings,

    VIEW3D_OT_vr_actionmap_item_add,
    VIEW3D_OT_vr_actionmap_item_remove,
    VIEW3D_OT_vr_actionmap_binding_add,
    VIEW3D_OT_vr_actionmap_binding_remove,
    VIEW3D_OT_vr_actionmaps_save,
    VIEW3D_OT_vr_actionmaps_reset,
    VIEW3D_OT_vr_actionmaps_export,
    VIEW3D_OT_vr_actionmaps_import,

    VIEW3D_PT_vr_actionmaps_editor,
)


def register():
    for cls in classes:
        bpy.utils.register_class(cls)


def unregister():
    for cls in reversed(classes):
        bpy.utils.unregister_class(cls)
