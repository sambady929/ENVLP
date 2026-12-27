#pragma once
#include "Document.h"
#include "core/Netlist.h"

#include <wx/wx.h>

#include <functional>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace envlp {

// Tools available on the canvas (mirrors the palette).
enum class Tool { Select, Wire, Delete, Place, Label };

// What the selection currently points at. A selection can span several
// components (box select / shift-click).
struct Selection {
    enum Type { None, Component, Wire, WireSegment, Label } type = None;
    std::string ref; // Component ref (primary)
    int wire = -1;   // Wire index
    int seg = -1;    // segment within a wire (WireSegment)
    int label = -1;  // Label index
};

class SchematicCanvas : public wxWindow {
public:
    SchematicCanvas(wxWindow* parent, Document* doc);

    void set_tool(Tool t, syms::Kind k = syms::Kind::R);
    Tool tool() const { return tool_; }
    syms::Kind place_kind() const { return place_kind_; }
    bool placing() const { return placing_; }
    bool wiring() const { return wiring_; }

    // Enter placement mode for a specific kind (keyboard shortcuts / menu).
    void begin_place(syms::Kind k, int rot = 0);

    // Selection. The canonical string form keeps the older sentinels
    // ("", ref, "#wireN", "#wireN:segM", "#labelN") so the rest of the UI
    // keeps working; structured access is via selection_info().
    const std::string& selection() const { return sel_; }
    void set_selection(const std::string& s);
    Selection selection_info() const;
    const std::set<std::string>& selected() const { return sel_set_; }

    // Notify the outside world that the document changed (dirty flag set
    // by the caller's edit path) or selection changed.
    std::function<void()> on_document_changed;
    std::function<void(const std::string&)> on_selection_changed;
    std::function<void(const std::string&)> on_status; // hover hint
    std::function<void()> on_push_undo; // called before any mutating op
    // Fires whenever the view (zoom / pan origin) changes; the frame mirrors
    // it into the second status-bar field so the current "zoom=.. view=.." is
    // always on screen. Doubles as a debugging hook.
    std::function<void(double, double, double)> on_view_changed;
    double view_x() const { return view_x_; }
    double view_y() const { return view_y_; }
    void report_view(); // emit on_view_changed with the current view
    // A wire was selected; the panel may want to offer a net name.
    std::function<void(int, std::string)> on_wire_selected;

    // Transform the pending ghost (Place) or the selected component.
    void rotate_ghost(int delta);        // Space = +90
    void flip_ghost(bool horizontal);    // Shift+Space / Ctrl+Space
    void toggle_wire_orient();           // swap H-first <-> V-first routing

    void rotate_selection();
    void flip_selection_h();
    void flip_selection_v();
    void delete_selection();  // Delete
    void copy_selection();    // Ctrl+C
    void paste_clipboard();   // Ctrl+V (paste at the cursor)
    void cancel_current();    // Escape
    bool handle_key(wxKeyEvent& e);

    // Wiring control (used by keys from the frame): leave the mode, dropping
    // only the uncommitted rubber-band segment (Enter/Esc).
    void wire_finish();
    // Drop the in-progress wire without committing or joining it. Used when
    // the document is rewound under the canvas (undo/redo), where the old wire
    // index no longer names the same path.
    void reset_wiring();

    // Net-label placement: begin placing the given label names (space
    // separated). Each click drops one label on the clicked net, in order.
    void begin_label(const std::string& names);
    bool labeling() const { return tool_ == Tool::Label; }

    // Zoom / view. `zoom_to_fit` frames every component; `clamp_view`
    // scrolls back if the sheet has been panned entirely out of view.
    void zoom_to_fit();
    void clamp_view();
    double zoom() const { return zoom_; }
    void set_show_grid(bool on) { show_grid_ = on; Refresh(false); }

    // Name the net a wire belongs to (creates a label anchored on it).
    void set_wire_net_name(int wire_index, const std::string& name);
    void set_label_font_size(int label_index, int size);

    // Invalidate the cached net map; called by the frame when the document is
    // edited outside the canvas (props-panel delete button, undo/redo via the
    // frame, file open/new). The canvas's own edits invalidate via
    // notify_doc().
    void invalidate_nets() { net_cache_valid_ = false; }

private:
    Document* doc_;
    Tool tool_ = Tool::Select;
    bool placing_ = false; // a ghost is following the cursor
    syms::Kind place_kind_ = syms::Kind::R;
    int place_rot_ = 0;
    bool place_flip_h_ = false, place_flip_v_ = false;
    std::string sel_;
    std::set<std::string> sel_set_; // multi-component selection

    // In-app clipboard for Ctrl+C / Ctrl+V. Holds whole components plus the
    // wires that connect them, so pasting a diff pair or a mirror keeps its
    // internal wiring.
    struct ClipComp {
        syms::Component comp;
        Placement place;
    };
    struct ClipWire {
        std::vector<Pt> pts;
        WireEnd a, b;
    };
    std::vector<ClipComp> clip_comps_;
    std::vector<ClipWire> clip_wires_;

    // interaction state
    bool dragging_ = false;
    std::vector<std::pair<std::string, Pt>> drag_start_; // ref -> original origin
    Pt drag_anchor_{0, 0}; // doc point where the drag began
    // Wire/segment drag: the indices of every wire being dragged, plus the
    // original vertex positions, so we can compute the drag delta in doc
    // units and translate "tributary" geometry (other wires sharing a vertex,
    // labels anchored on a moved vertex) accordingly.
    int drag_wire_ = -1;
    std::vector<Pt> drag_wire_pts_backup_;
    // Vertex drag (Virtuoso-style corner grab): the index of the grabbed
    // vertex within drag_wire_'s backup. The bend moves in 2D while its
    // neighbours stretch; a pin-bound vertex is never grabbed (the pin stays
    // where it is).
    int drag_wire_vertex_ = -1;
    // Group drag: wires that travel with the selected components (marquee +
    // drag moves the whole selected chunk, wires included -- the web editor's
    // move_wire(move_pins) semantics). `backup` is the wire's geometry when
    // the drag began; the drag re-places it absolutely every motion event.
    struct DragGroupWire {
        int idx = -1;
        std::vector<Pt> backup;
    };
    std::vector<DragGroupWire> drag_group_;
    // Carry list: geometry of OTHER wires / labels that coincided with a
    // vertex moved by the current drag. Every motion event re-places them at
    // old + delta (absolute), so tributaries track the drag for its whole
    // length -- the old map-based carry only matched on the first event and
    // then froze while the dragged wire kept moving.
    struct DragCarry {
        enum Kind { WireVert, LabelPt } kind = WireVert;
        int index = -1;   // wire or label index
        int vertex = -1;  // vertex index within the wire (WireVert only)
        Pt old{0, 0};     // original vertex / anchor position
        Pt old_pt{0, 0};  // original text position (LabelPt only)
    };
    std::vector<DragCarry> drag_carry_;
    // One undo snapshot per drag gesture, pushed lazily on the first real
    // change -- a click that never moves anything must not push an empty
    // step, and a long drag must not push one per mouse event.
    bool drag_undo_pushed_ = false;
    bool drag_changed_ = false; // the current drag actually moved something
    int drag_label_ = -1;
    Pt drag_label_pt_backup_;
    Pt drag_label_anchor_backup_;
    bool box_selecting_ = false;
    Pt box_a_{0, 0}, box_b_{0, 0};
    // Wiring (Cadence-style): `wiring_` is the mode, `wire_pts_` holds the
    // committed vertices of the wire being drawn (kept in sync with the doc
    // wire at `wire_idx_`). The "current segment" is the rubber band from
    // wire_pts_.back() to the snapped cursor; it is committed on each click
    // or on Enter, and dropped by Esc.
    bool wiring_ = false;
    std::vector<Pt> wire_pts_;
    int wire_idx_ = -1; // index of the in-progress wire in doc_->wires, or -1
    bool wire_h_first_ = true; // routing preference
    bool show_grid_ = true;    // dot lattice on/off (View toggle)
    std::vector<std::string> label_queue_; // pending net names to place
    wxPoint mouse_;
    bool has_mouse_ = false; // mouse_ has seen at least one event
    std::string hover_;
    std::string hover_net_; // resolved net name at the cursor, "" if none
    Pt hover_world_{-1e18, -1e18}; // world point of the hovered conductor;
                                   // used to anchor the tooltip so it tracks
                                   // the document, not the cursor -- which is
                                   // what makes pan/zoom carry it naturally
                                   // instead of leaving a stale box floating
                                   // in screen space.

    // Cached union-find net map, rebuilt lazily and invalidated on edits.
    // The hover tooltip needs the resolved net name on *every* mouse move, and
    // Document::net_map() is O(n^2) -- far too slow to call in on_motion.
    NetMap net_cache_;
    bool net_cache_valid_ = false;
    const NetMap& nets();
    std::string net_name_wire_cached(int wi);
    std::string net_name_pin_cached(const std::string& ref, int pin);

    // view: an origin + zoom, giving effectively infinite panning
    double zoom_ = 1.0;
    // Cached whole-viewport grid bitmap, keyed by (size, origin); rebuilt only
    // when the view changes so edits pay nothing for the grid.
    wxBitmap grid_cache_;
    std::tuple<int, int, int, int, int> grid_cache_key_{0, 0, 0, 0, 0};
    double view_x_ = -60.0, view_y_ = -60.0; // document coord at client (0,0)
    bool panning_ = false;
    wxPoint pan_last_;
    int pan_total_ = 0;

    // geometry helpers
    Pt to_doc(const wxPoint& p) const;
    Pt to_view(Pt p) const; // document -> client (for hit testing)
    wxPoint to_screen(Pt p) const; // document -> integer screen (for labels)
    // Electrical hit tolerance in document units. Constant on screen at the
    // reference's 6 DIP, scaled by the display DPI so it stays a 6-DIP target
    // (raw 6 physical px would be only 3 DIP at 200%).
    double snap_r() const { return double(FromDIP(6)) / zoom_; }
    // Pin hit radius: larger than the grid snap so clicking a terminal tip
    // reliably lands on its pin (a MOSFET's leads end well clear of the body,
    // but the tip is a small target).
    double pin_r() const { return double(FromDIP(10)) / zoom_; }
    std::string hit_component(Pt p) const;
    int hit_pin(const std::string& ref, Pt p) const; // -1 if none
    int hit_any_pin(Pt p, std::string& ref) const;
    bool hit_wire(Pt p, int& idx) const;                 // whole wire
    bool hit_wire_segment(Pt p, int& idx, int& seg) const;
    bool hit_label(Pt p, int& idx) const;
    Pt snap(Pt p) const;

    // content bounds (components / wires / labels) in document units
    bool content_bounds(double& x0, double& y0, double& x1, double& y1) const;
    void set_zoom(double z, wxPoint anchor);

    // Document points where three or more wire segments meet (or a wire
    // endpoint lands mid-segment on another wire) -- drawn as solder dots.
    std::vector<Pt> junction_pts() const;

    // Move `ref` to a new origin, carrying any wire endpoints that were
    // attached to its pins along with it. The re-route (sync_wire_endpoints)
    // is done by the caller, once per motion event, after every component of
    // a group drag has moved.
    void move_component(const std::string& ref, double nx, double ny);
    void collapse_collinear(std::vector<Pt>& pts);

    // --- drag helpers (Virtuoso-style wire editing) ------------------------
    // A grabbable wire vertex: any vertex not held by a binding (not a
    // pin-bound end, not an interior pin point). Returns the wire index and
    // the vertex index; pin-bound vertices are skipped so the grab never
    // fights a binding.
    bool hit_wire_vertex(Pt p, int& wi, int& k) const;
    // Where the wire tool's next vertex lands: a pin under the cursor wins,
    // else a point on a nearby wire (magnetic snap, so wiring into the
    // middle of another wire T-connects exactly where the user clicked),
    // else the grid point.
    Pt wiring_cursor_target(Pt p) const;
    // Start a component+wire group drag from the current selection: the
    // selected components move, the selected wires translate with them
    // (pin-bound ends stay on their pins), and geometry of other wires /
    // labels that shares a moved vertex is recorded for the carry.
    void begin_group_drag(const Pt& at);
    // Record the other wires' vertices / label anchors that coincide with
    // `olds` (the positions a drag is about to move), excluding the wires in
    // `exclude`.
    void build_drag_carry(const std::set<int>& exclude,
                          const std::vector<Pt>& olds);
    // Re-place every carried vertex / label at old + (dx, dy), absolutely.
    void apply_drag_carry(double dx, double dy);
    // Push the single undo snapshot of the current drag gesture, at most once.
    void push_drag_undo();
    // True if `wi` is part of the current selection (any "#wireN[:seg]" form).
    bool wire_in_selection(int wi) const;

    void notify_doc();
    void notify_sel();

    void on_paint(wxPaintEvent& e);
    void on_left_down(wxMouseEvent& e);
    void on_left_up(wxMouseEvent& e);
    void on_left_dclick(wxMouseEvent& e);
    void on_motion(wxMouseEvent& e);
    void on_right_down(wxMouseEvent& e);
    void on_right_up(wxMouseEvent& e);
    void on_mousewheel(wxMouseEvent& e);
    void on_leave(wxMouseEvent& e);
    void on_capture_changed(wxMouseCaptureChangedEvent& e);
    void on_size(wxSizeEvent& e);

    wxDECLARE_EVENT_TABLE();
};

} // namespace envlp
