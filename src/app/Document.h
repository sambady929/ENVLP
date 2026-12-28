#pragma once
#include "core/Netlist.h"
#include "core/Solver.h"

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace envlp {

using Pt = std::pair<double, double>;

// Where a component sits on the schematic canvas (degrees, multiples of 90).
struct Placement {
    double x = 0, y = 0;
    int rot = 0;
    bool flip_h = false;
    bool flip_v = false;
};

// Where a wire endpoint attaches. In the reference model (analog-canvas) a
// route endpoint is a *binding*, not a coordinate: `{instanceId, pinName}`
// or a junction. We mirror that here for the two endpoints of a wire:
//   - Free: a fixed coordinate (a bend, a T-junction, a dangling end).
//   - Pin:  bound to a component pin; resolves to the pin's *current* world
//           position, so moving/rotating the component carries the wire
//           automatically -- no hunting for vertices that happen to coincide
//           with the old pin position.
// Intermediate polyline vertices are always free bends.
struct WireEnd {
    enum class Kind { Free, Pin } kind = Kind::Free;
    std::string ref;  // component ref when kind == Pin
    int pin = -1;     // pin index when kind == Pin
};

// A polyline of wire segments. Consecutive points are electrically one net;
// separate wires that touch (within tolerance) are also one net. The first
// and last points are the endpoints described by `a` / `b`; the points in
// between are free bends.
struct Wire {
    // Stable document identity for the text format. It is not used by the
    // electrical solver; it lets labels/tools refer to a wire without relying
    // on its position in the array.
    std::string id;
    std::vector<Pt> pts;
    WireEnd a, b;
    // Authored interior vertices (analog-canvas "waypoints"). These are the
    // only bends the user pinned; the geometry between the endpoints is
    // re-derived from them on every move, so a stretching route never
    // accumulates stale elbows. Empty => a plain end-to-end route.
    std::vector<Pt> waypoints;
    // A waypoint that is also a component pin. Joining two wires at a pin
    // makes one physical wire with the pin in the middle; this binding keeps
    // that middle point attached when the component moves. `waypoint` is an
    // index into `waypoints`.
    struct PinPoint {
        int waypoint = -1;
        WireEnd end;
    };
    std::vector<PinPoint> pin_points;
};

// A user-assigned net name placed near a net. `anchor` is the point that
// actually attaches to the net (a point on a wire / a pin); `pt` is where the
// text is drawn. Moving or rotating the label changes only `pt`, so the label
// stays attached to the same net.
struct NetLabel {
    Pt anchor{0, 0};  // attachment point on the net
    Pt pt{0, 0};      // text position (defaults to the anchor)
    std::string name;
    int font_size = 9; // points; matches the component ref/value text size
    int rot = 0;       // text rotation, degrees (multiples of 90)
    // Binding to a wire: when the wire is dragged or re-routed, the anchor is
    // re-resolved from the wire so the label stays on it. `bind_wire` is a wire
    // index (-1 = the anchor is not wire-bound, e.g. it sits on a pin), and
    // `bind_frac` is the arc-length fraction along the wire's polyline.
    int bind_wire = -1;
    double bind_frac = 0.0;
};

// Resolved net identity for the interactive helpers: the union-find root of
// each pin / wire / label, plus the resolved name of each root.
struct NetMap {
    std::vector<int> pin_root;   // one per pin, in circuit/comp-pin order
    std::vector<int> pin_comp;   // component index of each pin
    std::vector<int> pin_index;  // pin index within the component
    std::vector<int> wire_root;  // one per wire
    std::map<int, std::string> name; // root -> resolved net name
    int root_of_pin(int comp, int pin) const;
};

// The schematic: circuit data + graphical data + analysis request.
// The .envlp XML format keeps the electrical netlist and the visual schematic
// in separate sections. Explicit pin net names are authoritative; legacy .scx
// files derive them from wire geometry at analyze time.
class Document {
public:
    syms::Circuit circuit;
    std::map<std::string, Placement> placements; // ref -> placement
    std::vector<Wire> wires;
    std::vector<NetLabel> labels;
    syms::AnalysisRequest req;
    // Process values for the large-signal DC model (Vth, Is), set from the
    // toolbar's DC settings dialog.
    syms::TechParams tech;
    std::string path;  // "" = never saved
    bool dirty = false;

    // Analysis cards are owned by the UI; the document stores their canonical
    // line form so a round-trip preserves the configured analysis steps. The
    // XML writer expands these into structured <analysis> elements.
    std::string analysis_cards;

    // Notes from the most recent import (LTspice .asc): parts or directives
    // that could not be carried over, so nothing is silently dropped. Empty
    // for formats that import cleanly.
    std::string import_notes;

    // Diagnostic from the most recent resolved(): set when a wire binds two
    // pins whose DECLARED nets differ (a contradiction in the sheet). The
    // document still resolves -- explicit pin nets stay authoritative, per
    // the contract above -- and this only reports the conflict so callers
    // can surface it instead of the solver quietly splitting the net. Empty
    // when there is no conflict. Mutable because resolved() is const.
    mutable std::string resolve_warning;
    mutable bool resolve_warning_found = false;

    // Adds the component and gives it a free reference/placement.
    std::string add(const syms::Component& c, double x, double y);
    void remove(const std::string& ref);
    // Rename a component while keeping its fixed kind prefix (R, C, U, ...).
    // Wires, mirror links, coupling links and the analysis input follow it.
    bool rename_component(const std::string& old_ref,
                          const std::string& new_ref, std::string& err);
    // Remove a wire (by index). Any net label that was attached only to this
    // wire is removed with it, so a deleted wire never leaves an orphan label
    // floating in space.
    void remove_wire(int wire_index);
    // Two wires that meet end to end are one wire, not two that happen to
    // touch: the polylines are stitched together (the shared point appears
    // once) and the outer ends keep their bindings. This is what makes a wire
    // drawn from the end of another continue it, as in Cadence Virtuoso.
    bool join_wires(int i, int j);
    // Merge two collinear straight segments whose intervals overlap or touch
    // (a partial overlap, or a collinear end-to-end join). This is what makes
    // two straight wires that lie on the same line one physical segment even
    // when neither endpoint of one meets an endpoint of the other.
    bool merge_collinear(int i, int j);
    // A 90-degree wire whose first or last segment lies on a straight wire:
    // absorb the overlapping collinear part into the straight wire and trim it
    // off the corner wire. If the corner is the straight wire's endpoint, the
    // subsequent endpoint join makes one polyline; if it is in the middle, the
    // trimmed branch stays a branch (a T-junction).
    bool trim_corner_overlap(int i, int j);
    // Rebuild every wire from its atomic segments: collinear overlapping or
    // touching pieces become one segment, T/cross points split the graph, and
    // maximal paths are turned back into wire polylines. This is the
    // document-wide "merge every collinear overlap" pass.
    bool normalize_wire_geometry();
    // Replace wires i/j with the merged `Wire`, fix label bindings and return
    // the merged wire's new index.
    int finish_join(int i, int j, Wire merged);
    // Join a wire to any other wire it meets end to end (at either end).
    // Returns the index of the wire that survived: the merged one, which may
    // have moved when the wire it was joined with was removed.
    int join_with_neighbours(int wire_index);

    // Drop every net label whose anchor no longer lies on a wire or pin.
    void prune_orphan_labels();

    // --- wire endpoint bindings -------------------------------------------
    // Resolve a wire end to its current coordinate: a Pin end follows the
    // pin's world position (so moving the component carries the wire); a
    // Free end is the stored coordinate.
    Pt wire_end_pt(const Wire& w, bool start) const;
    // Bind each end of `w` to a component pin if it currently coincides with
    // one. Call this after any wire edit (draw, split, merge, drag).
    void bind_wire_ends(Wire& w) const;
    // Give each pin-bound end a short orthogonal lead along the pin's
    // outward axis, so a wire leaves a pin the way the pin points
    // (analog-canvas's "escape: outward") instead of sprouting sideways or
    // running back across the body.
    void escape_pin_ends(Wire& w);
    // Re-resolve every wire's pin-bound endpoints to the pins' current
    // positions and re-route the wire orthogonally. This is what makes a
    // component move/rotate carry its wires without hunting for the old pin
    // vertices: the binding does the work.
    void sync_wire_endpoints();
    // Re-anchor interior pin bindings after `w.waypoints` has been rewritten:
    // `old_waypoints` is the previous list, and each binding follows the
    // nearest new waypoint (or is dropped if the route no longer passes
    // through the pin).
    void remap_pin_points(Wire& w, const std::vector<Pt>& old_waypoints);

    // Returns the circuit with every pin's node name filled in from the
    // wire topology. Fills `err` (instead of throwing) on structural
    // problems; returns an empty circuit in that case.
    syms::Circuit resolved(std::string& err) const;

    // Union-find net topology at a point in time: which pins/wires share a net
    // and what each net is called. Used by the interactive helpers below and by
    // resolved() itself, so hit-testing and analysis always agree.
    NetMap net_map() const;

    // Resolved net name of a wire / a component pin (auto "n1"/"0"/"VDD" or a
    // user label). Empty string if the index is invalid.
    std::string net_name_of_wire(int wire_index) const;
    std::string net_name_of_pin(const std::string& ref, int pin) const;
    // Anchor point on the net nearest `near` (for attaching a label).
    Pt net_anchor_near(const std::string& ref, int pin, Pt near) const;
    Pt net_anchor_near_wire(int wire_index, Pt near) const;

    // Suggested *display* point for a net label whose anchor lies on
    // `wire_index`. The text is drawn centred on this point, so it is offset
    // to whichever side of the wire keeps it readable: to the right of a
    // vertical wire, above a horizontal one. `name_len` sizes the offset so
    // the text clears the wire; pass the label's character count.
    Pt label_display_pt(int wire_index, Pt anchor, int name_len) const;

    // Wire-bound labels: the anchor is stored as a fraction along a wire's
    // polyline so it follows the wire through drags and re-routes.
    Pt wire_pt_at(int wi, double f) const;
    double wire_frac_of(int wi, Pt q) const;
    void sync_label_anchors();

    // Find or create a label attached to the net a wire belongs to; the text
    // is drawn at `at` (defaults to the anchor). Returns the label index.
    int ensure_label_on_wire(int wire_index, Pt at);
    // True if the label still sits on the net it names.
    bool label_attached(int label_index, const NetMap& nm) const;

    bool save(const std::string& p, std::string& err);
    bool load(const std::string& p, std::string& err);

    // New canonical format: ENVLP XML (.envlp). deserialize() also accepts
    // legacy line-based .scx files.
    std::string serialize() const;
    bool deserialize(const std::string& data, std::string& err);
    // Legacy line format, retained for reading old .scx files and conversion tools.
    std::string serialize_legacy() const;
    bool deserialize_legacy(const std::string& data, std::string& err);

    // Undo / redo: whole-document snapshots of the serialized form, so every
    // kind of edit (components, wires, labels, placements) is covered.
    // Call push_undo() *before* mutating.
    void push_undo();
    bool undo();
    bool redo();
    bool can_undo() const { return !undo_.empty(); }
    bool can_redo() const { return !redo_.empty(); }
    int undo_depth() const { return int(undo_.size()); }
    int redo_depth() const { return int(redo_.size()); }

private:
    std::vector<std::string> undo_, redo_;
};

} // namespace envlp
