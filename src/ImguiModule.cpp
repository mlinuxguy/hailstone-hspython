// SPDX-License-Identifier: GPL-2.0-only
/* HSPython for Hailstone — Dear ImGui drawing for Python macros.
 *
 * A script registers a draw callback with mq.imgui.init(name, fn). The plugin's
 * OnUpdateImGui runs inside the client's ImGui frame once a refresh, on the
 * client's thread; there it takes the GIL and calls each registered callback.
 * The callback draws with the `imgui` module (a thin C binding over the client's
 * imgui.dll), the same widgets MacroQuest's Lua scripts call through `ImGui`.
 *
 * Game data is read on the script's own thread (mq.parse and friends); a draw
 * callback must only draw the snapshot the script last published (assigning a
 * new list/tuple in the script is atomic under the GIL), because the callback
 * runs between the script's ticks.
 *
 * ImGui's global context is the client's: OnUpdateImGui calls
 * ImGui::SetCurrentContext with host->imgui_context() before the callbacks.
 */
#include "imgui.h"

#include "PythonCommon.h"

HAILSTONE_PLUGIN_IMGUI

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace pyhost {

namespace {

struct Window {
    std::string name;
    PyObject* fn = nullptr;
    Script* owner = nullptr;
};

std::mutex g_win_mu;
std::vector<Window> g_windows;

/* True while a draw callback is running: the client's thread inside OnUpdateImGui. */
thread_local bool tl_in_draw = false;

/* Widgets belong in the draw callback (the client's ImGui frame), never on the script's thread. */
bool InDraw() {
    if (!tl_in_draw) {
        PyErr_SetString(PyExc_RuntimeError,
                        "imgui calls are only allowed inside the draw callback registered with mq.imgui.init()");
        return false;
    }
    return true;
}

/* ImGui checks its arguments with IM_ASSERT, which a release build compiles out, so what a script could get wrong and
 * ImGui would then read or write out of bounds is checked here. */
bool InTable() {
    if (!InDraw()) return false;
    if (ImGui::TableGetColumnCount() > 0) return true;
    PyErr_SetString(PyExc_RuntimeError, "this call belongs between imgui.begin_table() (when it returned True) and imgui.end_table()");
    return false;
}

bool InRange(const char* what, int value, int low, int high) {
    if (value >= low && value <= high) return true;
    PyErr_Format(PyExc_ValueError, "%s must be %d to %d, not %d", what, low, high, value);
    return false;
}

constexpr int kMaxColumns = 511; /* ImGui's IMGUI_TABLE_MAX_COLUMNS is 512, exclusive */

/* The textures item_icon/spell_icon gave the running callback, the only ones draw_image takes: another number is not
 * a texture, and one kept from an earlier frame may have been freed. Used on the client's thread only. */
std::vector<unsigned long long> g_draw_textures;

PyObject* Bool(bool b) { return PyBool_FromLong(b ? 1 : 0); }

const char* OptStr(PyObject* o) { return o && o != Py_None ? PyUnicode_AsUTF8(o) : nullptr; }

/* ---- windows ---- */

/* begin(name, open_state=None) -> (still_open, visible)
 * open_state: a one-element list (e.g. [True]) that receives False when the window's X is clicked. */
PyObject* PyBegin(PyObject*, PyObject* args) {
    const char* name = nullptr;
    PyObject* state = Py_None;
    if (!PyArg_ParseTuple(args, "s|O", &name, &state)) return nullptr;
    if (!InDraw()) return nullptr;
    bool open = true;
    bool* p_open = nullptr;
    if (state != Py_None) {
        if (!PySequence_Check(state) || PySequence_Size(state) < 1) {
            PyErr_SetString(PyExc_TypeError, "open_state must be a sequence with one item (e.g. [True])");
            return nullptr;
        }
        PyObject* item = PySequence_GetItem(state, 0);
        if (!item) return nullptr;
        open = PyObject_IsTrue(item) == 1;
        Py_DECREF(item);
        p_open = &open;
    }
    const bool visible = ImGui::Begin(name, p_open);
    if (p_open) {
        PyObject* b = Bool(open);
        if (b) {
            if (PySequence_SetItem(state, 0, b) != 0) PyErr_Clear();
            Py_DECREF(b);
        }
    }
    return Py_BuildValue("(NN)", Bool(open), Bool(visible));
}

PyObject* PyEnd(PyObject*, PyObject*) {
    if (!InDraw()) return nullptr;
    ImGui::End();
    Py_RETURN_NONE;
}

PyObject* PySetNextWindowSize(PyObject*, PyObject* args) {
    float w = 0, h = 0;
    int cond = 0;
    if (!PyArg_ParseTuple(args, "ff|i", &w, &h, &cond)) return nullptr;
    if (!InDraw()) return nullptr;
    ImGui::SetNextWindowSize(ImVec2(w, h), cond);
    Py_RETURN_NONE;
}

PyObject* PySetNextWindowSizeConstraints(PyObject*, PyObject* args) {
    float minw = 0, minh = 0, maxw = 0, maxh = 0;
    if (!PyArg_ParseTuple(args, "ffff", &minw, &minh, &maxw, &maxh)) return nullptr;
    if (!InDraw()) return nullptr;
    ImGui::SetNextWindowSizeConstraints(ImVec2(minw, minh), ImVec2(maxw, maxh));
    Py_RETURN_NONE;
}

/* ---- text and simple widgets ---- */

PyObject* PyText(PyObject*, PyObject* args) {
    const char* s = nullptr;
    if (!PyArg_ParseTuple(args, "s", &s)) return nullptr;
    if (!InDraw()) return nullptr;
    ImGui::TextUnformatted(s);
    Py_RETURN_NONE;
}

PyObject* PyTextColored(PyObject*, PyObject* args) {
    float r = 1, g = 1, b = 1, a = 1;
    const char* s = nullptr;
    if (!PyArg_ParseTuple(args, "ffffs", &r, &g, &b, &a, &s)) return nullptr;
    if (!InDraw()) return nullptr;
    ImGui::TextColored(ImVec4(r, g, b, a), "%s", s);
    Py_RETURN_NONE;
}

PyObject* PyTextDisabled(PyObject*, PyObject* args) {
    const char* s = nullptr;
    if (!PyArg_ParseTuple(args, "s", &s)) return nullptr;
    if (!InDraw()) return nullptr;
    ImGui::TextDisabled("%s", s);
    Py_RETURN_NONE;
}

PyObject* PySeparator(PyObject*, PyObject*) {
    if (!InDraw()) return nullptr;
    ImGui::Separator();
    Py_RETURN_NONE;
}

PyObject* PySameLine(PyObject*, PyObject* args) {
    float offset = 0.0f, spacing = -1.0f;
    if (!PyArg_ParseTuple(args, "|ff", &offset, &spacing)) return nullptr;
    if (!InDraw()) return nullptr;
    ImGui::SameLine(offset, spacing);
    Py_RETURN_NONE;
}

/* selectable(label, selected=False, flags=0, width=0, height=0) -> (selected, pressed) */
PyObject* PySelectable(PyObject*, PyObject* args) {
    const char* label = nullptr;
    int selected = 0, flags = 0;
    float w = 0, h = 0;
    if (!PyArg_ParseTuple(args, "s|piff", &label, &selected, &flags, &w, &h)) return nullptr;
    if (!InDraw()) return nullptr;
    const bool pressed = ImGui::Selectable(label, selected != 0, static_cast<ImGuiSelectableFlags>(flags), ImVec2(w, h));
    return Py_BuildValue("(NN)", Bool(selected != 0), Bool(pressed));
}

/* checkbox(label, value) -> (value, changed) */
PyObject* PyCheckbox(PyObject*, PyObject* args) {
    const char* label = nullptr;
    int value = 0;
    if (!PyArg_ParseTuple(args, "sp", &label, &value)) return nullptr;
    if (!InDraw()) return nullptr;
    bool v = value != 0;
    const bool changed = ImGui::Checkbox(label, &v);
    return Py_BuildValue("(NN)", Bool(v), Bool(changed));
}

PyObject* PyButton(PyObject*, PyObject* args) {
    const char* label = nullptr;
    if (!PyArg_ParseTuple(args, "s", &label)) return nullptr;
    if (!InDraw()) return nullptr;
    return Bool(ImGui::Button(label));
}

PyObject* PyIsItemHovered(PyObject*, PyObject*) {
    if (!InDraw()) return nullptr;
    return Bool(ImGui::IsItemHovered());
}

PyObject* PyBeginTooltip(PyObject*, PyObject*) {
    if (!InDraw()) return nullptr;
    return Bool(ImGui::BeginTooltip());
}

PyObject* PyEndTooltip(PyObject*, PyObject*) {
    if (!InDraw()) return nullptr;
    ImGui::EndTooltip();
    Py_RETURN_NONE;
}

PyObject* PyPushId(PyObject*, PyObject* args) {
    const char* s = nullptr;
    if (!PyArg_ParseTuple(args, "s", &s)) return nullptr;
    if (!InDraw()) return nullptr;
    ImGui::PushID(s);
    Py_RETURN_NONE;
}

PyObject* PyPopId(PyObject*, PyObject*) {
    if (!InDraw()) return nullptr;
    ImGui::PopID();
    Py_RETURN_NONE;
}

/* push_style_color(col, r, g, b, a) */
PyObject* PyPushStyleColor(PyObject*, PyObject* args) {
    int col = 0;
    float r = 1, g = 1, b = 1, a = 1;
    if (!PyArg_ParseTuple(args, "iffff", &col, &r, &g, &b, &a)) return nullptr;
    if (!InDraw() || !InRange("push_style_color: col", col, 0, ImGuiCol_COUNT - 1)) return nullptr;
    ImGui::PushStyleColor(static_cast<ImGuiCol>(col), ImVec4(r, g, b, a));
    Py_RETURN_NONE;
}

PyObject* PyPopStyleColor(PyObject*, PyObject* args) {
    int n = 1;
    if (!PyArg_ParseTuple(args, "|i", &n)) return nullptr;
    if (!InDraw()) return nullptr;
    ImGui::PopStyleColor(n);
    Py_RETURN_NONE;
}

PyObject* PyGetWindowSize(PyObject*, PyObject*) {
    if (!InDraw()) return nullptr;
    const ImVec2 v = ImGui::GetWindowSize();
    return Py_BuildValue("(ff)", v.x, v.y);
}

PyObject* PyGetCursorScreenPos(PyObject*, PyObject*) {
    if (!InDraw()) return nullptr;
    const ImVec2 v = ImGui::GetCursorScreenPos();
    return Py_BuildValue("(ff)", v.x, v.y);
}

PyObject* PyGetCursorPosX(PyObject*, PyObject*) {
    if (!InDraw()) return nullptr;
    return PyFloat_FromDouble(ImGui::GetCursorPosX());
}

PyObject* PySetCursorPosX(PyObject*, PyObject* args) {
    float x = 0;
    if (!PyArg_ParseTuple(args, "f", &x)) return nullptr;
    if (!InDraw()) return nullptr;
    ImGui::SetCursorPosX(x);
    Py_RETURN_NONE;
}

PyObject* PyGetContentRegionAvail(PyObject*, PyObject*) {
    if (!InDraw()) return nullptr;
    const ImVec2 v = ImGui::GetContentRegionAvail();
    return Py_BuildValue("(ff)", v.x, v.y);
}

PyObject* PyGetFrameHeight(PyObject*, PyObject*) {
    if (!InDraw()) return nullptr;
    return PyFloat_FromDouble(ImGui::GetFrameHeight());
}

PyObject* PyCalcTextSize(PyObject*, PyObject* args) {
    const char* text = nullptr;
    if (!PyArg_ParseTuple(args, "s", &text)) return nullptr;
    if (!InDraw()) return nullptr;
    const ImVec2 v = ImGui::CalcTextSize(text);
    return Py_BuildValue("(ff)", v.x, v.y);
}

struct StyleVarDef {
    const char* name;
    ImVec2 ImGuiStyle::* vec2;
    float ImGuiStyle::* flt;
};

const StyleVarDef kStyleVars[] = {
    {"WindowPadding", &ImGuiStyle::WindowPadding, nullptr},
    {"WindowMinSize", &ImGuiStyle::WindowMinSize, nullptr},
    {"WindowTitleAlign", &ImGuiStyle::WindowTitleAlign, nullptr},
    {"FramePadding", &ImGuiStyle::FramePadding, nullptr},
    {"ItemSpacing", &ImGuiStyle::ItemSpacing, nullptr},
    {"ItemInnerSpacing", &ImGuiStyle::ItemInnerSpacing, nullptr},
    {"CellPadding", &ImGuiStyle::CellPadding, nullptr},
    {"IndentSpacing", nullptr, &ImGuiStyle::IndentSpacing},
    {"ScrollbarSize", nullptr, &ImGuiStyle::ScrollbarSize},
    {"FrameBorderSize", nullptr, &ImGuiStyle::FrameBorderSize},
    {"WindowBorderSize", nullptr, &ImGuiStyle::WindowBorderSize},
};

/* get_style_var(name) -> float | (x, y): a few ImGuiStyle values for layout math. */
PyObject* PyGetStyleVar(PyObject*, PyObject* args) {
    const char* name = nullptr;
    if (!PyArg_ParseTuple(args, "s", &name)) return nullptr;
    if (!InDraw()) return nullptr;
    for (const StyleVarDef& v : kStyleVars) {
        if (std::string(v.name) == name) {
            const ImGuiStyle& st = ImGui::GetStyle();
            if (v.vec2) {
                const ImVec2& p = st.*(v.vec2);
                return Py_BuildValue("(ff)", p.x, p.y);
            }
            return PyFloat_FromDouble(st.*(v.flt));
        }
    }
    PyErr_Format(PyExc_KeyError, "unknown style var %s", name);
    return nullptr;
}

/* ---- columns, combo, item width (E3Next ImGui.Columns/Combo/PushItemWidth) ---- */

PyObject* PyColumns(PyObject*, PyObject* args) {
    int n = 1;
    const char* id = nullptr;
    int border = 0; /* "p" writes an int */
    if (!PyArg_ParseTuple(args, "i|sp", &n, &id, &border)) return nullptr;
    if (!InDraw() || !InRange("columns: n", n, 1, kMaxColumns)) return nullptr;
    ImGui::Columns(n, id, border != 0);
    Py_RETURN_NONE;
}

PyObject* PyNextColumn(PyObject*, PyObject*) {
    if (!InDraw()) return nullptr;
    ImGui::NextColumn();
    Py_RETURN_NONE;
}

/* combo(label, current_index, items) -> new_index
 * items is a list/tuple of strings (or one "\\0"-separated string, as Lua passes). */
PyObject* PyCombo(PyObject*, PyObject* args) {
    const char* label = nullptr;
    int cur = 0;
    PyObject* items = nullptr;
    if (!PyArg_ParseTuple(args, "siO", &label, &cur, &items)) return nullptr;
    if (!InDraw()) return nullptr;
    std::string buf;
    if (PyUnicode_Check(items)) {
        Py_ssize_t len = 0;
        const char* s = PyUnicode_AsUTF8AndSize(items, &len);
        if (!s) return nullptr;
        buf.assign(s, len);
        if (buf.empty() || buf.back() != '\0') buf.push_back('\0');
    } else if (PySequence_Check(items)) {
        const Py_ssize_t n = PySequence_Size(items);
        if (n < 0) return nullptr;
        for (Py_ssize_t i = 0; i < n; ++i) {
            PyObject* it = PySequence_GetItem(items, i);
            if (!it) return nullptr;
            const char* s = PyUnicode_AsUTF8(it);
            if (!s) { Py_DECREF(it); return nullptr; }
            buf += s;
            buf.push_back('\0');
            Py_DECREF(it);
        }
    } else {
        PyErr_SetString(PyExc_TypeError, "combo: items must be a sequence of strings or a string");
        return nullptr;
    }
    if (buf.empty()) buf.push_back('\0');
    ImGui::Combo(label, &cur, buf.c_str());
    return PyLong_FromLong(cur);
}

PyObject* PyPushItemWidth(PyObject*, PyObject* args) {
    float w = 0;
    if (!PyArg_ParseTuple(args, "f", &w)) return nullptr;
    if (!InDraw()) return nullptr;
    ImGui::PushItemWidth(w);
    Py_RETURN_NONE;
}

PyObject* PyPopItemWidth(PyObject*, PyObject*) {
    if (!InDraw()) return nullptr;
    ImGui::PopItemWidth();
    Py_RETURN_NONE;
}

/* ---- tables ---- */

PyObject* PyBeginTable(PyObject*, PyObject* args) {
    const char* name = nullptr;
    int cols = 0, flags = 0;
    if (!PyArg_ParseTuple(args, "si|i", &name, &cols, &flags)) return nullptr;
    if (!InDraw() || !InRange("begin_table: columns", cols, 1, kMaxColumns)) return nullptr;
    return Bool(ImGui::BeginTable(name, cols, static_cast<ImGuiTableFlags>(flags)));
}

PyObject* PyEndTable(PyObject*, PyObject*) {
    if (!InDraw()) return nullptr;
    ImGui::EndTable();
    Py_RETURN_NONE;
}

/* table_setup_column(label, flags=0, width=0.0) */
PyObject* PyTableSetupColumn(PyObject*, PyObject* args) {
    const char* label = nullptr;
    int flags = 0;
    float width = 0.0f;
    if (!PyArg_ParseTuple(args, "s|if", &label, &flags, &width)) return nullptr;
    if (!InTable()) return nullptr;
    ImGui::TableSetupColumn(label, static_cast<ImGuiTableColumnFlags>(flags), width);
    Py_RETURN_NONE;
}

PyObject* PyTableSetupScrollFreeze(PyObject*, PyObject* args) {
    int cols = 0, rows = 0;
    if (!PyArg_ParseTuple(args, "ii", &cols, &rows)) return nullptr;
    if (!InTable() || !InRange("table_setup_scroll_freeze: cols", cols, 0, kMaxColumns) ||
        !InRange("table_setup_scroll_freeze: rows", rows, 0, 127))
        return nullptr;
    ImGui::TableSetupScrollFreeze(cols, rows);
    Py_RETURN_NONE;
}

PyObject* PyTableHeadersRow(PyObject*, PyObject*) {
    if (!InTable()) return nullptr;
    ImGui::TableHeadersRow();
    Py_RETURN_NONE;
}

PyObject* PyTableNextRow(PyObject*, PyObject*) {
    if (!InTable()) return nullptr;
    ImGui::TableNextRow();
    Py_RETURN_NONE;
}

PyObject* PyTableNextColumn(PyObject*, PyObject*) {
    if (!InDraw()) return nullptr;
    return Bool(ImGui::TableNextColumn());
}

/* table_get_sort_specs() -> None | (column_index, ascending)
 * The first sorted column when the sort changed since it was last cleared (and clears the flag);
 * None otherwise. Mirrors Hailstone's ui.TableGetSortSpecs / MacroQuest's ImGui.TableGetSortSpecs. */
PyObject* PyTableGetSortSpecs(PyObject*, PyObject*) {
    if (!InDraw()) return nullptr;
    ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs();
    if (!specs || !specs->SpecsDirty || specs->SpecsCount < 1) Py_RETURN_NONE;
    specs->SpecsDirty = false;
    return Py_BuildValue("(iO)", specs->Specs[0].ColumnIndex,
                         Bool(specs->Specs[0].SortDirection != ImGuiSortDirection_Descending));
}

/* table_sort_specs() -> None | (dirty, [{column, user_id, order, direction}, ...])  (leaves dirty as it is) */
PyObject* PyTableSortSpecs(PyObject*, PyObject*) {
    if (!InDraw()) return nullptr;
    ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs();
    if (!specs) Py_RETURN_NONE;
    PyObject* list = PyList_New(0);
    if (!list) return nullptr;
    for (int i = 0; i < specs->SpecsCount; ++i) {
        const ImGuiTableColumnSortSpecs& s = specs->Specs[i];
        PyObject* d = Py_BuildValue("{s:i,s:K,s:i,s:i}", "column", s.ColumnIndex, "user_id",
                                    static_cast<unsigned long long>(s.ColumnUserID), "order", s.SortOrder, "direction",
                                    s.SortDirection);
        if (!d || PyList_Append(list, d) != 0) {
            Py_XDECREF(d);
            Py_DECREF(list);
            return nullptr;
        }
        Py_DECREF(d);
    }
    PyObject* res = Py_BuildValue("(NN)", Bool(specs->SpecsDirty), list);
    return res;
}

PyObject* PyTableSetSortSpecsDirty(PyObject*, PyObject* args) {
    int dirty = 0;
    if (!PyArg_ParseTuple(args, "p", &dirty)) return nullptr;
    if (!InDraw()) return nullptr;
    if (ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs()) specs->SpecsDirty = dirty != 0;
    Py_RETURN_NONE;
}

/* ---- drawing and icons ---- */

/* draw_image(tex, x0, y0, x1, y1 [, u0, v0, u1, v1 [, r, g, b, a]])
 * tex is the integer a texture came back as (imgui.item_icon / imgui.spell_icon). */
PyObject* PyDrawImage(PyObject*, PyObject* args) {
    unsigned long long tex = 0;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0, u0 = 0, v0 = 0, u1 = 1, v1 = 1, r = 1, g = 1, b = 1, a = 1;
    if (!PyArg_ParseTuple(args, "Kffff|ffffffff", &tex, &x0, &y0, &x1, &y1, &u0, &v0, &u1, &v1, &r, &g, &b, &a))
        return nullptr;
    if (!InDraw()) return nullptr;
    if (std::find(g_draw_textures.begin(), g_draw_textures.end(), tex) == g_draw_textures.end()) {
        PyErr_SetString(PyExc_ValueError,
                        "draw_image: tex must come from item_icon() or spell_icon() in this same draw callback");
        return nullptr;
    }
    ImGui::GetWindowDrawList()->AddImage(ImTextureRef(static_cast<ImTextureID>(tex)), ImVec2(x0, y0), ImVec2(x1, y1),
                                         ImVec2(u0, v0), ImVec2(u1, v1),
                                         ImGui::GetColorU32(ImVec4(r, g, b, a)));
    Py_RETURN_NONE;
}

PyObject* IconImage(int32_t kind, PyObject* args) {
    int icon = 0;
    if (!PyArg_ParseTuple(args, "i", &icon)) return nullptr;
    if (!InDraw()) return nullptr;
    if (!host || !host->host || !host->ui_icon) Py_RETURN_NONE;
    HailstoneUiImage img{};
    img.size = sizeof(HailstoneUiImage);
    if (!host->ui_icon(host->host, kind, icon, &img)) Py_RETURN_NONE;
    const auto tex = static_cast<unsigned long long>(img.texture);
    if (std::find(g_draw_textures.begin(), g_draw_textures.end(), tex) == g_draw_textures.end())
        g_draw_textures.push_back(tex);
    return Py_BuildValue("(Kffff)", static_cast<unsigned long long>(img.texture), img.u0, img.v0, img.u1, img.v1);
}

/* item_icon(icon) -> None | (tex, u0, v0, u1, v1): an item's Icon as a cell of A_DragItem.
 * The texture is for this draw callback / frame only: ask again every frame. */
PyObject* PyItemIcon(PyObject*, PyObject* args) { return IconImage(HAILSTONE_UI_ICON_ITEM, args); }

/* spell_icon(icon) -> None | (tex, u0, v0, u1, v1): a spell's spell_icon (A_SpellIcons). */
PyObject* PySpellIcon(PyObject*, PyObject* args) { return IconImage(HAILSTONE_UI_ICON_SPELL, args); }

PyMethodDef kMethodDefs[] = {
    {"begin", PyBegin, METH_VARARGS, "begin(name, open_state=None) -> (still_open, visible)"},
    {"end", PyEnd, METH_NOARGS, "end(): close the window opened with begin()"},
    {"set_next_window_size", PySetNextWindowSize, METH_VARARGS, "set_next_window_size(w, h, cond=0)"},
    {"set_next_window_size_constraints", PySetNextWindowSizeConstraints, METH_VARARGS,
     "set_next_window_size_constraints(min_w, min_h, max_w, max_h)"},
    {"text", PyText, METH_VARARGS, "text(s)"},
    {"text_colored", PyTextColored, METH_VARARGS, "text_colored(r, g, b, a, s)"},
    {"text_disabled", PyTextDisabled, METH_VARARGS, "text_disabled(s)"},
    {"separator", PySeparator, METH_NOARGS, "separator()"},
    {"same_line", PySameLine, METH_VARARGS, "same_line(offset=0, spacing=-1)"},
    {"selectable", PySelectable, METH_VARARGS, "selectable(label, selected=False, flags=0, width=0, height=0) -> (selected, pressed)"},
    {"checkbox", PyCheckbox, METH_VARARGS, "checkbox(label, value) -> (value, changed)"},
    {"button", PyButton, METH_VARARGS, "button(label) -> bool"},
    {"is_item_hovered", PyIsItemHovered, METH_NOARGS, "is_item_hovered() -> bool"},
    {"begin_tooltip", PyBeginTooltip, METH_NOARGS, "begin_tooltip() -> bool"},
    {"end_tooltip", PyEndTooltip, METH_NOARGS, "end_tooltip()"},
    {"push_id", PyPushId, METH_VARARGS, "push_id(s)"},
    {"pop_id", PyPopId, METH_NOARGS, "pop_id()"},
    {"push_style_color", PyPushStyleColor, METH_VARARGS, "push_style_color(col, r, g, b, a)"},
    {"pop_style_color", PyPopStyleColor, METH_VARARGS, "pop_style_color(n=1)"},
    {"get_window_size", PyGetWindowSize, METH_NOARGS, "get_window_size() -> (w, h)"},
    {"get_cursor_screen_pos", PyGetCursorScreenPos, METH_NOARGS, "get_cursor_screen_pos() -> (x, y)"},
    {"get_cursor_pos_x", PyGetCursorPosX, METH_NOARGS, "get_cursor_pos_x() -> float"},
    {"set_cursor_pos_x", PySetCursorPosX, METH_VARARGS, "set_cursor_pos_x(x)"},
    {"get_content_region_avail", PyGetContentRegionAvail, METH_NOARGS, "get_content_region_avail() -> (w, h)"},
    {"get_frame_height", PyGetFrameHeight, METH_NOARGS, "get_frame_height() -> float"},
    {"calc_text_size", PyCalcTextSize, METH_VARARGS, "calc_text_size(s) -> (w, h)"},
    {"get_style_var", PyGetStyleVar, METH_VARARGS, "get_style_var(name) -> float | (x, y)"},
    {"columns", PyColumns, METH_VARARGS, "columns(n, id=None, border=False)"},
    {"next_column", PyNextColumn, METH_NOARGS, "next_column()"},
    {"combo", PyCombo, METH_VARARGS, "combo(label, current_index, items) -> new_index"},
    {"push_item_width", PyPushItemWidth, METH_VARARGS, "push_item_width(w)"},
    {"pop_item_width", PyPopItemWidth, METH_NOARGS, "pop_item_width()"},
    {"begin_table", PyBeginTable, METH_VARARGS, "begin_table(name, columns, flags=0) -> bool"},
    {"end_table", PyEndTable, METH_NOARGS, "end_table()"},
    {"table_setup_column", PyTableSetupColumn, METH_VARARGS, "table_setup_column(label, flags=0, width=0.0)"},
    {"table_setup_scroll_freeze", PyTableSetupScrollFreeze, METH_VARARGS, "table_setup_scroll_freeze(cols, rows)"},
    {"table_headers_row", PyTableHeadersRow, METH_NOARGS, "table_headers_row()"},
    {"table_next_row", PyTableNextRow, METH_NOARGS, "table_next_row()"},
    {"table_next_column", PyTableNextColumn, METH_NOARGS, "table_next_column() -> bool"},
    {"table_get_sort_specs", PyTableGetSortSpecs, METH_NOARGS,
     "table_get_sort_specs() -> None | (column_index, ascending); clears the changed flag"},
    {"table_sort_specs", PyTableSortSpecs, METH_NOARGS,
     "table_sort_specs() -> None | (dirty, [{column, user_id, order, direction}])"},
    {"table_set_sort_specs_dirty", PyTableSetSortSpecsDirty, METH_VARARGS, "table_set_sort_specs_dirty(dirty)"},
    {"draw_image", PyDrawImage, METH_VARARGS, "draw_image(tex, x0, y0, x1, y1 [, u0, v0, u1, v1 [, r, g, b, a]])"},
    {"item_icon", PyItemIcon, METH_VARARGS, "item_icon(icon) -> None | (tex, u0, v0, u1, v1)"},
    {"spell_icon", PySpellIcon, METH_VARARGS, "spell_icon(icon) -> None | (tex, u0, v0, u1, v1)"},
    {nullptr, nullptr, 0, nullptr},
};

PyObject* Namespace(const char* name, std::initializer_list<std::pair<const char*, long>> values) {
    PyObject* m = PyModule_New(name);
    if (!m) return nullptr;
    for (const auto& [k, v] : values) {
        if (PyModule_AddIntConstant(m, k, v) != 0) {
            Py_DECREF(m);
            return nullptr;
        }
    }
    return m;
}

PyModuleDef kModuleDef = {
    PyModuleDef_HEAD_INIT, "imgui", "Dear ImGui widgets for HSPython draw callbacks (mq.imgui.init).", -1, kMethodDefs,
};

/* ---- mq.imgui namespace: registering and removing draw callbacks ---- */

/* mq.imgui.init(name, fn): fn() runs every UI refresh while the script runs. */
PyObject* PyImguiInit(PyObject*, PyObject* args) {
    const char* name = nullptr;
    PyObject* fn = nullptr;
    if (!PyArg_ParseTuple(args, "sO", &name, &fn)) return nullptr;
    if (!*name) {
        PyErr_SetString(PyExc_ValueError, "mq.imgui.init: name is empty");
        return nullptr;
    }
    if (!PyCallable_Check(fn)) {
        PyErr_SetString(PyExc_TypeError, "mq.imgui.init: callback is not callable");
        return nullptr;
    }
    if (!CanRegisterCallbacks()) return nullptr;
    std::lock_guard<std::mutex> lk(g_win_mu);
    for (const auto& w : g_windows) {
        if (w.name == name) {
            if (w.owner == tl_script) {
                PyErr_Format(PyExc_ValueError, "mq.imgui.init: a window named '%s' is already registered", name);
            } else {
                PyErr_Format(PyExc_ValueError, "mq.imgui.init: another script has a window named '%s'", name);
            }
            return nullptr;
        }
    }
    Py_INCREF(fn);
    g_windows.push_back(Window{name, fn, tl_script});
    Py_RETURN_NONE;
}

PyObject* PyImguiDestroy(PyObject*, PyObject* args) {
    const char* name = nullptr;
    if (!PyArg_ParseTuple(args, "s", &name)) return nullptr;
    PyObject* dropped = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_win_mu);
        for (auto it = g_windows.begin(); it != g_windows.end(); ++it) {
            if (it->name == name && it->owner == tl_script) {
                dropped = it->fn;
                g_windows.erase(it);
                break;
            }
        }
    }
    Py_XDECREF(dropped);
    Py_RETURN_NONE;
}

PyObject* PyImguiExists(PyObject*, PyObject* args) {
    const char* name = nullptr;
    if (!PyArg_ParseTuple(args, "s", &name)) return nullptr;
    std::lock_guard<std::mutex> lk(g_win_mu);
    for (const auto& w : g_windows)
        if (w.name == name && w.owner == tl_script) Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}

PyMethodDef kImguiNsDefs[] = {
    {"init", PyImguiInit, METH_VARARGS, "init(name, fn): draw fn() every UI refresh while the script runs"},
    {"destroy", PyImguiDestroy, METH_VARARGS, "destroy(name): stop drawing this script's window"},
    {"exists", PyImguiExists, METH_VARARGS, "exists(name) -> bool"},
    {nullptr, nullptr, 0, nullptr},
};

PyModuleDef kImguiNsDef = {
    PyModuleDef_HEAD_INIT, "mq.imgui", "A Python script's Dear ImGui windows (mq.imgui).", -1, kImguiNsDefs,
};

} // namespace

/* A script that ended keeps no window: drop its callbacks (the caller holds the GIL). */
void ImguiScriptEnd(Script* s) {
    std::vector<PyObject*> dropped;
    {
        std::lock_guard<std::mutex> lk(g_win_mu);
        for (auto it = g_windows.begin(); it != g_windows.end();) {
            if (it->owner == s) {
                dropped.push_back(it->fn);
                it = g_windows.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (PyObject* fn : dropped) Py_XDECREF(fn);
}

void ImguiShutdown() {
    {
        std::lock_guard<std::mutex> lk(g_win_mu);
        if (g_windows.empty()) return;
    }
    if (!Py_IsInitialized()) {
        std::lock_guard<std::mutex> lk(g_win_mu);
        g_windows.clear();
        return;
    }
    PyGILState_STATE gil = PyGILState_Ensure();
    std::vector<PyObject*> dropped;
    {
        std::lock_guard<std::mutex> lk(g_win_mu);
        for (auto& w : g_windows) dropped.push_back(w.fn);
        g_windows.clear();
    }
    /* Dropping callback closures can run script finalisers, which must
     * stay under the fail-closed audit hook even during plugin shutdown. */
    for (PyObject* fn : dropped) Py_XDECREF(fn);
    PyGILState_Release(gil);
}

void LogDrawError(const char* name) {
    // Caller keeps tl_script set to the failing callback's owner, so formatting the
    // exception (custom __str__) and releasing it stay under the script's sandbox.
    PyObject *type = nullptr, *value = nullptr, *tb = nullptr;
    PyErr_Fetch(&type, &value, &tb);
    PyErr_NormalizeException(&type, &value, &tb);
    char header[512];
    std::snprintf(header, sizeof(header), "HSPython: error in imgui window '%s' (callback removed):", name);
    std::fprintf(stderr, "%s\n", header);
    if (host && host->host && host->log) host->log(host->host, 3, header);
    const std::string text = FormatException(type, value, tb);
    std::fprintf(stderr, "%s\n", text.c_str());
    size_t start = 0;
    for (int lines = 0; host && host->host && host->log && start < text.size() && lines < 80; ++lines) {
        const size_t end = std::min(text.find('\n', start), text.size());
        const std::string line = "HSPython:   " + text.substr(start, end - start);
        host->log(host->host, 3, line.c_str());
        start = end + 1;
    }
    Py_XDECREF(type);
    Py_XDECREF(value);
    Py_XDECREF(tb);
}

} // namespace pyhost

PyObject* CreateImguiModule() {
    PyObject* m = PyModule_Create(&pyhost::kModuleDef);
    if (!m) return nullptr;
    using namespace pyhost;
    if (PyModule_AddObject(m, "Col", Namespace("imgui.Col", {
        {"Text", ImGuiCol_Text}, {"TextDisabled", ImGuiCol_TextDisabled}, {"Header", ImGuiCol_Header},
        {"HeaderHovered", ImGuiCol_HeaderHovered}, {"HeaderActive", ImGuiCol_HeaderActive},
        {"TextSelectedBg", ImGuiCol_TextSelectedBg}, {"Border", ImGuiCol_Border},
        {"TableHeaderBg", ImGuiCol_TableHeaderBg}, {"TableRowBg", ImGuiCol_TableRowBg},
        {"TableRowBgAlt", ImGuiCol_TableRowBgAlt}, {"WindowBg", ImGuiCol_WindowBg},
        {"Button", ImGuiCol_Button}})) != 0)
        { Py_DECREF(m); return nullptr; }
    if (PyModule_AddObject(m, "Cond", Namespace("imgui.Cond", {
        {"Always", ImGuiCond_Always}, {"Once", ImGuiCond_Once}, {"FirstUseEver", ImGuiCond_FirstUseEver},
        {"Appearing", ImGuiCond_Appearing}})) != 0)
        { Py_DECREF(m); return nullptr; }
    if (PyModule_AddObject(m, "TableFlags", Namespace("imgui.TableFlags", {
        {"None", 0}, {"Resizable", ImGuiTableFlags_Resizable}, {"Borders", ImGuiTableFlags_Borders},
        {"BordersInnerH", ImGuiTableFlags_BordersInnerH}, {"BordersOuterH", ImGuiTableFlags_BordersOuterH},
        {"BordersInnerV", ImGuiTableFlags_BordersInnerV}, {"BordersOuterV", ImGuiTableFlags_BordersOuterV},
        {"RowBg", ImGuiTableFlags_RowBg}, {"ScrollY", ImGuiTableFlags_ScrollY},
        {"ScrollX", ImGuiTableFlags_ScrollX}, {"Sortable", ImGuiTableFlags_Sortable},
        {"Hideable", ImGuiTableFlags_Hideable}, {"Reorderable", ImGuiTableFlags_Reorderable},
        {"SizingFixedFit", ImGuiTableFlags_SizingFixedFit}, {"SizingStretchProp", ImGuiTableFlags_SizingStretchProp}})) != 0)
        { Py_DECREF(m); return nullptr; }
    if (PyModule_AddObject(m, "TableColumnFlags", Namespace("imgui.TableColumnFlags", {
        {"None", 0}, {"WidthStretch", ImGuiTableColumnFlags_WidthStretch},
        {"WidthFixed", ImGuiTableColumnFlags_WidthFixed}, {"DefaultSort", ImGuiTableColumnFlags_DefaultSort},
        {"DefaultSortDescending", ImGuiTableColumnFlags_DefaultSort | ImGuiTableColumnFlags_PreferSortDescending},
        {"NoSort", ImGuiTableColumnFlags_NoSort}, {"PreferSortAscending", ImGuiTableColumnFlags_PreferSortAscending},
        {"PreferSortDescending", ImGuiTableColumnFlags_PreferSortDescending},
        {"NoHide", ImGuiTableColumnFlags_NoHide}, {"NoResize", ImGuiTableColumnFlags_NoResize}})) != 0)
        { Py_DECREF(m); return nullptr; }
    if (PyModule_AddObject(m, "SortDirection", Namespace("imgui.SortDirection", {
        {"None", ImGuiSortDirection_None}, {"Ascending", ImGuiSortDirection_Ascending},
        {"Descending", ImGuiSortDirection_Descending}})) != 0)
        { Py_DECREF(m); return nullptr; }
    if (PyModule_AddObject(m, "SelectableFlags", Namespace("imgui.SelectableFlags", {
        {"None", 0}, {"NoAutoClosePopups", ImGuiSelectableFlags_NoAutoClosePopups},
        {"SpanAllColumns", ImGuiSelectableFlags_SpanAllColumns},
        {"AllowDoubleClick", ImGuiSelectableFlags_AllowDoubleClick},
        {"AllowOverlap", ImGuiSelectableFlags_AllowOverlap}, {"Disabled", ImGuiSelectableFlags_Disabled}})) != 0)
        { Py_DECREF(m); return nullptr; }
    return m;
}

PyObject* CreateMqImguiNamespace() { return PyModule_Create(&pyhost::kImguiNsDef); }

extern "C" HAILSTONE_EXPORT void OnUpdateImGui(void) {
    using namespace pyhost;
    const PluginHostApi* h = host;
    if (!h || !h->host || !h->imgui_context) return;
    {
        std::lock_guard<std::mutex> lk(g_win_mu);
        if (g_windows.empty()) return;
    }
    if (!Py_IsInitialized()) return;
    void* ctx = h->imgui_context(h->host);
    if (!ctx) return;

    PyGILState_STATE gil = PyGILState_Ensure();
    /* Callbacks, their return values, exception formatting and dropped callback objects
     * all run script code and are attributed to the owning script below. */
    struct Entry {
        std::string name;
        PyObject* fn;
        Script* owner;
    };
    std::vector<Entry> entries;
    {
        std::lock_guard<std::mutex> lk(g_win_mu);
        for (const auto& w : g_windows) {
            Py_INCREF(w.fn);
            entries.push_back(Entry{w.name, w.fn, w.owner});
        }
    }
    ImGui::SetCurrentContext(static_cast<ImGuiContext*>(ctx));
    tl_in_draw = true;
    tl_on_client = true; /* until the callbacks are dropped below: a finaliser may call mq too */
    for (const Entry& e : entries) {
        Script* prev_script = tl_script;
        bool prev_owned = tl_thread_owned;
        tl_script = e.owner;
        tl_thread_owned = false;
        g_draw_textures.clear();
        PyObject* r = PyObject_CallNoArgs(e.fn);
        if (!r) {
            LogDrawError(e.name.c_str());
            /* Drop the failing callback so the error is not logged every refresh. */
            PyObject* dropped = nullptr;
            {
                std::lock_guard<std::mutex> lk(g_win_mu);
                for (auto it = g_windows.begin(); it != g_windows.end(); ++it) {
                    if (it->name == e.name && it->owner == e.owner) {
                        dropped = it->fn;
                        g_windows.erase(it);
                        break;
                    }
                }
            }
            Py_XDECREF(dropped);
        } else {
            Py_DECREF(r);
        }
        tl_script = prev_script;
        tl_thread_owned = prev_owned;
    }
    tl_in_draw = false;
    for (const Entry& e : entries) {
        Script* prev_script = tl_script;
        bool prev_owned = tl_thread_owned;
        tl_script = e.owner;
        tl_thread_owned = false;
        Py_DECREF(e.fn);
        tl_script = prev_script;
        tl_thread_owned = prev_owned;
    }
    tl_on_client = false;
    PyGILState_Release(gil);
}
