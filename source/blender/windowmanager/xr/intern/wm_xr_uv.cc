/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR UV Unwrapping (experimental)
 *
 * The UV menu of meshes in edit mode: seams at the edges that were selected with the hand, and
 * unwrapping with Blender's own operators.
 */

#include "BLI_bit_vector.hh"
#include "BLI_index_range.hh"
#include "BLI_vector.hh"

#include "BKE_context.hh"
#include "BKE_editmesh.hh"
#include "BKE_report.hh"

#include "DEG_depsgraph.hh"

#include "DNA_mesh_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_view3d_types.h"
#include "DNA_windowmanager_types.h"

#include "ED_mesh.hh"
#include "ED_undo.hh"

#include "RNA_access.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "bmesh.hh"

#include "wm_xr_intern.hh"
#include "wm_xr_model.hh"

namespace blender {

/* -------------------------------------------------------------------- */
/** \name Selection
 * \{ */

/** Selects everything, to go back to the selection from before later. */
class XrUvSelectAll {
 private:
  struct Item {
    Object *obedit;
    BitVector<> verts, edges, faces;
  };
  Vector<Item> items_;

  template<typename T> static BitVector<> store(BMesh *bm, const char iter_type, const int num)
  {
    BitVector<> result(num, false);
    BMIter iter;
    T *elem;
    int i;
    BM_ITER_MESH_INDEX (elem, &iter, bm, iter_type, i) {
      result[i].set(BM_elem_flag_test(elem, BM_ELEM_SELECT) != 0);
    }
    return result;
  }

 public:
  XrUvSelectAll(const Span<Object *> objects)
  {
    for (Object *ob : objects) {
      BMesh *bm = BKE_editmesh_from_object(ob)->bm;
      items_.append({ob,
                     store<BMVert>(bm, BM_VERTS_OF_MESH, bm->totvert),
                     store<BMEdge>(bm, BM_EDGES_OF_MESH, bm->totedge),
                     store<BMFace>(bm, BM_FACES_OF_MESH, bm->totface)});
      EDBM_flag_enable_all(bm, BM_ELEM_SELECT);
      EDBM_uvselect_clear(bm);
    }
  }

  /** The operators that ran don't change the topology. */
  void restore()
  {
    for (const Item &item : items_) {
      BMesh *bm = BKE_editmesh_from_object(item.obedit)->bm;
      if (bm->totvert != item.verts.size() || bm->totedge != item.edges.size() ||
          bm->totface != item.faces.size())
      {
        continue;
      }
      EDBM_flag_disable_all(bm, BM_ELEM_SELECT);
      BMIter iter;
      int i;
      BMVert *v;
      BM_ITER_MESH_INDEX (v, &iter, bm, BM_VERTS_OF_MESH, i) {
        if (item.verts[i]) {
          BM_vert_select_set(bm, v, true);
        }
      }
      BMEdge *e;
      BM_ITER_MESH_INDEX (e, &iter, bm, BM_EDGES_OF_MESH, i) {
        if (item.edges[i]) {
          BM_edge_select_set(bm, e, true);
        }
      }
      BMFace *f;
      BM_ITER_MESH_INDEX (f, &iter, bm, BM_FACES_OF_MESH, i) {
        if (item.faces[i]) {
          BM_face_select_set(bm, f, true);
        }
      }
      EDBM_uvselect_clear(bm);
      DEG_id_tag_update(static_cast<ID *>(item.obedit->data), ID_RECALC_SELECT);
    }
  }
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Actions
 * \{ */

static void wm_xr_uv_seam(bContext *C, wmOperator *op, const Span<Object *> objects, const bool clear)
{
  int num = 0;
  for (Object *ob : objects) {
    num += BKE_editmesh_from_object(ob)->bm->totedgesel;
  }
  if (num == 0) {
    BKE_report(op->reports, RPT_WARNING, "Select edges for the seam");
    return;
  }
  wm_xr_model_operator_call(
      C, "MESH_OT_mark_seam", [&](PointerRNA &ptr) { RNA_boolean_set(&ptr, "clear", clear); });
}

/** Are only seams selected, like after marking them? A closed loop also selects its faces. */
static bool wm_xr_uv_only_seams_selected(const bContext *C, const Span<Object *> objects)
{
  if (CTX_data_scene(C)->toolsettings->selectmode & SCE_SELECT_FACE) {
    return false;
  }
  for (Object *ob : objects) {
    BMIter iter;
    BMEdge *e;
    BM_ITER_MESH (e, &iter, BKE_editmesh_from_object(ob)->bm, BM_EDGES_OF_MESH) {
      if (BM_elem_flag_test(e, BM_ELEM_SELECT) && !BM_elem_flag_test(e, BM_ELEM_SEAM)) {
        return false;
      }
    }
  }
  return true;
}

/**
 * Run a UV operator on the selected faces, or on the whole mesh if there are none or if the
 * selection is only the seams.
 */
static void wm_xr_uv_operator(bContext *C, const Span<Object *> objects, const char *idname)
{
  wmOperatorType *ot = WM_operatortype_find(idname, false);
  if (!ot) {
    return;
  }
  bool has_selected_faces = false;
  for (Object *ob : objects) {
    has_selected_faces |= BKE_editmesh_from_object(ob)->bm->totfacesel > 0;
  }
  has_selected_faces = has_selected_faces && !wm_xr_uv_only_seams_selected(C, objects);

  /* UVs are selected like the faces in the 3D view. */
  ToolSettings *ts = CTX_data_scene(C)->toolsettings;
  const auto uv_flag_prev = ts->uv_flag;
  ts->uv_flag |= UV_FLAG_SELECT_SYNC;

  /* One undo step, with the selection from before. */
  wmWindowManager *wm = CTX_wm_manager(C);
  wm->op_undo_depth++;
  bool finished;
  if (has_selected_faces) {
    finished = wm_xr_model_operator_call(C, idname, nullptr);
  }
  else {
    XrUvSelectAll select_all(objects);
    finished = wm_xr_model_operator_call(C, idname, nullptr);
    select_all.restore();
  }
  wm->op_undo_depth--;
  ts->uv_flag = uv_flag_prev;

  if (finished) {
    ED_undo_push(C, ot->name);
  }
}

static void wm_xr_uv_grid_toggle(bContext *C, wmXrSessionState *state)
{
  XrSessionSettings &settings = CTX_wm_manager(C)->xr.session_settings;
  const bool show = (settings.flag & XR_SESSION_SHOW_UV_GRID) == 0;
  SET_FLAG_FROM_TEST(settings.flag, show, XR_SESSION_SHOW_UV_GRID);

  /* Only solid shading draws it. Go back to the other shading, unless it was changed since. */
  int shading = settings.shading.type;
  if (show) {
    state->tools.uv_grid_shading_prev = shading;
    shading = OB_SOLID;
  }
  else if (shading == OB_SOLID && state->tools.uv_grid_shading_prev != 0) {
    shading = state->tools.uv_grid_shading_prev;
  }
  if (shading != settings.shading.type) {
    wm_xr_menu_shading_change(C, [&](PointerRNA &ptr) {
      PropertyRNA *prop = RNA_struct_find_property(&ptr, "type");
      RNA_property_enum_set(&ptr, prop, shading);
      RNA_property_update(C, &ptr, prop);
    });
  }
  WM_event_add_notifier(C, NC_WM | ND_XR_DATA_CHANGED, nullptr);
}

static void wm_xr_uv_editor_show(bContext *C, wmXrSessionState *state)
{
  /* The whole UV map is visible, and what is selected at the object is selected there. */
  CTX_data_scene(C)->toolsettings->uv_flag |= UV_FLAG_SELECT_SYNC;
  WM_event_add_notifier(C, NC_SCENE | ND_TOOLSETTINGS, nullptr);
  wm_xr_editor_show(C, state, wm_xr_editor_from_identifier("UV"));
}

void wm_xr_uv_action(bContext *C,
                     wmOperator *op,
                     wmXrSessionState *state,
                     const eXrUvAction action)
{
  if (action == XR_UV_GRID) {
    wm_xr_uv_grid_toggle(C, state);
    return;
  }
  const Object *obedit = CTX_data_edit_object(C);
  if (!obedit || obedit->type != OB_MESH) {
    BKE_report(op->reports, RPT_WARNING, "UVs are edited in the edit mode of a mesh");
    return;
  }
  const Vector<Object *> objects = wm_xr_direct_edit_objects(C);
  switch (action) {
    case XR_UV_MARK_SEAM:
      wm_xr_uv_seam(C, op, objects, false);
      break;
    case XR_UV_CLEAR_SEAM:
      wm_xr_uv_seam(C, op, objects, true);
      break;
    case XR_UV_UNWRAP:
      wm_xr_uv_operator(C, objects, "UV_OT_unwrap");
      break;
    case XR_UV_SMART_PROJECT:
      wm_xr_uv_operator(C, objects, "UV_OT_smart_project");
      break;
    case XR_UV_PACK_ISLANDS:
      wm_xr_uv_operator(C, objects, "UV_OT_pack_islands");
      break;
    case XR_UV_LIVE_UNWRAP: {
      ToolSettings *ts = CTX_data_scene(C)->toolsettings;
      ts->edge_mode_live_unwrap = !ts->edge_mode_live_unwrap;
      WM_event_add_notifier(C, NC_SCENE | ND_TOOLSETTINGS, nullptr);
      break;
    }
    case XR_UV_EDITOR:
      wm_xr_uv_editor_show(C, state);
      break;
    case XR_UV_GRID:
      break;
  }
}

/** \} */

}  // namespace blender
