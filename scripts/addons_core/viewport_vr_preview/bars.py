# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Contents of the floating bars in VR (see `wm_xr_ui_bars.cc` for the bars themselves).

Each bar is a regular panel of the Properties editor, but in a context that is only used by the
windows of the bars. They only show settings that Blender has anyway.
"""

if "bpy" in locals():
    import importlib
    importlib.reload(gui)
else:
    from . import gui

import bpy
from bpy.types import Panel
from bl_ui.properties_paint_common import UnifiedPaintPanel
from bl_ui.space_toolsystem_common import ToolSelectPanelHelper


class VRBar:
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "vr"
    bl_options = {'HIDE_HEADER'}


def principled_node(material):
    """The Principled BSDF that is connected to the output, or None."""
    if material is None or material.node_tree is None:
        return None
    output = material.node_tree.get_output_node('ALL')
    if output is None or not output.inputs["Surface"].is_linked:
        return None
    node = output.inputs["Surface"].links[0].from_node
    return node if node.type == 'BSDF_PRINCIPLED' else None


def draw_material_color(layout, material):
    """Base color of the material, as shown in the viewport."""
    node = principled_node(material)
    if node is None:
        layout.prop(material, "diffuse_color", text="Color")
        return
    socket = node.inputs["Base Color"]
    if socket.is_linked:
        layout.label(text="Color from Nodes", icon='NODE_MATERIAL')
    else:
        layout.prop(socket, "default_value", text="Color")


class VR_PT_bar_tool(VRBar, Panel):
    bl_label = "Tool"

    @staticmethod
    def draw_brush(context, layout, brush):
        paint = UnifiedPaintPanel
        settings = paint.paint_settings_from_active_tool(context)
        unified = settings.unified_paint_settings

        size_owner = unified if brush.use_unified_size else brush
        size = "unprojected_size" if size_owner.use_locked_size == 'SCENE' else "size"

        layout.label(text=brush.name, icon='BRUSH_DATA', translate=False)
        col = layout.column(align=True)
        paint.prop_unified(
            col, context, brush, size,
            unified_name="use_unified_size", text="Size", slider=True, header=True,
        )
        paint.prop_unified(
            col, context, brush, "strength",
            unified_name="use_unified_strength", text="Strength", slider=True, header=True,
        )
        if context.mode == 'PAINT_WEIGHT':
            paint.prop_unified(
                col, context, brush, "weight",
                unified_name="use_unified_weight", text="Weight", slider=True, header=True,
            )
        elif (
                context.mode in {'PAINT_VERTEX', 'PAINT_TEXTURE'} or
                (context.mode == 'SCULPT' and brush.sculpt_capabilities.has_color)
        ):
            row = layout.row(align=True)
            paint.prop_unified_color(row, context, brush, "color", text="")
            paint.prop_unified_color(row, context, brush, "secondary_color", text="")

    def draw(self, context):
        layout = self.layout

        if UnifiedPaintPanel.get_brush_mode(context) is not None:
            settings = UnifiedPaintPanel.paint_settings_from_active_tool(context)
            if settings is not None and settings.brush is not None:
                self.draw_brush(context, layout, settings.brush)
                return

        layout.use_property_decorate = False
        try:
            tool = ToolSelectPanelHelper.draw_active_tool_header(
                context, layout.column(),
                show_tool_icon_always=True,
                tool_key=('VIEW_3D', context.mode),
            )
        except AttributeError:
            # A few tools only support the header of a 3D viewport.
            tool = True
        if tool is None:
            layout.label(text="No Active Tool")

        tool_settings = context.tool_settings
        row = layout.row(align=True)
        row.prop(tool_settings, "use_snap", text="Snap", toggle=True)
        if context.mode == 'OBJECT':
            row.prop(tool_settings, "use_proportional_edit_objects", text="Proportional", toggle=True)
        else:
            row.prop(tool_settings, "use_proportional_edit", text="Proportional", toggle=True)


class VR_PT_bar_object(VRBar, Panel):
    bl_label = "Object"

    def draw(self, context):
        layout = self.layout
        layout.use_property_decorate = False
        ob = context.active_object
        if ob is None:
            layout.label(text="No Active Object", icon='OBJECT_DATA')
            return

        layout.prop(ob, "name", text="", icon='OBJECT_DATA')
        if ob.type in {'MESH', 'CURVE', 'SURFACE', 'FONT', 'META', 'CURVES', 'VOLUME', 'GREASEPENCIL', 'LATTICE'}:
            layout.row(align=True).prop(ob, "dimensions", text="")
        else:
            layout.row(align=True).prop(ob, "scale", text="")

        material = ob.active_material
        if ob.type == 'LIGHT':
            row = layout.row(align=True)
            row.prop(ob.data, "color", text="")
            row.prop(ob.data, "energy", text="Power")
        elif material is not None:
            draw_material_color(layout, material)

        row = layout.row(align=True)
        row.prop(ob, "display_type", text="")
        row.prop(ob, "show_wire", text="Wireframe", toggle=True)
        row.prop(ob, "show_in_front", text="In Front", toggle=True)


class VR_PT_bar_scene(VRBar, Panel):
    bl_label = "Scene"

    def draw(self, context):
        layout = self.layout
        layout.use_property_decorate = False
        scene = context.scene

        row = layout.row(align=True)
        row.operator("screen.frame_jump", text="", icon='REW').end = False
        row.operator(
            "screen.animation_play", text="",
            icon='PAUSE' if context.screen.is_animation_playing else 'PLAY',
        )
        row.prop(scene, "frame_current", text="Frame")

        ob = context.active_object
        light = ob if ob is not None and ob.type == 'LIGHT' else next(
            (ob for ob in context.view_layer.objects if ob.type == 'LIGHT' and ob.visible_get()),
            None,
        )
        if light is not None:
            row = layout.row(align=True)
            row.prop(light.data, "energy", text=light.name, translate=False)
            sub = row.row(align=True)
            sub.ui_units_x = 3
            sub.prop(light.data, "color", text="")

        settings = context.window_manager.xr_session_settings
        row = layout.row(align=True)
        row.prop(settings, "show_floor", text="Floor", toggle=True)
        row.prop(settings, "show_passthrough", text="Passthrough", toggle=True)
        row.prop(settings, "show_selection", text="Selection", toggle=True)


class VR_PT_bar_favorites(VRBar, Panel):
    bl_label = "Quick Favorites"

    def draw(self, _context):
        self.layout.menu_contents("SCREEN_MT_user_menu")


def draw_windows_panel(self, _context):
    layout = self.layout
    layout.label(text="Bars")
    flow = layout.grid_flow(columns=2, even_columns=True, align=True)
    for identifier, name in (
            ('TOOL', "Tool"),
            ('OBJECT', "Object"),
            ('SCENE', "Scene"),
            ('FAVORITES', "Quick Favorites"),
    ):
        flow.operator("wm.xr_ui_bar", text=name).type = identifier


classes = (
    VR_PT_bar_tool,
    VR_PT_bar_object,
    VR_PT_bar_scene,
    VR_PT_bar_favorites,
)


def register():
    for cls in classes:
        bpy.utils.register_class(cls)
    gui.VIEW3D_PT_vr_ui_windows.append(draw_windows_panel)


def unregister():
    gui.VIEW3D_PT_vr_ui_windows.remove(draw_windows_panel)
    for cls in classes:
        bpy.utils.unregister_class(cls)
