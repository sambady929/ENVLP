#include "Document.h"
#include "SymbolGeom.h"
#include "core/Eng.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>
#include <unordered_map>

namespace envlp {

// ---------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------
namespace {

constexpr double kJoinTol = 9.0; // px: pin/wire endpoints within this touch

// A newly placed or loaded main passive must have a useful, visible value.
// Empty values used to fall back silently to a unity estimate (and no text on
// the drawing), which made an RC/RL circuit look like it had no real parts.
void apply_passive_default(syms::Component& c) {
    if (!c.value_text.empty()) return;
    switch (c.kind) {
        case syms::Kind::R: c.value_text = "1k"; break;
        case syms::Kind::C: c.value_text = "1u"; break;
        case syms::Kind::L: c.value_text = "1n"; break;
        default: break;
    }
}

// Defined below (net resolution); used by remove_wire above.
bool point_on_seg(Pt p, Pt a, Pt b, double tol);

// Union-find over quantized points.
struct UnionFind {
    std::vector<int> p;
    explicit UnionFind(int n) : p(n) {
        for (int i = 0; i < n; ++i) p[i] = i;
    }
    int find(int a) {
        while (p[a] != a) a = p[a] = p[p[a]];
        return a;
    }
    void join(int a, int b) {
        a = find(a);
        b = find(b);
        if (a != b) p[a] = b;
    }
};

std::string quote(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') o += '\\';
        o += c;
    }
    o += '"';
    return o;
}

// Reads the next whitespace-delimited token; supports "quoted" strings.
bool next_token(const std::string& s, size_t& i, std::string& out) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' ||
                            s[i] == '\n'))
        ++i;
    if (i >= s.size()) return false;
    out.clear();
    if (s[i] == '"') {
        ++i;
        while (i < s.size() && s[i] != '"') {
            if (s[i] == '\\' && i + 1 < s.size()) ++i;
            out += s[i++];
        }
        if (i < s.size() && s[i] == '"') ++i;
        return true;
    }
    while (i < s.size() && s[i] != ' ' && s[i] != '\t' && s[i] != '\r' &&
           s[i] != '\n')
        out += s[i++];
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// add / remove
// ---------------------------------------------------------------------------
std::string Document::add(const syms::Component& c, double x, double y) {
    syms::Component nc = c;
    nc.ref = syms::next_ref(circuit, c.kind);
    nc.nodes.assign(syms::pin_count(c.kind), "");
    // A freshly placed main passive gets a sensible, non-degenerate value.
    // Explicit values (and values on copies/pastes) are left untouched.
    apply_passive_default(nc);
    if (nc.value_text.empty()) {
        switch (nc.kind) {
            // Notation with content: give a placed instance something
            // visible (and selectable) until the user edits it.
            case syms::Kind::ANNOT_TEXT: nc.value_text = "Text"; break;
            case syms::Kind::ANNOT_PIN: nc.value_text = "PORT"; break;
            default: break;
        }
    }
    if ((nc.kind == syms::Kind::IS || nc.kind == syms::Kind::SBLK) &&
        nc.poly_coeffs.empty())
        nc.poly_coeffs = {"0", "1"};
    circuit.comps.push_back(nc);

    Placement pl;
    // snap to the 5-unit schematic grid
    pl.x = std::round(x / 5.0) * 5.0;
    pl.y = std::round(y / 5.0) * 5.0;
    pl.rot = 0;
    placements[nc.ref] = pl;
    dirty = true;
    return nc.ref;
}

bool Document::rename_component(const std::string& old_ref,
                                const std::string& new_ref, std::string& err) {
    err.clear();
    if (old_ref == new_ref) return true;
    auto it = std::find_if(circuit.comps.begin(), circuit.comps.end(),
                           [&](const syms::Component& c) {
                               return c.ref == old_ref;
                           });
    if (it == circuit.comps.end()) {
        err = "no such component";
        return false;
    }
    if (new_ref.empty()) {
        err = "name cannot be empty";
        return false;
    }
    const std::string prefix = syms::ref_prefix(it->kind);
    if (new_ref.size() <= prefix.size() ||
        new_ref.compare(0, prefix.size(), prefix) != 0) {
        err = "name must keep the " + prefix + " prefix";
        return false;
    }
    for (char ch : new_ref) {
        if (!std::isalnum((unsigned char)ch) && ch != '_') {
            err = "name may contain only letters, digits and _";
            return false;
        }
    }
    if (circuit.find(new_ref)) {
        err = "name '" + new_ref + "' is already in use";
        return false;
    }

    it->ref = new_ref;
    auto pl = placements.find(old_ref);
    if (pl != placements.end()) {
        Placement p = pl->second;
        placements.erase(pl);
        placements[new_ref] = p;
    }
    for (auto& w : wires) {
        if (w.a.kind == WireEnd::Kind::Pin && w.a.ref == old_ref)
            w.a.ref = new_ref;
        if (w.b.kind == WireEnd::Kind::Pin && w.b.ref == old_ref)
            w.b.ref = new_ref;
        for (auto& pp : w.pin_points)
            if (pp.end.kind == WireEnd::Kind::Pin && pp.end.ref == old_ref)
                pp.end.ref = new_ref;
    }
    for (auto& c : circuit.comps) {
        if (c.mirror_ref == old_ref) c.mirror_ref = new_ref;
        for (auto& l : c.links)
            if (l == old_ref) l = new_ref;
    }
    if (req.input_ref == old_ref) req.input_ref = new_ref;
    dirty = true;
    return true;
}

void Document::remove(const std::string& ref) {
    auto it = std::find_if(circuit.comps.begin(), circuit.comps.end(),
                           [&](const syms::Component& c) { return c.ref == ref; });
    if (it == circuit.comps.end()) return;
    // Detach every wire end bound to this component's pins: a dangling Pin
    // binding would silently re-attach if the reference is ever reused
    // (next_ref hands a removed ref straight back), which can bridge two
    // unrelated nets -- e.g. a wire that used to feed a deleted source
    // snapping onto a freshly placed symbol's pin. Freeze each such end at
    // its current coordinate so the wire stays exactly where it was drawn.
    for (auto& w : wires) {
        if (w.pts.size() < 2) continue;
        if (w.a.kind == WireEnd::Kind::Pin && w.a.ref == ref) {
            Pt p = wire_end_pt(w, true);
            w.a.kind = WireEnd::Kind::Free;
            w.a.ref.clear();
            w.a.pin = -1;
            w.pts.front() = p;
        }
        if (w.b.kind == WireEnd::Kind::Pin && w.b.ref == ref) {
            Pt p = wire_end_pt(w, false);
            w.b.kind = WireEnd::Kind::Free;
            w.b.ref.clear();
            w.b.pin = -1;
            w.pts.back() = p;
        }
        // An interior pin of a merged wire becomes an ordinary free waypoint
        // at its last coordinate.
        for (auto& pp : w.pin_points)
            if (pp.end.kind == WireEnd::Kind::Pin && pp.end.ref == ref)
                pp.end = WireEnd{};
        w.pin_points.erase(
            std::remove_if(w.pin_points.begin(), w.pin_points.end(),
                           [](const Wire::PinPoint& pp) {
                               return pp.end.kind != WireEnd::Kind::Pin;
                           }),
            w.pin_points.end());
    }
    circuit.comps.erase(it);
    placements.erase(ref);
    dirty = true;
}

// Remove a wire; drop any label that was attached only to that wire. A label
// shared with another wire of the same net (or anchored to a pin) survives.
void Document::remove_wire(int wire_index) {
    if (wire_index < 0 || wire_index >= int(wires.size())) return;
    wires.erase(wires.begin() + wire_index);
    // Fix label bindings: drop those bound to the removed wire, and shift the
    // rest down by one where their wire index was higher.
    for (auto& l : labels) {
        if (l.bind_wire == wire_index) l.bind_wire = -1;
        else if (l.bind_wire > wire_index) --l.bind_wire;
    }
    prune_orphan_labels();
    dirty = true;
}

// Two wires that meet end to end are one wire, not two that happen to touch:
// the polylines are stitched together (the shared point appears once) and
// the outer ends keep their bindings. Without this, drawing a wire from the
// end of another leaves a junction and the two move apart.
bool Document::join_wires(int i, int j) {
    if (i == j || i < 0 || j < 0 || i >= int(wires.size()) ||
        j >= int(wires.size()))
        return false;
    Wire& A = wires[i];
    Wire& B = wires[j];
    if (A.pts.size() < 2 || B.pts.size() < 2) return false;
    // The same tolerance the net resolver uses: if two endpoints are close
    // enough to be one net, they are close enough to be one physical wire.
    auto same = [](const Pt& a, const Pt& b) {
        return std::hypot(a.first - b.first, a.second - b.second) <= kJoinTol;
    };

    // Which end of A meets which end of B, and in which direction the
    // stitched polyline runs.
    bool revA = false, revB = false, ok = false;
    bool a_pin_end = false, b_pin_end = false;
    bool a_front = false, b_front = false;
    auto pin_end = [](const WireEnd& e) { return e.kind == WireEnd::Kind::Pin; };
    if (same(A.pts.back(), B.pts.front())) {
        ok = true;
        a_front = false; b_front = true;
        a_pin_end = pin_end(A.b);
        b_pin_end = pin_end(B.a);
    } else if (same(A.pts.back(), B.pts.back())) {
        ok = true;
        revB = true;
        a_front = false; b_front = false;
        a_pin_end = pin_end(A.b);
        b_pin_end = pin_end(B.b);
    } else if (same(A.pts.front(), B.pts.front())) {
        ok = true;
        revA = true;
        a_front = true; b_front = true;
        a_pin_end = pin_end(A.a);
        b_pin_end = pin_end(B.a);
    } else if (same(A.pts.front(), B.pts.back())) {
        ok = true;
        revA = true;
        revB = true;
        a_front = true; b_front = false;
        a_pin_end = pin_end(A.a);
        b_pin_end = pin_end(B.b);
    }
    if (!ok) return false;

    std::vector<Pt> pa = A.pts;
    const std::vector<Pt> pb = B.pts;
    const std::vector<Pt> wa = A.waypoints, wb = B.waypoints;
    const auto ppa = A.pin_points, ppb = B.pin_points;
    const WireEnd ea = A.a, eb = A.b, fa = B.a, fb = B.b;
    // Close a sub-tolerance gap: the shared point is the pin when one side is
    // pinned (the pin is the exact terminal), otherwise A's endpoint. Without
    // this, two endpoints can be one net but visibly apart.
    auto pin_position = [&](const WireEnd& e, bool& found) {
        found = false;
        if (e.kind != WireEnd::Kind::Pin) return Pt{0, 0};
        const syms::Component* c = circuit.find(e.ref);
        auto pl = placements.find(e.ref);
        if (!c || pl == placements.end()) return Pt{0, 0};
        found = true;
        return pin_world(*c, pl->second, e.pin);
    };
    Pt common = a_front ? pa.front() : pa.back();
    WireEnd shared_pin;
    if (a_pin_end) {
        bool found = false;
        Pt p = pin_position(a_front ? A.a : A.b, found);
        common = found ? p : (a_front ? pa.front() : pa.back());
        shared_pin = a_front ? A.a : A.b;
    } else if (b_pin_end) {
        bool found = false;
        Pt p = pin_position(b_front ? B.a : B.b, found);
        common = found ? p : (b_front ? pb.front() : pb.back());
        shared_pin = b_front ? B.a : B.b;
    }
    if (a_front) pa.front() = common;
    else pa.back() = common;

    Wire M;
    M.pts.clear();
    const size_t na = pa.size(), nb = pb.size();
    if (revA) {
        for (size_t k = na; k-- > 0;) M.pts.push_back(pa[k]);
    } else {
        for (size_t k = 0; k < na; ++k) M.pts.push_back(pa[k]);
    }
    // The shared point ends A's run, so B's run starts one past it.
    if (revB) {
        for (size_t k = nb - 1; k > 0; --k) M.pts.push_back(pb[k - 1]);
    } else {
        for (size_t k = 1; k < nb; ++k) M.pts.push_back(pb[k]);
    }
    // The outer ends: the end of A that is not the meeting point, and the end
    // of B that is not the meeting point.
    if (!revA) {
        M.a = ea;
        M.b = revB ? fa : fb;
    } else {
        M.a = eb;
        M.b = revB ? fa : fb;
    }
    // A sub-tolerance snap can leave a zero-length segment.
    std::vector<Pt> cleaned;
    for (const auto& p : M.pts) {
        if (cleaned.empty() ||
            std::hypot(p.first - cleaned.back().first,
                       p.second - cleaned.back().second) > 1e-9)
            cleaned.push_back(p);
    }
    M.pts = std::move(cleaned);
    if (M.pts.size() > 2)
        M.waypoints.assign(M.pts.begin() + 1, M.pts.end() - 1);
    else
        M.waypoints.clear();

    // When the meeting point is a pin, keep it bound as an interior waypoint
    // so a later component move carries the middle of the merged wire too.
    auto waypoint_index_of = [&](const Pt& q) {
        for (size_t k = 0; k < M.waypoints.size(); ++k)
            if (std::hypot(M.waypoints[k].first - q.first,
                           M.waypoints[k].second - q.second) < 1e-6)
                return int(k);
        return -1;
    };
    auto add_pin_point = [&](const Pt& q, const WireEnd& e) {
        if (e.kind != WireEnd::Kind::Pin) return;
        int k = waypoint_index_of(q);
        if (k < 0) return;
        for (const auto& old : M.pin_points)
            if (old.waypoint == k && old.end.ref == e.ref && old.end.pin == e.pin)
                return;
        Wire::PinPoint pp;
        pp.waypoint = k;
        pp.end = e;
        M.pin_points.push_back(pp);
    };
    if (a_pin_end || b_pin_end) add_pin_point(common, shared_pin);
    // Carry over interior pin bindings from both halves, re-indexed against
    // the merged waypoint list by coordinate.
    auto carry_pins = [&](const std::vector<Pt>& old_waypoints,
                          const std::vector<Wire::PinPoint>& old_pins) {
        for (const auto& pp : old_pins) {
            if (pp.waypoint < 0 || pp.waypoint >= int(old_waypoints.size()))
                continue;
            add_pin_point(old_waypoints[pp.waypoint], pp.end);
        }
    };
    carry_pins(wa, ppa);
    carry_pins(wb, ppb);

    finish_join(i, j, std::move(M));
    return true;
}

int Document::finish_join(int i, int j, Wire M) {
    wires[i] = std::move(M);
    wires.erase(wires.begin() + j);
    // The merged wire's index after the erase. Labels that were bound to
    // either half follow the merged wire, and their fraction is re-resolved
    // against the new polyline so they stay on the same point.
    const int merged = (j < i) ? i - 1 : i;
    for (auto& l : labels) {
        const bool on_merged = (l.bind_wire == i || l.bind_wire == j);
        if (on_merged) {
            l.bind_wire = merged;
            l.bind_frac = wire_frac_of(merged, l.anchor);
        } else if (l.bind_wire > j) {
            --l.bind_wire;
        }
    }
    dirty = true;
    return merged;
}

// Merge two collinear straight segments whose intervals overlap or touch.
// The endpoint-only join below cannot see a partial overlap (one wire starts
// or ends inside the other); this is the 1D union that makes such a pair one
// physical segment. Non-collinear meetings are left to join_wires (a corner
// or a T-junction).
bool Document::merge_collinear(int i, int j) {
    if (i == j || i < 0 || j < 0 || i >= int(wires.size()) ||
        j >= int(wires.size()))
        return false;
    const Wire& A = wires[i];
    const Wire& B = wires[j];
    if (A.pts.size() < 2 || B.pts.size() < 2) return false;
    // A straight wire may carry interior pin vertices (three or more collinear
    // points); it is still a straight interval for the union.
    auto horiz = [](const Wire& w) {
        double y = w.pts[0].second;
        double lo = w.pts[0].first, hi = lo;
        for (const auto& p : w.pts) {
            if (std::fabs(p.second - y) > 1.0) return false;
            lo = std::min(lo, p.first);
            hi = std::max(hi, p.first);
        }
        return hi - lo > 1e-9;
    };
    auto vert = [](const Wire& w) {
        double x = w.pts[0].first;
        double lo = w.pts[0].second, hi = lo;
        for (const auto& p : w.pts) {
            if (std::fabs(p.first - x) > 1.0) return false;
            lo = std::min(lo, p.second);
            hi = std::max(hi, p.second);
        }
        return hi - lo > 1e-9;
    };
    const bool ah = horiz(A), av = vert(A);
    const bool bh = horiz(B), bv = vert(B);
    if (!((ah && bh) || (av && bv))) return false;

    const bool horizontal = ah && bh;
    double axis; // the common y (horizontal) or x (vertical)
    auto has_pin = [](const Wire& w) {
        return w.a.kind == WireEnd::Kind::Pin || w.b.kind == WireEnd::Kind::Pin ||
               !w.pin_points.empty();
    };
    if (horizontal) {
        // A pin's exact coordinate wins over the other wire's stored line.
        auto pin_y = [&](const Wire& w) -> double {
            for (const WireEnd& e : {w.a, w.b}) {
                if (e.kind != WireEnd::Kind::Pin) continue;
                const syms::Component* c = circuit.find(e.ref);
                auto pl = placements.find(e.ref);
                if (c && pl != placements.end())
                    return pin_world(*c, pl->second, e.pin).second;
            }
            for (const auto& pp : w.pin_points) {
                if (pp.end.kind != WireEnd::Kind::Pin) continue;
                const syms::Component* c = circuit.find(pp.end.ref);
                auto pl = placements.find(pp.end.ref);
                if (c && pl != placements.end())
                    return pin_world(*c, pl->second, pp.end.pin).second;
            }
            return w.pts[0].second;
        };
        double ay = pin_y(A), by = pin_y(B);
        if (std::fabs(ay - by) > 1.0) return false;
        axis = has_pin(A) ? ay : (has_pin(B) ? by : A.pts[0].second);
    } else {
        auto pin_x = [&](const Wire& w) -> double {
            for (const WireEnd& e : {w.a, w.b}) {
                if (e.kind != WireEnd::Kind::Pin) continue;
                const syms::Component* c = circuit.find(e.ref);
                auto pl = placements.find(e.ref);
                if (c && pl != placements.end())
                    return pin_world(*c, pl->second, e.pin).first;
            }
            for (const auto& pp : w.pin_points) {
                if (pp.end.kind != WireEnd::Kind::Pin) continue;
                const syms::Component* c = circuit.find(pp.end.ref);
                auto pl = placements.find(pp.end.ref);
                if (c && pl != placements.end())
                    return pin_world(*c, pl->second, pp.end.pin).first;
            }
            return w.pts[0].first;
        };
        double ax = pin_x(A), bx = pin_x(B);
        if (std::fabs(ax - bx) > 1.0) return false;
        axis = has_pin(A) ? ax : (has_pin(B) ? bx : A.pts[0].first);
    }
    // Collinearity: the other coordinate of every point must be on `axis`.
    auto on_axis = [&](const Pt& p) {
        return std::fabs((horizontal ? p.second : p.first) - axis) <= 1.0;
    };
    for (const auto& p : A.pts)
        if (!on_axis(p)) return false;
    for (const auto& p : B.pts)
        if (!on_axis(p)) return false;

    auto proj = [&](const Pt& p) { return horizontal ? p.first : p.second; };
    auto interval = [&](const Wire& w) {
        double lo = proj(w.pts[0]), hi = lo;
        for (const auto& p : w.pts) {
            lo = std::min(lo, proj(p));
            hi = std::max(hi, proj(p));
        }
        return std::pair<double, double>{lo, hi};
    };
    auto ai = interval(A), bi = interval(B);
    double a0 = ai.first, a1 = ai.second;
    double b0 = bi.first, b1 = bi.second;
    // They must overlap or touch, not merely lie on the same infinite line.
    if (std::max(a0, b0) > std::min(a1, b1) + 1.0) return false;
    const double u0 = std::min(a0, b0);
    const double u1 = std::max(a1, b1);
    if (u1 - u0 < 1e-9) return false;

    auto pt_at = [&](double t) {
        return horizontal ? Pt{t, axis} : Pt{axis, t};
    };
    Wire M;
    // The extreme endpoint bindings. A pin binding wins over a free one at the
    // same end. An endpoint in the middle of the union becomes an interior pin
    // waypoint, so a partial overlap through a pin still follows the part.
    auto consider_end = [&](double t, const WireEnd& e, double target,
                            double& best, WireEnd& out) {
        double d = std::fabs(t - target);
        if (d > 1.0) return;
        if (d < best - 1e-9 ||
            (std::fabs(d - best) <= 1e-9 && e.kind == WireEnd::Kind::Pin &&
             out.kind != WireEnd::Kind::Pin)) {
            best = d;
            out = e;
        }
    };
    double best0 = 1e9, best1 = 1e9;
    WireEnd e0, e1;
    // The end bindings live at pts.front()/pts.back() -- NOT at pts[1], which
    // is an interior vertex on a straight wire carrying merged pin vertices
    // (three or more collinear points). Pairing A.b with pts[1] would place
    // the binding at the wrong coordinate.
    consider_end(proj(A.pts.front()), A.a, u0, best0, e0);
    consider_end(proj(A.pts.back()), A.b, u0, best0, e0);
    consider_end(proj(B.pts.front()), B.a, u0, best0, e0);
    consider_end(proj(B.pts.back()), B.b, u0, best0, e0);
    consider_end(proj(A.pts.front()), A.a, u1, best1, e1);
    consider_end(proj(A.pts.back()), A.b, u1, best1, e1);
    consider_end(proj(B.pts.front()), B.a, u1, best1, e1);
    consider_end(proj(B.pts.back()), B.b, u1, best1, e1);
    auto consider_interior_pins = [&](const Wire& w) {
        for (const auto& pp : w.pin_points) {
            if (pp.waypoint < 0 || pp.waypoint >= int(w.waypoints.size()))
                continue;
            double t = proj(w.waypoints[pp.waypoint]);
            consider_end(t, pp.end, u0, best0, e0);
            consider_end(t, pp.end, u1, best1, e1);
        }
    };
    consider_interior_pins(A);
    consider_interior_pins(B);
    M.a = e0;
    M.b = e1;

    std::vector<std::pair<double, WireEnd>> pins;
    auto add_pin = [&](double t, const WireEnd& e) {
        if (e.kind != WireEnd::Kind::Pin) return;
        if (t <= u0 + 1.0 || t >= u1 - 1.0) return;
        for (const auto& q : pins)
            if (std::fabs(q.first - t) < 1e-6 && q.second.ref == e.ref &&
                q.second.pin == e.pin)
                return;
        pins.push_back({t, e});
    };
    add_pin(proj(A.pts.front()), A.a);
    add_pin(proj(A.pts.back()), A.b);
    add_pin(proj(B.pts.front()), B.a);
    add_pin(proj(B.pts.back()), B.b);
    auto carry_pins = [&](const Wire& w) {
        for (const auto& pp : w.pin_points) {
            if (pp.waypoint < 0 || pp.waypoint >= int(w.waypoints.size()))
                continue;
            add_pin(proj(w.waypoints[pp.waypoint]), pp.end);
        }
    };
    carry_pins(A);
    carry_pins(B);
    std::sort(pins.begin(), pins.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    M.pts.push_back(pt_at(u0));
    for (const auto& q : pins) M.pts.push_back(pt_at(q.first));
    M.pts.push_back(pt_at(u1));
    // Drop duplicate points that a pin at exactly u0/u1 would create.
    std::vector<Pt> cleaned;
    for (const auto& p : M.pts) {
        if (cleaned.empty() ||
            std::hypot(p.first - cleaned.back().first,
                       p.second - cleaned.back().second) > 1e-9)
            cleaned.push_back(p);
    }
    M.pts = std::move(cleaned);
    if (M.pts.size() > 2)
        M.waypoints.assign(M.pts.begin() + 1, M.pts.end() - 1);
    else
        M.waypoints.clear();
    for (const auto& q : pins) {
        for (size_t k = 0; k < M.waypoints.size(); ++k) {
            if (std::fabs(proj(M.waypoints[k]) - q.first) < 1e-6) {
                Wire::PinPoint pp;
                pp.waypoint = int(k);
                pp.end = q.second;
                M.pin_points.push_back(pp);
                break;
            }
        }
    }
    finish_join(i, j, std::move(M));
    return true;
}

namespace {
// A straight wire as a 1D interval on one axis.
struct WireLine {
    bool ok = false;
    bool horizontal = false;
    double axis = 0;
    double lo = 0, hi = 0;
};

WireLine wire_line(const Wire& w) {
    if (w.pts.size() < 2) return {};
    double y = w.pts[0].second, x = w.pts[0].first;
    bool h = true, v = true;
    double xmin = x, xmax = x, ymin = y, ymax = y;
    for (const auto& p : w.pts) {
        if (std::fabs(p.second - y) > 1.0) h = false;
        if (std::fabs(p.first - x) > 1.0) v = false;
        xmin = std::min(xmin, p.first);
        xmax = std::max(xmax, p.first);
        ymin = std::min(ymin, p.second);
        ymax = std::max(ymax, p.second);
    }
    WireLine r;
    if (h && xmax - xmin > 1e-9) {
        r.ok = true;
        r.horizontal = true;
        r.axis = y;
        r.lo = xmin;
        r.hi = xmax;
    } else if (v && ymax - ymin > 1e-9) {
        r.ok = true;
        r.horizontal = false;
        r.axis = x;
        r.lo = ymin;
        r.hi = ymax;
    }
    return r;
}

double line_proj(const WireLine& l, const Pt& p) {
    return l.horizontal ? p.first : p.second;
}
bool line_on(const WireLine& l, const Pt& p) {
    return std::fabs((l.horizontal ? p.second : p.first) - l.axis) <= 1.0;
}
Pt line_pt(const WireLine& l, double t) {
    return l.horizontal ? Pt{t, l.axis} : Pt{l.axis, t};
}
} // namespace

// A 90-degree wire whose first or last segment lies on a straight wire:
// absorb the overlapping collinear run into the straight wire and trim that
// run off the corner wire. If the corner is the straight wire's endpoint the
// caller's endpoint join then makes one polyline; if the corner is in the
// middle, the trimmed wire stays a branch (a T-junction) and the overlap is
// gone from the drawing.
bool Document::trim_corner_overlap(int i, int j) {
    if (i == j || i < 0 || j < 0 || i >= int(wires.size()) ||
        j >= int(wires.size()))
        return false;
    WireLine li = wire_line(wires[i]);
    WireLine lj = wire_line(wires[j]);
    if (li.ok == lj.ok) return false; // both straight or both bent
    const int ai = li.ok ? i : j;
    const int bi = li.ok ? j : i;
    WireLine la = li.ok ? li : lj;
    Wire& A = wires[ai];
    Wire& B = wires[bi];
    if (B.pts.size() < 3) return false; // a straight B is merge_collinear's job

    auto recompute_labels = [&]() {
        for (auto& l : labels) {
            if (l.bind_wire == ai || l.bind_wire == bi)
                l.bind_frac = wire_frac_of(l.bind_wire, l.anchor);
        }
    };

    auto extend_A = [&](double u0, double u1) -> bool {
        if (A.pts.size() < 2) return false;
        const int lo_i =
            line_proj(la, A.pts.front()) <= line_proj(la, A.pts.back())
                ? 0
                : int(A.pts.size()) - 1;
        const int hi_i = (lo_i == 0) ? int(A.pts.size()) - 1 : 0;
        WireEnd& lo_e = (lo_i == 0) ? A.a : A.b;
        WireEnd& hi_e = (hi_i == 0) ? A.a : A.b;
        if (u0 < la.lo - 1e-6) {
            // Extending a pin end would move the terminal and lose the
            // binding; leave that pair separate rather than break the part.
            if (lo_e.kind == WireEnd::Kind::Pin) return false;
            A.pts[lo_i] = line_pt(la, u0);
            lo_e = WireEnd{};
            la.lo = u0;
        }
        if (u1 > la.hi + 1e-6) {
            if (hi_e.kind == WireEnd::Kind::Pin) return false;
            A.pts[hi_i] = line_pt(la, u1);
            hi_e = WireEnd{};
            la.hi = u1;
        }
        return true;
    };

    auto trim_front = [&]() -> bool {
        int c = 0;
        while (c + 1 < int(B.pts.size()) && line_on(la, B.pts[c + 1])) ++c;
        if (c < 1) return false;                    // no collinear segment
        if (c + 1 >= int(B.pts.size())) return false; // B is straight
        double p0 = line_proj(la, B.pts[0]);
        double p1 = line_proj(la, B.pts[c]);
        double lo = std::min(p0, p1), hi = std::max(p0, p1);
        if (std::max(lo, la.lo) > std::min(hi, la.hi) + 1.0) return false;
        if (!extend_A(std::min(la.lo, lo), std::max(la.hi, hi))) return false;
        B.pts.erase(B.pts.begin(), B.pts.begin() + c);
        B.a = WireEnd{};
        if (B.pts.size() > 2)
            B.waypoints.assign(B.pts.begin() + 1, B.pts.end() - 1);
        else
            B.waypoints.clear();
        // Re-index the interior pin bindings that survived the trim: old
        // waypoint k referenced old pts k+1, so the survivors shift by c;
        // bindings on the trimmed run or on the new front end drop out (the
        // caller re-binds the ends right after).
        for (auto& pp : B.pin_points)
            pp.waypoint = (pp.waypoint >= c) ? pp.waypoint - c : -1;
        B.pin_points.erase(
            std::remove_if(B.pin_points.begin(), B.pin_points.end(),
                           [](const Wire::PinPoint& pp) {
                               return pp.waypoint < 0;
                           }),
            B.pin_points.end());
        recompute_labels();
        dirty = true;
        return true;
    };

    auto trim_back = [&]() -> bool {
        int c = int(B.pts.size()) - 1;
        while (c - 1 >= 0 && line_on(la, B.pts[c - 1])) --c;
        if (c > int(B.pts.size()) - 2) return false; // no collinear segment
        if (c <= 0) return false;                    // B is straight
        double p0 = line_proj(la, B.pts[c]);
        double p1 = line_proj(la, B.pts.back());
        double lo = std::min(p0, p1), hi = std::max(p0, p1);
        if (std::max(lo, la.lo) > std::min(hi, la.hi) + 1.0) return false;
        if (!extend_A(std::min(la.lo, lo), std::max(la.hi, hi))) return false;
        B.pts.erase(B.pts.begin() + c + 1, B.pts.end());
        B.b = WireEnd{};
        if (B.pts.size() > 2)
            B.waypoints.assign(B.pts.begin() + 1, B.pts.end() - 1);
        else
            B.waypoints.clear();
        // Same re-index for the back trim: the tail was erased, so only the
        // waypoints strictly before the new back end (index c) survive; the
        // rest drop out (the caller re-binds the ends right after).
        for (auto& pp : B.pin_points)
            if (pp.waypoint > c - 2) pp.waypoint = -1;
        B.pin_points.erase(
            std::remove_if(B.pin_points.begin(), B.pin_points.end(),
                           [](const Wire::PinPoint& pp) {
                               return pp.waypoint < 0;
                           }),
            B.pin_points.end());
        recompute_labels();
        dirty = true;
        return true;
    };

    bool changed = false;
    if (trim_front()) changed = true;
    if (trim_back()) changed = true;
    if (changed) {
        // The new corner/extension can land on a pin, so bind the endpoints
        // before the caller's endpoint join.
        bind_wire_ends(A);
        bind_wire_ends(B);
    }
    return changed;
}

int Document::join_with_neighbours(int wire_index) {
    int wi = wire_index;
    const int max_joins = int(wires.size());
    for (int guard = 0; guard < max_joins; ++guard) {
        bool joined = false;
        for (size_t k = 0; k < wires.size(); ++k) {
            if (int(k) == wi) continue;
            // A 90-degree wire whose end segment lies on a straight wire has
            // its overlapping run absorbed first; then a partial overlap is a
            // 1D union, and a corner or non-collinear T is an endpoint join.
            trim_corner_overlap(wi, int(k));
            if (!merge_collinear(wi, int(k)) && !join_wires(wi, int(k)))
                continue;
            // The merged wire took the place of the other one, so its index
            // may have moved.
            if (int(k) < wi) --wi;
            joined = true;
            break;
        }
        if (!joined) break;
    }
    return wi;
}

// Document-wide wire normalisation. Every wire is broken into its individual
// segments; collinear segments are split at every other endpoint, duplicate
// atomic segments are removed, and the resulting planar graph is walked back
// into maximal polylines. The effect is that any two collinear segments that
// overlap or touch are represented by one segment, while a T remains a branch
// (the through path and the branch are separate wire objects meeting at a
// junction). A perpendicular crossing is not a branch: it is only split when a
// wire *ends* on the other wire. The net is unchanged; only the shapes are.
bool Document::normalize_wire_geometry() {
    constexpr double kTol = 1e-6;
    struct Seg {
        Pt a, b;
        bool h = false, v = false;
    };
    std::vector<Seg> segs;
    for (const auto& w : wires) {
        for (size_t k = 1; k < w.pts.size(); ++k) {
            Seg s{w.pts[k - 1], w.pts[k]};
            if (std::hypot(s.b.first - s.a.first, s.b.second - s.a.second) <
                kTol)
                continue;
            s.h = std::fabs(s.b.second - s.a.second) < kTol;
            s.v = std::fabs(s.b.first - s.a.first) < kTol;
            segs.push_back(s);
        }
    }
    if (segs.empty()) return false;

    auto point_on = [](Pt p, const Seg& s) {
        double vx = s.b.first - s.a.first, vy = s.b.second - s.a.second;
        double wx = p.first - s.a.first, wy = p.second - s.a.second;
        double L2 = vx * vx + vy * vy;
        if (L2 < 1e-18) return false;
        double t = (wx * vx + wy * vy) / L2;
        if (t < -kTol || t > 1.0 + kTol) return false;
        double px = s.a.first + t * vx, py = s.a.second + t * vy;
        return std::hypot(p.first - px, p.second - py) <= kTol;
    };
    auto seg_proj = [](const Seg& s, Pt p) {
        if (s.h) return p.first;
        if (s.v) return p.second;
        double vx = s.b.first - s.a.first, vy = s.b.second - s.a.second;
        double L2 = vx * vx + vy * vy;
        if (L2 < 1e-18) return 0.0;
        return ((p.first - s.a.first) * vx + (p.second - s.a.second) * vy) /
               L2;
    };
    auto seg_pt = [](const Seg& s, double t) {
        if (s.h) return Pt{t, s.a.second};
        if (s.v) return Pt{s.a.first, t};
        return Pt{s.a.first + t * (s.b.first - s.a.first),
                  s.a.second + t * (s.b.second - s.a.second)};
    };

    auto pt_key = [](Pt p) {
        return std::make_pair(std::llround(p.first * 1000.0),
                              std::llround(p.second * 1000.0));
    };
    // Perpendicular splits are only real branch points when the touching point
    // is an *end* of a wire. An interior waypoint of a wire crossing another is
    // just a crossing; splitting both wires there would turn a visual crossing
    // into an accidental net tie.
    std::set<std::pair<long long, long long>> wire_end_keys;
    for (const auto& w : wires) {
        if (!w.pts.empty()) wire_end_keys.insert(pt_key(w.pts.front()));
        if (w.pts.size() > 1) wire_end_keys.insert(pt_key(w.pts.back()));
    }
    auto collinear = [](const Seg& a, const Seg& b) {
        return (a.h && b.h) || (a.v && b.v);
    };

    std::vector<std::vector<double>> cuts(segs.size());
    for (size_t i = 0; i < segs.size(); ++i) {
        cuts[i].push_back(seg_proj(segs[i], segs[i].a));
        cuts[i].push_back(seg_proj(segs[i], segs[i].b));
        for (size_t j = 0; j < segs.size(); ++j) {
            if (i == j) continue;
            for (Pt p : {segs[j].a, segs[j].b}) {
                if (!point_on(p, segs[i])) continue;
                // Collinear overlaps still split at every internal endpoint so
                // they can be unioned into one segment. Perpendicular contacts
                // only split for a true T: an endpoint of another wire.
                if (collinear(segs[i], segs[j]) ||
                    wire_end_keys.count(pt_key(p)))
                    cuts[i].push_back(seg_proj(segs[i], p));
            }
        }
    }

    std::map<std::pair<long long, long long>, int> node_id;
    std::vector<Pt> node_pt;
    std::vector<std::vector<int>> adj;
    auto node_of = [&](Pt p) {
        auto key = std::make_pair((long long)std::llround(p.first * 1000.0),
                                  (long long)std::llround(p.second * 1000.0));
        auto it = node_id.find(key);
        if (it != node_id.end()) return it->second;
        int id = int(node_pt.size());
        node_id[key] = id;
        node_pt.push_back(p);
        adj.emplace_back();
        return id;
    };
    struct Edge {
        int a, b;
    };
    std::vector<Edge> edges;
    std::set<std::pair<int, int>> edge_set;
    for (size_t i = 0; i < segs.size(); ++i) {
        std::sort(cuts[i].begin(), cuts[i].end());
        cuts[i].erase(std::unique(cuts[i].begin(), cuts[i].end(),
                                  [](double a, double b) {
                                      return std::fabs(a - b) < 1e-6;
                                  }),
                      cuts[i].end());
        for (size_t k = 1; k < cuts[i].size(); ++k) {
            if (cuts[i][k] - cuts[i][k - 1] < 1e-9) continue;
            int u = node_of(seg_pt(segs[i], cuts[i][k - 1]));
            int v = node_of(seg_pt(segs[i], cuts[i][k]));
            if (u == v) continue;
            auto key = std::make_pair(std::min(u, v), std::max(u, v));
            if (!edge_set.insert(key).second) continue;
            int eid = int(edges.size());
            edges.push_back({u, v});
            adj[u].push_back(eid);
            adj[v].push_back(eid);
        }
    }
    adj.resize(node_pt.size());
    if (edges.empty()) return false;

    // Pin bindings at graph nodes: a wire end or an interior merged pin.
    std::vector<WireEnd> node_pin(node_pt.size());
    std::vector<bool> node_has_pin(node_pt.size(), false);
    auto set_pin = [&](Pt p, const WireEnd& e) {
        int n = node_of(p);
        if (n >= int(node_pin.size())) {
            node_pin.resize(n + 1);
            node_has_pin.resize(n + 1, false);
        }
        if (!node_has_pin[n]) {
            node_has_pin[n] = true;
            node_pin[n] = e;
        }
    };
    for (const auto& w : wires) {
        if (w.pts.size() < 2) continue;
        if (w.a.kind == WireEnd::Kind::Pin) set_pin(w.pts.front(), w.a);
        if (w.b.kind == WireEnd::Kind::Pin) set_pin(w.pts.back(), w.b);
        for (const auto& pp : w.pin_points) {
            if (pp.waypoint < 0 || pp.waypoint >= int(w.waypoints.size()))
                continue;
            if (pp.end.kind == WireEnd::Kind::Pin)
                set_pin(w.waypoints[pp.waypoint], pp.end);
        }
    }
    adj.resize(node_pt.size());

    auto other = [&](int eid, int n) {
        return edges[eid].a == n ? edges[eid].b : edges[eid].a;
    };
    auto edge_dir = [&](int eid, int n) {
        int o = other(eid, n);
        return Pt{node_pt[o].first - node_pt[n].first,
                  node_pt[o].second - node_pt[n].second};
    };
    auto straight_through = [&](int in, int n, int out) {
        Pt d1 = edge_dir(in, n), d2 = edge_dir(out, n);
        double l1 = std::hypot(d1.first, d1.second);
        double l2 = std::hypot(d2.first, d2.second);
        if (l1 < 1e-12 || l2 < 1e-12) return false;
        double dot = (d1.first * d2.first + d1.second * d2.second) / (l1 * l2);
        return dot < -0.999;
    };

    std::vector<bool> used(edges.size(), false);
    struct Path {
        std::vector<int> nodes;
    };
    std::vector<Path> paths;
    auto walk = [&](int start, int first) {
        Path p;
        p.nodes.push_back(start);
        int cur = start, eid = first;
        while (!used[eid]) {
            used[eid] = true;
            int nxt = other(eid, cur);
            if (nxt != p.nodes.back()) p.nodes.push_back(nxt);
            if (adj[nxt].size() != 2) {
                int cont = -1, count = 0;
                for (int e2 : adj[nxt]) {
                    if (e2 == eid || used[e2]) continue;
                    if (straight_through(eid, nxt, e2)) {
                        cont = e2;
                        ++count;
                    }
                }
                if (count == 1) {
                    cur = nxt;
                    eid = cont;
                    continue;
                }
                break;
            }
            int e2 = -1;
            for (int x : adj[nxt])
                if (x != eid) {
                    e2 = x;
                    break;
                }
            if (e2 < 0 || used[e2]) break;
            cur = nxt;
            eid = e2;
        }
        if (p.nodes.size() >= 2) paths.push_back(std::move(p));
    };
    for (int n = 0; n < int(node_pt.size()); ++n) {
        if (adj[n].size() == 2) continue;
        for (int eid : adj[n])
            if (!used[eid]) walk(n, eid);
    }
    for (int eid = 0; eid < int(edges.size()); ++eid)
        if (!used[eid]) walk(edges[eid].a, eid);

    std::vector<Wire> out;
    for (const auto& p : paths) {
        if (p.nodes.size() < 2) continue;
        // Drop interior graph nodes that are just collinear continuations;
        // keep bends and pins.
        std::vector<int> keep;
        keep.push_back(p.nodes.front());
        for (size_t i = 1; i + 1 < p.nodes.size(); ++i) {
            int prev = keep.back(), cur = p.nodes[i], next = p.nodes[i + 1];
            const Pt& a = node_pt[prev];
            const Pt& b = node_pt[cur];
            const Pt& c = node_pt[next];
            bool collinear =
                (std::fabs(a.first - b.first) < 1e-9 &&
                 std::fabs(b.first - c.first) < 1e-9) ||
                (std::fabs(a.second - b.second) < 1e-9 &&
                 std::fabs(b.second - c.second) < 1e-9);
            if (node_has_pin[cur] || !collinear) keep.push_back(cur);
        }
        if (p.nodes.back() != keep.back()) keep.push_back(p.nodes.back());
        Wire w;
        for (int n : keep) {
            Pt q = node_pt[n];
            if (w.pts.empty() ||
                std::hypot(q.first - w.pts.back().first,
                           q.second - w.pts.back().second) > 1e-9)
                w.pts.push_back(q);
        }
        if (w.pts.size() < 2) continue;
        if (node_has_pin[keep.front()]) w.a = node_pin[keep.front()];
        if (node_has_pin[keep.back()]) w.b = node_pin[keep.back()];
        if (w.pts.size() > 2)
            w.waypoints.assign(w.pts.begin() + 1, w.pts.end() - 1);
        for (size_t i = 1; i + 1 < keep.size(); ++i) {
            if (!node_has_pin[keep[i]]) continue;
            Wire::PinPoint pp;
            pp.waypoint = int(i) - 1;
            pp.end = node_pin[keep[i]];
            w.pin_points.push_back(pp);
        }
        out.push_back(std::move(w));
    }
    if (out.empty()) return false;
    wires = std::move(out);

    // Labels follow the new path that carries their anchor.
    auto point_seg_dist = [](Pt p, Pt a, Pt b) {
        double vx = b.first - a.first, vy = b.second - a.second;
        double wx = p.first - a.first, wy = p.second - a.second;
        double L2 = vx * vx + vy * vy;
        double t = L2 > 1e-18 ? (wx * vx + wy * vy) / L2 : 0.0;
        t = std::max(0.0, std::min(1.0, t));
        return std::hypot(p.first - (a.first + t * vx),
                          p.second - (a.second + t * vy));
    };
    for (auto& l : labels) {
        l.bind_wire = -1;
        for (size_t wi = 0; wi < wires.size(); ++wi) {
            const Wire& w = wires[wi];
            bool on = false;
            for (size_t k = 1; k < w.pts.size() && !on; ++k)
                on = point_seg_dist(l.anchor, w.pts[k - 1], w.pts[k]) <= 1.0;
            if (!on) continue;
            l.bind_wire = int(wi);
            l.bind_frac = wire_frac_of(int(wi), l.anchor);
            break;
        }
    }
    dirty = true;
    return true;
}

// Remove every net label whose anchor no longer lies on a wire or a pin (e.g.
// after the wire it named was deleted). Called after any wire removal.
void Document::prune_orphan_labels() {
    for (int li = int(labels.size()) - 1; li >= 0; --li) {
        Pt a = labels[li].anchor;
        bool on_pin = false;
        for (const auto& c : circuit.comps) {
            auto pl = placements.find(c.ref);
            if (pl == placements.end()) continue;
            int np = int(pin_offsets(c.kind).size());
            for (int pi = 0; pi < np; ++pi) {
                Pt pw = pin_world(c, pl->second, pi);
                if (std::hypot(pw.first - a.first, pw.second - a.second) <=
                    kJoinTol) {
                    on_pin = true;
                    break;
                }
            }
            if (on_pin) break;
        }
        bool on_wire = false;
        for (const auto& w : wires)
            for (size_t k = 1; k < w.pts.size(); ++k)
                if (point_on_seg(a, w.pts[k - 1], w.pts[k], kJoinTol)) {
                    on_wire = true;
                    break;
                }
        if (!on_pin && !on_wire) labels.erase(labels.begin() + li);
    }
}

// ---------------------------------------------------------------------------
// net resolution
// ---------------------------------------------------------------------------
namespace {
// Is point q on segment ab (within tolerance)?
bool point_on_seg(Pt p, Pt a, Pt b, double tol) {
    double vx = b.first - a.first, vy = b.second - a.second;
    double wx = p.first - a.first, wy = p.second - a.second;
    double L2 = vx * vx + vy * vy;
    if (L2 < 1e-12) return std::hypot(wx, wy) <= tol;
    double t = (wx * vx + wy * vy) / L2;
    if (t < 0.0 || t > 1.0) return false;
    double px = a.first + t * vx, py = a.second + t * vy;
    return std::hypot(p.first - px, p.second - py) <= tol;
}
bool is_gnd_name(std::string s) {
    for (auto& ch : s) ch = char(std::tolower(ch));
    return s == "0" || s == "gnd" || s == "ground";
}
bool is_vdd_name(std::string s) {
    for (auto& ch : s) ch = char(std::tolower(ch));
    return s == "vdd" || s == "vcc" || s == "v+";
}
} // namespace

int NetMap::root_of_pin(int comp, int pin) const {
    for (size_t i = 0; i < pin_comp.size(); ++i)
        if (pin_comp[i] == comp && pin_index[i] == pin) return pin_root[i];
    return -1;
}

NetMap Document::net_map() const {
    NetMap nm;

    auto pin_pt = [&](int ci, int pi) {
        const auto& c = circuit.comps[ci];
        auto pl = placements.find(c.ref);
        double ox = pl == placements.end() ? 0.0 : pl->second.x;
        double oy = pl == placements.end() ? 0.0 : pl->second.y;
        int rot = pl == placements.end() ? 0 : pl->second.rot;
        bool fh = pl != placements.end() && pl->second.flip_h;
        bool fv = pl != placements.end() && pl->second.flip_v;
        Pt p = electrical_pin_offsets(c.kind)[pi];
        if (fh) p.first = -p.first;
        if (fv) p.second = -p.second;
        Pt rp = rotate_pt(p, rot);
        return Pt{ox + rp.first, oy + rp.second};
    };

    // Record every *electrical* pin. Cosmetic notation has visual/wireable
    // connection points but is deliberately absent from the netlist.
    for (size_t ci = 0; ci < circuit.comps.size(); ++ci) {
        int np = int(electrical_pin_offsets(circuit.comps[ci].kind).size());
        for (int pi = 0; pi < np; ++pi) {
            nm.pin_comp.push_back(int(ci));
            nm.pin_index.push_back(pi);
        }
    }

    // Flat point list: [0 .. nPins) pins, then wire pts, then label anchors.
    // A wire's first/last point is *resolved from its endpoint binding* --
    // a Pin-bound end follows the pin's current world position, so the
    // connectivity graph stays correct even before sync_wire_endpoints()
    // has physically moved the stored coordinate.
    std::vector<Pt> pts;
    for (size_t i = 0; i < nm.pin_comp.size(); ++i)
        pts.push_back(pin_pt(nm.pin_comp[i], nm.pin_index[i]));
    size_t wire_base = pts.size();
    for (const auto& w : wires) {
        for (size_t k = 0; k < w.pts.size(); ++k) {
            if (k == 0) pts.push_back(wire_end_pt(w, true));
            else if (k + 1 == w.pts.size()) pts.push_back(wire_end_pt(w, false));
            else pts.push_back(w.pts[k]);
        }
    }
    size_t label_base = pts.size();
    for (const auto& l : labels) pts.push_back(l.anchor);

    int n = int(pts.size());
    UnionFind uf(n);

    // Points of one wire are connected through the wire.
    {
        size_t idx = wire_base;
        for (const auto& w : wires) {
            for (size_t k = 1; k < w.pts.size(); ++k)
                uf.join(int(idx), int(idx + k));
            idx += w.pts.size();
        }
    }

    // Coincident points join. Use a spatial hash keyed at the join tolerance so
    // this is near-linear instead of O(n^2) (which dominated large schematics:
    // ~20 ms per net_map at 800 components, recomputed after every edit).
    auto cell_key = [](long long cx, long long cy) -> long long {
        return (cx << 32) ^ (cy & 0xffffffffLL);
    };
    auto key_of = [](double v) -> long long {
        return (long long)std::floor(v / kJoinTol);
    };
    {
        std::unordered_map<long long, std::vector<int>> buckets;
        buckets.reserve(n * 2);
        for (int i = 0; i < n; ++i)
            buckets[cell_key(key_of(pts[i].first), key_of(pts[i].second))]
                .push_back(i);
        for (int i = 0; i < n; ++i) {
            long long cx = key_of(pts[i].first), cy = key_of(pts[i].second);
            for (long long dx = -1; dx <= 1; ++dx)
                for (long long dy = -1; dy <= 1; ++dy) {
                    auto it = buckets.find(cell_key(cx + dx, cy + dy));
                    if (it == buckets.end()) continue;
                    for (int j : it->second) {
                        if (j <= i) continue;
                        double ddx = pts[i].first - pts[j].first;
                        double ddy = pts[i].second - pts[j].second;
                        if (ddx * ddx + ddy * ddy <= kJoinTol * kJoinTol)
                            uf.join(i, j);
                    }
                }
        }
    }

    // A point lying on a wire segment joins that wire. This covers pins,
    // label anchors, and *wire endpoints* -- so a wire drawn into the middle
    // of another (a T-junction) merges the two nets. An interior vertex where
    // two wires merely cross is deliberately not attached: crossing wires are
    // different nets unless one of them actually terminates there. Segments
    // are bucketed by their bounding cells (all axis-aligned) so the test is
    // near-linear rather than points x segments.
    {
        std::vector<std::pair<size_t, size_t>> spans;
        size_t idx = wire_base;
        for (const auto& w : wires) {
            spans.push_back({idx, w.pts.size()});
            idx += w.pts.size();
        }
        struct SegRef { int a, b; };  // global point indices
        std::unordered_map<long long, std::vector<SegRef>> segb;
        for (const auto& sp : spans)
            for (size_t k = 1; k < sp.second; ++k) {
                int a = int(sp.first + k - 1), b = int(sp.first + k);
                long long x0 = key_of(std::min(pts[a].first, pts[b].first));
                long long x1 = key_of(std::max(pts[a].first, pts[b].first));
                long long y0 = key_of(std::min(pts[a].second, pts[b].second));
                long long y1 = key_of(std::max(pts[a].second, pts[b].second));
                for (long long cx = x0; cx <= x1; ++cx)
                    for (long long cy = y0; cy <= y1; ++cy)
                        segb[cell_key(cx, cy)].push_back({a, b});
            }
        auto attach_point = [&](int pi) {
            auto it = segb.find(cell_key(key_of(pts[pi].first),
                                         key_of(pts[pi].second)));
            if (it == segb.end()) return;
            for (const auto& s : it->second)
                if (point_on_seg(pts[pi], pts[s.a], pts[s.b], kJoinTol)) {
                    uf.join(pi, s.a);
                    uf.join(pi, s.b);
                }
        };
        for (size_t i = 0; i < nm.pin_comp.size(); ++i) attach_point(int(i));
        for (size_t k = 0; k < labels.size(); ++k)
            attach_point(int(label_base + k));
        for (size_t wi = 0; wi < wires.size(); ++wi) {
            const size_t base = spans[wi].first;
            if (wires[wi].pts.size() < 2) continue;
            // Only the two polyline ends can make a T. Interior vertices are
            // bends or visual crossing points, not connections.
            attach_point(int(base));
            attach_point(int(base + wires[wi].pts.size() - 1));
        }
    }

    nm.pin_root.resize(nm.pin_comp.size(), -1);
    for (size_t i = 0; i < nm.pin_comp.size(); ++i)
        nm.pin_root[i] = uf.find(int(i));
    nm.wire_root.resize(wires.size(), -1);
    {
        size_t idx = wire_base;
        for (size_t i = 0; i < wires.size(); ++i) {
            nm.wire_root[i] = uf.find(int(idx));
            idx += wires[i].pts.size();
        }
    }

    // Collect roots.
    std::vector<int> roots;
    for (int i = 0; i < n; ++i) {
        int r = uf.find(i);
        if (std::find(roots.begin(), roots.end(), r) == roots.end())
            roots.push_back(r);
    }

    // Naming: ground wins, then VDD, then the first user label on the net.
    for (int r : roots) {
        std::string name;
        for (size_t i = 0; i < nm.pin_comp.size(); ++i) {
            if (nm.pin_root[i] != r) continue;
            auto k = circuit.comps[nm.pin_comp[i]].kind;
            if (k == syms::Kind::GND) { name = "0"; break; }
            if (k == syms::Kind::VDD) { name = "VDD"; break; }
        }
        if (name.empty()) {
            // Priority: a GND-style label ("0", "gnd", "ground") wins over
            // anything else, then a VDD-style label ("VDD", "VCC"), then any
            // other user label. Earlier iterations might have set `name` to a
            // less-canonical label that happened to be on the wire first.
            if (name.empty() || (!is_gnd_name(name) && !is_vdd_name(name))) {
                for (size_t k = 0; k < labels.size(); ++k) {
                    if (uf.find(int(label_base + int(k))) != r) continue;
                    if (labels[k].name.empty()) continue;
                    if (is_gnd_name(labels[k].name)) {
                        name = "0";
                        break;
                    }
                    if (is_vdd_name(labels[k].name)) {
                        if (!is_gnd_name(name)) {
                            name = "VDD";
                            continue; // keep scanning: a GND label on this
                                     // same net would still win
                        }
                    }
                    if (name.empty()) {
                        name = labels[k].name;
                    }
                }
            }
        }
        nm.name[r] = name;
    }
    // Auto-name the still-unnamed nets, deterministically.
    int auto_n = 1;
    for (int r : roots) {
        if (!nm.name[r].empty()) continue;
        std::string name;
        do {
            name = "n" + std::to_string(auto_n++);
        } while (name == "0");
        nm.name[r] = name;
    }
    return nm;
}

syms::Circuit Document::resolved(std::string& err) const {
    err.clear();
    NetMap nm = net_map();

    syms::Circuit out = circuit;
    for (size_t i = 0; i < nm.pin_comp.size(); ++i) {
        auto& comp = out.comps[nm.pin_comp[i]];
        const int pin = nm.pin_index[i];
        // An explicit <pin name="..." net="..."/> from the XML netlist is the
        // electrical truth. Only legacy/geometry-only pins (empty node) fall
        // back to the visual wire topology.
        if (pin >= 0 && pin < int(comp.nodes.size()) &&
            !comp.nodes[pin].empty())
            continue;
        const std::string& name = nm.name[nm.pin_root[i]];
        comp.nodes[pin] = name;
    }

    // A wire bound at BOTH ends to pins whose declared nets DIFFER is a
    // contradiction in the sheet. Declared pins stay the electrical truth
    // (the drawn connection does not rewrite them -- that is the documented
    // contract, and rewriting is how terminal names used to leak into nets),
    // but staying SILENT once turned a mislabeled drain into a floating node
    // reading Id = 0 exactly. Resolution therefore succeeds and the
    // contradiction is reported as a warning the caller can surface, naming
    // the wire, both pins and both nets. Ground spellings (0/GND/ground)
    // are equivalents, not conflicts.
    resolve_warning.clear();
    {
        auto comp_index = [&](const std::string& ref) -> int {
            for (size_t i = 0; i < out.comps.size(); ++i)
                if (out.comps[i].ref == ref) return int(i);
            return -1;
        };
        for (const auto& w : wires) {
            if (resolve_warning_found) break;
            if (w.a.kind != WireEnd::Kind::Pin ||
                w.b.kind != WireEnd::Kind::Pin)
                continue;
            int ca = comp_index(w.a.ref), cb = comp_index(w.b.ref);
            if (ca < 0 || cb < 0) continue;
            if (w.a.pin < 0 || w.a.pin >= int(out.comps[ca].nodes.size()) ||
                w.b.pin < 0 || w.b.pin >= int(out.comps[cb].nodes.size()))
                continue;
            const std::string& na = out.comps[ca].nodes[w.a.pin];
            const std::string& nb = out.comps[cb].nodes[w.b.pin];
            if (na.empty() || nb.empty() || na == nb) continue;
            if (is_gnd_name(na) && is_gnd_name(nb)) continue;
            auto pin_label = [](const syms::Component& cc, int pi) {
                std::vector<std::string> pn = syms::pin_names(cc.kind);
                return pi >= 0 && pi < int(pn.size()) ? pn[pi]
                                                      : std::to_string(pi + 1);
            };
            resolve_warning =
                "wire '" + w.id + "' connects " + out.comps[ca].ref + "." +
                pin_label(out.comps[ca], w.a.pin) + " (net '" + na +
                "') and " + out.comps[cb].ref + "." + pin_label(out.comps[cb],
                                                                w.b.pin) +
                " (net '" + nb +
                "'): conflicting net labels -- the two pins solve as separate "
                "islands. Rename one pin's net to match the other, or delete "
                "the wire and redraw it.";
            resolve_warning_found = true;
        }
    }

    // Materialise mirror copies (scaled device parameters from their unit).
    try {
        syms::resolve_mirrors(out);
    } catch (const std::exception& e) {
        err = e.what();
        syms::Circuit empty;
        return empty;
    }

    // Duplicate references can't happen (next_ref), but validate anyway.
    if (!out.validate(err)) {
        syms::Circuit empty;
        return empty;
    }
    return out;
}

// ---------------------------------------------------------------------------
// wire endpoint bindings
// ---------------------------------------------------------------------------
namespace {
// Orthogonalise a polyline: replace every diagonal segment with two axis-
// aligned legs joined at a corner. Same rule as the canvas uses, so the
// model-level sync and the interactive drag agree.
//
// When `other_segs` (the segments of OTHER wires) is given, a corner choice
// that lands on another wire's middle is rejected: such a corner would read
// as a solder-dot T-junction the user never drew, and dragging a component
// through its wires would otherwise sprinkle stray dots (and near-connections)
// across the sheet. If both corners are unusable the diagonal is left as-is;
// the next drag of the same component re-resolves the shape.
void ortho_fix_pts(std::vector<Pt>& pts,
                   const std::vector<std::pair<Pt, Pt>>* other_segs = nullptr) {
    if (pts.size() < 2) return;
    std::vector<Pt> out;
    out.push_back(pts[0]);
    bool prev_h = false;
    auto eq = [](Pt a, Pt b) {
        return std::fabs(a.first - b.first) < 1e-9 &&
               std::fabs(a.second - b.second) < 1e-9;
    };
    // Does p lie strictly inside one of the other wires' segments? Endpoint
    // proximity is not a hit: two wires meeting at a point is a corner or a
    // join, not a stray T.
    auto seg_hits = [&](Pt p) {
        if (!other_segs) return false;
        for (const auto& s : *other_segs) {
            if (std::hypot(s.first.first - p.first, s.first.second - p.second) <= 1.0 ||
                std::hypot(s.second.first - p.first, s.second.second - p.second) <= 1.0)
                continue;
            double vx = s.second.first - s.first.first,
                   vy = s.second.second - s.first.second;
            double L2 = vx * vx + vy * vy;
            if (L2 < 1e-9) continue;
            double t = ((p.first - s.first.first) * vx +
                        (p.second - s.first.second) * vy) / L2;
            if (t <= 0.0 || t >= 1.0) continue;
            double px = s.first.first + t * vx, py = s.first.second + t * vy;
            if (std::hypot(p.first - px, p.second - py) <= 1.0) return true;
        }
        return false;
    };
    for (size_t i = 0; i + 1 < pts.size(); ++i) {
        Pt a = pts[i], b = pts[i + 1];
        bool horiz = std::fabs(b.second - a.second) < 1e-9;
        bool vert = std::fabs(b.first - a.first) < 1e-9;
        if (horiz || vert) {
            out.push_back(b);
            prev_h = horiz;
            continue;
        }
        Pt c1{b.first, a.second};
        Pt c2{a.first, b.second};
        Pt next = (i + 2 < pts.size()) ? pts[i + 2] : b;
        auto bad = [&](Pt c) {
            return eq(c, next) || eq(c, a) || eq(c, b) || seg_hits(c);
        };
        bool c1_bad = bad(c1), c2_bad = bad(c2);
        if (c1_bad && c2_bad) { out.push_back(b); prev_h = false; continue; }
        bool h_first = c2_bad ? true : (c1_bad ? false : !prev_h);
        Pt corner = h_first ? c1 : c2;
        if (!eq(out.back(), corner)) out.push_back(corner);
        out.push_back(b);
        prev_h = !h_first;
    }
    pts = std::move(out);
}
} // namespace

Pt Document::wire_end_pt(const Wire& w, bool start) const {
    const WireEnd& e = start ? w.a : w.b;
    if (e.kind == WireEnd::Kind::Pin) {
        const syms::Component* c = circuit.find(e.ref);
        auto pl = placements.find(e.ref);
        if (c && pl != placements.end())
            return pin_world(*c, pl->second, e.pin);
    }
    if (w.pts.empty()) return {0, 0};
    return start ? w.pts.front() : w.pts.back();
}

void Document::bind_wire_ends(Wire& w) const {
    if (w.pts.size() < 2) return;
    // Bind each end to a pin whose world position coincides with it.
    // A pin match wins over a free coordinate because it's the stronger
    // declaration of intent (the user drew from / to a pin).
    //
    // The tolerance is the *same* one the net merge uses (kJoinTol): anything
    // the resolver treats as touching a pin must also be bound to it, or a wire
    // that looks (and electrically is) connected to a pin stays put when the
    // component is dragged and the connection silently breaks.
    auto bind_one = [&](bool start) {
        WireEnd& cur = start ? w.a : w.b;
        // A declared pin end is intent, not a guess: the editor API's wire
        // op carries the ref/pin the caller named, and merged or loaded
        // wires carry their saved bindings. Keep those and snap the route's
        // endpoint onto the pin; only un-declared ends are guessed from
        // coordinates. (Re-binding a declared end by proximity used to drop
        // it whenever the coordinates lagged the pin, leaving the wire
        // electrically unconnected.)
        if (cur.kind == WireEnd::Kind::Pin) {
            const syms::Component* c = circuit.find(cur.ref);
            auto pl = c ? placements.find(cur.ref) : placements.end();
            if (!c || pl == placements.end() || cur.pin < 0 ||
                cur.pin >= int(pin_offsets(c->kind).size())) {
                WireEnd e;
                e.kind = WireEnd::Kind::Free;
                cur = e;
            } else {
                Pt pw = pin_world(*c, pl->second, cur.pin);
                if (start) w.pts.front() = pw;
                else w.pts.back() = pw;
            }
            return;
        }
        Pt p = start ? w.pts.front() : w.pts.back();
        for (const auto& c : circuit.comps) {
            auto pl = placements.find(c.ref);
            if (pl == placements.end()) continue;
            int np = int(pin_offsets(c.kind).size());
            for (int i = 0; i < np; ++i) {
                Pt pw = pin_world(c, pl->second, i);
                if (std::hypot(pw.first - p.first, pw.second - p.second) <=
                    kJoinTol) {
                    WireEnd e;
                    e.kind = WireEnd::Kind::Pin;
                    e.ref = c.ref;
                    e.pin = i;
                    if (start) w.a = e; else w.b = e;
                    return;
                }
            }
        }
        WireEnd e;
        e.kind = WireEnd::Kind::Free;
        if (start) w.a = e; else w.b = e;
    };
    bind_one(true);
    bind_one(false);
}

void Document::sync_wire_endpoints() {
    // Segments of every wire, tagged with their owner. The orthogonaliser
    // below avoids placing a corner on another wire's middle (that would
    // read as an un-drawn T-junction); only wires that actually grew a
    // diagonal leg pay for the filtered copy.
    struct OwnedSeg { Pt a, b; int owner; };
    std::vector<OwnedSeg> all_segs;
    for (size_t i = 0; i < wires.size(); ++i)
        for (size_t k = 1; k < wires[i].pts.size(); ++k)
            all_segs.push_back({wires[i].pts[k - 1], wires[i].pts[k], int(i)});

    for (size_t wi = 0; wi < wires.size(); ++wi) {
        Wire& w = wires[wi];
        if (w.pts.size() < 2) continue;
        // Interior pin points: a merged wire can pass through a pin between
        // its two ends. Move those waypoints with the component. A waypoint
        // that sits on a pin but has no binding yet (e.g. a file saved before
        // interior pin bindings existed) is captured the same way endpoints
        // are: within the net-merge tolerance, so this never invents a
        // connection the resolver would not already make.
        for (auto& pp : w.pin_points) {
            if (pp.waypoint < 0 || pp.waypoint >= int(w.waypoints.size()))
                continue;
            const syms::Component* c = circuit.find(pp.end.ref);
            auto pl = placements.find(pp.end.ref);
            if (!c || pl == placements.end()) {
                pp.waypoint = -1;
                continue;
            }
            w.waypoints[pp.waypoint] = pin_world(*c, pl->second, pp.end.pin);
        }
        for (int k = 0; k < int(w.waypoints.size()); ++k) {
            bool bound = false;
            for (const auto& pp : w.pin_points)
                if (pp.waypoint == k) { bound = true; break; }
            if (bound) continue;
            for (const auto& c : circuit.comps) {
                auto pl = placements.find(c.ref);
                if (pl == placements.end()) continue;
                int np = int(pin_offsets(c.kind).size());
                for (int pi = 0; pi < np; ++pi) {
                    Pt pw = pin_world(c, pl->second, pi);
                    if (std::hypot(pw.first - w.waypoints[k].first,
                                   pw.second - w.waypoints[k].second) <=
                        kJoinTol) {
                        Wire::PinPoint pp;
                        pp.waypoint = k;
                        pp.end.kind = WireEnd::Kind::Pin;
                        pp.end.ref = c.ref;
                        pp.end.pin = pi;
                        w.pin_points.push_back(pp);
                        bound = true;
                        break;
                    }
                }
                if (bound) break;
            }
        }
        w.pin_points.erase(
            std::remove_if(w.pin_points.begin(), w.pin_points.end(),
                           [](const Wire::PinPoint& pp) {
                               return pp.waypoint < 0 ||
                                      pp.end.kind != WireEnd::Kind::Pin;
                           }),
            w.pin_points.end());

        // Electrical capture: a *free* endpoint that has ended up on (or within
        // the merge tolerance of) a pin is made a pin end, so the next component
        // move carries the wire instead of leaving it behind. Already-bound ends
        // are left alone (their stored coordinate is stale by construction).
        // The tolerance is the net-merge one, so this can never introduce a
        // connection the resolver would not already make.
        auto capture = [&](bool start) {
            WireEnd& e = start ? w.a : w.b;
            if (e.kind == WireEnd::Kind::Pin) return;
            Pt p = start ? w.pts.front() : w.pts.back();
            for (const auto& c : circuit.comps) {
                auto pl = placements.find(c.ref);
                if (pl == placements.end()) continue;
                int np = int(pin_offsets(c.kind).size());
                for (int i = 0; i < np; ++i) {
                    Pt pw = pin_world(c, pl->second, i);
                    if (std::hypot(pw.first - p.first, pw.second - p.second) <=
                        kJoinTol) {
                        e.kind = WireEnd::Kind::Pin;
                        e.ref = c.ref;
                        e.pin = i;
                        return;
                    }
                }
            }
        };
        capture(true);
        capture(false);
        Pt a = wire_end_pt(w, true);
        Pt b = wire_end_pt(w, false);
        // Rebuild the polyline from the authored waypoints, never by mutating
        // the stored `pts`. This is what keeps a stretching route from
        // accumulating stale elbows: each move re-derives the geometry from
        // the pinned vertices (analog-canvas's stable-waypoint model).
        std::vector<Pt> rebuilt;
        rebuilt.push_back(a);
        for (const auto& wp : w.waypoints) rebuilt.push_back(wp);
        rebuilt.push_back(b);
        // The pinned waypoints must survive both the orthogonaliser and the
        // collinearity cleanup; remember them by coordinate.
        std::vector<Pt> pinned_pos;
        for (const auto& pp : w.pin_points)
            if (pp.waypoint >= 0 && pp.waypoint < int(w.waypoints.size()))
                pinned_pos.push_back(w.waypoints[pp.waypoint]);
        auto mark_pinned = [&](const std::vector<Pt>& pts) {
            std::vector<bool> mark(pts.size(), false);
            for (const auto& q : pinned_pos) {
                for (size_t i = 0; i < pts.size(); ++i) {
                    if (std::hypot(pts[i].first - q.first,
                                   pts[i].second - q.second) < 1e-6) {
                        mark[i] = true;
                        break;
                    }
                }
            }
            return mark;
        };
        // Orthogonalise the end legs (waypoints are grid points, so the
        // interior legs they form are usually already axis-aligned). A wire
        // that grew a diagonal leg gets the wire-aware corner placer: the
        // corner must not land on another wire's middle, or the drag leaves
        // a solder dot behind that the user never drew.
        bool has_diag = false;
        for (size_t k = 1; k < rebuilt.size() && !has_diag; ++k)
            if (!(std::fabs(rebuilt[k].first - rebuilt[k - 1].first) < 1e-9 ||
                  std::fabs(rebuilt[k].second - rebuilt[k - 1].second) < 1e-9))
                has_diag = true;
        std::vector<std::pair<Pt, Pt>> others;
        if (has_diag && !all_segs.empty()) {
            others.reserve(all_segs.size());
            for (const auto& s : all_segs)
                if (s.owner != int(wi)) others.push_back({s.a, s.b});
        }
        ortho_fix_pts(rebuilt, has_diag ? &others : nullptr);
        std::vector<bool> pinned = mark_pinned(rebuilt);
        // Drop bends that became collinear with their neighbours, except the
        // pins.
        if (rebuilt.size() >= 3) {
            std::vector<Pt> keep{rebuilt.front()};
            for (size_t i = 1; i + 1 < rebuilt.size(); ++i) {
                const Pt& p0 = keep.back();
                const Pt& p1 = rebuilt[i];
                const Pt& p2 = rebuilt[i + 1];
                bool collinear =
                    (std::fabs(p0.first - p1.first) < 1e-9 &&
                     std::fabs(p1.first - p2.first) < 1e-9) ||
                    (std::fabs(p0.second - p1.second) < 1e-9 &&
                     std::fabs(p1.second - p2.second) < 1e-9);
                if (!collinear || pinned[i]) keep.push_back(p1);
            }
            keep.push_back(rebuilt.back());
            rebuilt = std::move(keep);
        }
        w.pts = std::move(rebuilt);
    }
}

void Document::remap_pin_points(Wire& w,
                                const std::vector<Pt>& old_waypoints) {
    for (auto& pp : w.pin_points) {
        if (pp.waypoint < 0 || pp.waypoint >= int(old_waypoints.size())) {
            pp.waypoint = -1;
            continue;
        }
        Pt q = old_waypoints[pp.waypoint];
        int best = -1;
        double bd = kJoinTol;
        for (size_t k = 0; k < w.waypoints.size(); ++k) {
            double d = std::hypot(w.waypoints[k].first - q.first,
                                  w.waypoints[k].second - q.second);
            if (d <= bd) {
                bd = d;
                best = int(k);
            }
        }
        pp.waypoint = best;
    }
    w.pin_points.erase(
        std::remove_if(w.pin_points.begin(), w.pin_points.end(),
                       [](const Wire::PinPoint& pp) {
                           return pp.waypoint < 0 ||
                                  pp.end.kind != WireEnd::Kind::Pin;
                       }),
        w.pin_points.end());
}

void Document::escape_pin_ends(Wire& w) {
    if (w.pts.size() < 2) return;
    // analog-canvas: the outward axis is *advisory*. A wire may reach a pin
    // from any direction -- "reaching a downward pin from the side is an
    // ordinary drawing". So we do NOT force a lead along the pin axis. The
    // only thing we keep is idempotency: if the wire already has a short
    // on-axis lead vertex (e.g. from an older file), snap it to the pin so a
    // drag does not accumulate vertices. No new vertices are ever inserted.
    auto do_end = [&](bool start) {
        const WireEnd& e = start ? w.a : w.b;
        if (e.kind != WireEnd::Kind::Pin) return;
        const syms::Component* c = circuit.find(e.ref);
        auto pl = placements.find(e.ref);
        if (!c || pl == placements.end()) return;
        Pt dir = pin_outward(*c, pl->second, e.pin);
        if (dir.first == 0 && dir.second == 0) return;
        Pt pin = pin_world(*c, pl->second, e.pin);
        size_t ni = start ? 1 : w.pts.size() - 2;
        Pt next = w.pts[ni];
        double perp = (next.first - pin.first) * (-dir.second) +
                      (next.second - pin.second) * dir.first;
        double along = (next.first - pin.first) * dir.first +
                       (next.second - pin.second) * dir.second;
        // Only normalise an existing on-axis lead vertex; leave off-axis
        // neighbours exactly as drawn (the orthogonaliser handles diagonals).
        if (std::fabs(perp) < 1e-6 && along > 1e-6 && along <= 20.0) {
            Pt lead_pt{pin.first + dir.first * 10.0,
                       pin.second + dir.second * 10.0};
            w.pts[ni] = lead_pt;
        }
    };
    do_end(true);
    do_end(false);
}

// ---------------------------------------------------------------------------
// interactive net helpers
// ---------------------------------------------------------------------------
namespace {
double pt_dist(Pt a, Pt b) {
    return std::hypot(a.first - b.first, a.second - b.second);
}
// Nearest point to `q` on segment ab.
Pt nearest_on_seg(Pt q, Pt a, Pt b) {
    double vx = b.first - a.first, vy = b.second - a.second;
    double wx = q.first - a.first, wy = q.second - a.second;
    double L2 = vx * vx + vy * vy;
    if (L2 < 1e-12) return a;
    double t = (wx * vx + wy * vy) / L2;
    t = std::max(0.0, std::min(1.0, t));
    return {a.first + t * vx, a.second + t * vy};
}
} // namespace

std::string Document::net_name_of_wire(int wire_index) const {
    if (wire_index < 0 || wire_index >= int(wires.size())) return std::string();
    NetMap nm = net_map();
    int r = nm.wire_root[wire_index];
    auto it = nm.name.find(r);
    return it == nm.name.end() ? std::string() : it->second;
}

std::string Document::net_name_of_pin(const std::string& ref, int pin) const {
    int ci = -1;
    for (size_t i = 0; i < circuit.comps.size(); ++i)
        if (circuit.comps[i].ref == ref) { ci = int(i); break; }
    if (ci < 0) return std::string();
    NetMap nm = net_map();
    int r = nm.root_of_pin(ci, pin);
    auto it = nm.name.find(r);
    return it == nm.name.end() ? std::string() : it->second;
}

Pt Document::net_anchor_near(const std::string& ref, int pin, Pt near) const {
    // The anchor for a pin is simply the pin's world position; snap it onto the
    // nearest point of any wire on the same net, if such a wire exists.
    int ci = -1;
    for (size_t i = 0; i < circuit.comps.size(); ++i)
        if (circuit.comps[i].ref == ref) { ci = int(i); break; }
    if (ci < 0) return near;
    Pt pin_world;
    {
        const auto& c = circuit.comps[ci];
        auto pl = placements.find(c.ref);
        double ox = pl == placements.end() ? 0.0 : pl->second.x;
        double oy = pl == placements.end() ? 0.0 : pl->second.y;
        int rot = pl == placements.end() ? 0 : pl->second.rot;
        bool fh = pl != placements.end() && pl->second.flip_h;
        bool fv = pl != placements.end() && pl->second.flip_v;
        Pt p = pin_offsets(c.kind)[pin];
        if (fh) p.first = -p.first;
        if (fv) p.second = -p.second;
        Pt rp = rotate_pt(p, rot);
        pin_world = {ox + rp.first, oy + rp.second};
    }
    NetMap nm = net_map();
    int r = nm.root_of_pin(ci, pin);
    if (r < 0) return pin_world;
    Pt best = pin_world;
    double bestd = 1e300;
    for (size_t wi = 0; wi < wires.size(); ++wi) {
        if (nm.wire_root[wi] != r) continue;
        Pt q = net_anchor_near_wire(int(wi), pin_world);
        double d = pt_dist(q, pin_world);
        if (d < bestd) { bestd = d; best = q; }
    }
    (void)near;
    return best;
}

Pt Document::net_anchor_near_wire(int wire_index, Pt near) const {
    if (wire_index < 0 || wire_index >= int(wires.size())) return near;
    const auto& w = wires[wire_index];
    Pt best = near;
    double bestd = 1e300;
    for (size_t k = 1; k < w.pts.size(); ++k) {
        Pt q = nearest_on_seg(near, w.pts[k - 1], w.pts[k]);
        double d = pt_dist(q, near);
        if (d < bestd) { bestd = d; best = q; }
    }
    return best;
}

// Point on wire `wi`'s polyline at arc-length fraction f (0..1).
Pt Document::wire_pt_at(int wi, double f) const {
    if (wi < 0 || wi >= int(wires.size())) return {0, 0};
    const auto& w = wires[wi];
    if (w.pts.size() < 2) return w.pts.empty() ? Pt{0, 0} : w.pts.front();
    double total = 0.0;
    for (size_t k = 1; k < w.pts.size(); ++k)
        total += std::hypot(w.pts[k].first - w.pts[k - 1].first,
                            w.pts[k].second - w.pts[k - 1].second);
    if (total <= 1e-9) return w.pts.front();
    double want = std::max(0.0, std::min(1.0, f)) * total;
    double acc = 0.0;
    for (size_t k = 1; k < w.pts.size(); ++k) {
        Pt a = w.pts[k - 1], b = w.pts[k];
        double seg = std::hypot(b.first - a.first, b.second - a.second);
        if (acc + seg >= want) {
            double t = seg > 0 ? (want - acc) / seg : 0.0;
            return {a.first + t * (b.first - a.first),
                    a.second + t * (b.second - a.second)};
        }
        acc += seg;
    }
    return w.pts.back();
}

// Arc-length fraction of point q along wire `wi`'s polyline (clamped 0..1) --
// the inverse of wire_pt_at, used to (re)bind a label to a wire.
double Document::wire_frac_of(int wi, Pt q) const {
    if (wi < 0 || wi >= int(wires.size())) return 0.0;
    const auto& w = wires[wi];
    if (w.pts.size() < 2) return 0.0;
    double total = 0.0;
    for (size_t k = 1; k < w.pts.size(); ++k)
        total += std::hypot(w.pts[k].first - w.pts[k - 1].first,
                            w.pts[k].second - w.pts[k - 1].second);
    if (total <= 1e-9) return 0.0;
    double acc = 0.0, best = 0.0, bestd = 1e300;
    for (size_t k = 1; k < w.pts.size(); ++k) {
        Pt a = w.pts[k - 1], b = w.pts[k];
        double seg = std::hypot(b.first - a.first, b.second - a.second);
        Pt n = nearest_on_seg(q, a, b);
        double d = pt_dist(n, q);
        if (d < bestd) {
            bestd = d;
            double t = seg > 0 ? pt_dist(n, a) / seg : 0.0;
            best = acc + t * seg;
        }
        acc += seg;
    }
    return std::max(0.0, std::min(1.0, best / total));
}

// Re-resolve every wire-bound label's anchor/display point from its wire. Call
// after any wire edit (drag, re-route, component move).
void Document::sync_label_anchors() {
    for (auto& l : labels) {
        if (l.bind_wire < 0 || l.bind_wire >= int(wires.size())) continue;
        Pt a = wire_pt_at(l.bind_wire, l.bind_frac);
        Pt d = {l.pt.first - l.anchor.first, l.pt.second - l.anchor.second};
        l.anchor = a;
        l.pt = {a.first + d.first, a.second + d.second};
    }
}

Pt Document::label_display_pt(int wire_index, Pt anchor, int name_len) const {
    // Decide the offset from the local wire direction: a label beside a
    // vertical wire (to the right), above a horizontal one, and up-right at a
    // corner. This keeps the text clear of the wire instead of straddling it.
    bool vertical = false, horizontal = false;
    if (wire_index >= 0 && wire_index < int(wires.size())) {
        const auto& w = wires[wire_index];
        for (size_t k = 1; k < w.pts.size(); ++k) {
            Pt a = w.pts[k - 1], b = w.pts[k];
            if (std::fabs(b.first - a.first) < 1e-6 &&
                std::fabs(b.second - a.second) > 1e-6)
                vertical = true;
            if (std::fabs(b.second - a.second) < 1e-6 &&
                std::fabs(b.first - a.first) > 1e-6)
                horizontal = true;
        }
    }
    // The renderer draws the text *centred* on `pt`, so compute the centre of
    // the box we want the text to occupy.
    const double fs = 9.0;                 // default label font size (pts)
    const double line_h = fs * 1.5;        // rough text line height
    const double text_w = std::max(1, name_len) * fs * 0.62; // rough width
    const double gap = 4.0;                // clearance from the wire
    if (vertical && !horizontal) {
        // to the right of the wire, vertically centred on the anchor
        return {anchor.first + gap + text_w / 2, anchor.second};
    }
    if (horizontal && !vertical) {
        // above the wire, horizontally centred on the anchor
        return {anchor.first, anchor.second - gap - line_h / 2};
    }
    // corner / mixed wire: up and to the right, clear of both segments
    return {anchor.first + gap + text_w / 2, anchor.second - gap - line_h / 2};
}

int Document::ensure_label_on_wire(int wire_index, Pt at) {
    if (wire_index < 0 || wire_index >= int(wires.size())) return -1;
    // Reuse a label already anchored on this net: find every wire sharing the
    // target net's union-find root, then scan labels for one whose anchor lies
    // on any of those wires.
    NetMap nm = net_map();
    int r = nm.wire_root[wire_index];
    for (size_t li = 0; li < labels.size(); ++li) {
        const Pt& a = labels[li].anchor;
        for (size_t wi = 0; wi < wires.size(); ++wi) {
            if (nm.wire_root[wi] != r) continue;
            for (size_t k = 1; k < wires[wi].pts.size(); ++k)
                if (point_on_seg(a, wires[wi].pts[k - 1], wires[wi].pts[k],
                                 kJoinTol)) {
                    return int(li);
                }
        }
    }
    const auto& w = wires[wire_index];
    if (w.pts.size() < 2) return -1;
    NetLabel l;
    l.anchor = net_anchor_near_wire(wire_index, at);
    // Bind the label to this wire so it follows drags / re-routes.
    l.bind_wire = wire_index;
    l.bind_frac = wire_frac_of(wire_index, l.anchor);
    // default display point: offset to the readable side of the wire
    l.pt = label_display_pt(wire_index, l.anchor, 4);
    l.name = ""; // unnamed until the user types one
    l.font_size = 9;
    l.rot = 0;
    labels.push_back(l);
    return int(labels.size()) - 1;
}

bool Document::label_attached(int label_index, const NetMap& nm) const {
    if (label_index < 0 || label_index >= int(labels.size())) return false;
    // A label is attached if its anchor coincides with (or lies on) some wire
    // or pin. Recomputed on demand from geometry.
    Pt a = labels[label_index].anchor;
    for (const auto& w : wires)
        for (size_t k = 1; k < w.pts.size(); ++k)
            if (point_on_seg(a, w.pts[k - 1], w.pts[k], kJoinTol)) return true;
    (void)nm;
    return false;
}

// ---------------------------------------------------------------------------
// serialization: canonical ENVLP XML (.envlp)
//
// The format deliberately has two independent sections:
//
//   <netlist>    electrical truth: components, pin->net, models, analyses
//   <schematic>  visual only: placements, wire polylines, labels, junction dots
//
// A missing or stale <schematic> never changes the analysis. Wires are routes,
// not connections; the <pin net="..."> attributes are authoritative.
// ---------------------------------------------------------------------------
namespace {

std::string xml_escape(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 16);
    for (char c : s) {
        switch (c) {
            case '&': o += "&amp;"; break;
            case '<': o += "&lt;"; break;
            case '>': o += "&gt;"; break;
            case '"': o += "&quot;"; break;
            case '\'': o += "&apos;"; break;
            default: o += c; break;
        }
    }
    return o;
}

std::string xml_unescape(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (s[i] != '&') { o += s[i++]; continue; }
        size_t semi = s.find(';', i + 1);
        if (semi == std::string::npos) { o += s[i++]; continue; }
        std::string ent = s.substr(i + 1, semi - i - 1);
        if (ent == "amp") o += '&';
        else if (ent == "lt") o += '<';
        else if (ent == "gt") o += '>';
        else if (ent == "quot") o += '"';
        else if (ent == "apos") o += '\'';
        else if (!ent.empty() && ent[0] == '#') {
            long code = 0;
            try {
                if (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X'))
                    code = std::strtol(ent.c_str() + 2, nullptr, 16);
                else
                    code = std::strtol(ent.c_str() + 1, nullptr, 10);
            } catch (...) {
                code = 0;
            }
            if (code > 0 && code < 0x80) o += char(code);
            else o += '?';
        } else {
            o += s.substr(i, semi - i + 1);
        }
        i = semi + 1;
    }
    return o;
}

struct XmlNode {
    std::string name;
    std::map<std::string, std::string> attrs;
    std::string text;
    std::vector<XmlNode> children;
    int line = 0;

    const XmlNode* child(const std::string& n) const {
        for (const auto& c : children)
            if (c.name == n) return &c;
        return nullptr;
    }
    std::string attr(const std::string& n,
                     const std::string& fallback = "") const {
        auto it = attrs.find(n);
        return it == attrs.end() ? fallback : it->second;
    }
};

class XmlParser {
public:
    explicit XmlParser(std::string s) : s_(std::move(s)) {}

    bool parse(XmlNode& root, std::string& err) {
        skip_ws();
        while (p_ < s_.size()) {
            if (starts("<!--")) {
                if (!skip_comment()) return fail(err, "unterminated comment");
                skip_ws();
            } else if (starts("<?")) {
                if (!skip_until("?>")) return fail(err, "unterminated processing instruction");
                skip_ws();
            } else if (starts("<!DOCTYPE")) {
                if (!skip_until(">")) return fail(err, "unterminated DOCTYPE");
                skip_ws();
            } else {
                break;
            }
        }
        if (!parse_element(root, err)) return false;
        skip_ws();
        if (p_ != s_.size()) return fail(err, "text after the root element");
        return true;
    }

private:
    std::string s_;
    size_t p_ = 0;
    int line_ = 1;

    bool starts(const char* t) const {
        size_t n = std::char_traits<char>::length(t);
        return s_.compare(p_, n, t) == 0;
    }
    void adv(size_t n) {
        for (size_t k = 0; k < n && p_ < s_.size(); ++k) {
            if (s_[p_] == '\n') ++line_;
            ++p_;
        }
    }
    void skip_ws() {
        while (p_ < s_.size() && std::isspace((unsigned char)s_[p_])) adv(1);
    }
    bool skip_comment() {
        size_t e = s_.find("-->", p_ + 4);
        if (e == std::string::npos) return false;
        adv(e + 3 - p_);
        return true;
    }
    bool skip_until(const char* end) {
        size_t e = s_.find(end, p_);
        if (e == std::string::npos) return false;
        adv(e + std::char_traits<char>::length(end) - p_);
        return true;
    }
    bool fail(std::string& err, const std::string& msg) {
        err = "XML line " + std::to_string(line_) + ": " + msg;
        return false;
    }
    bool name(std::string& out) {
        if (p_ >= s_.size()) return false;
        size_t b = p_;
        while (p_ < s_.size()) {
            unsigned char c = (unsigned char)s_[p_];
            if (!(std::isalnum(c) || c == '_' || c == '-' || c == '.' ||
                  c == ':'))
                break;
            adv(1);
        }
        out = s_.substr(b, p_ - b);
        return !out.empty();
    }
    bool quoted(std::string& out) {
        if (p_ >= s_.size() || (s_[p_] != '"' && s_[p_] != '\'')) return false;
        char q = s_[p_++];
        std::string raw;
        while (p_ < s_.size() && s_[p_] != q) {
            raw += s_[p_++];
            if (raw.back() == '\n') ++line_;
        }
        if (p_ >= s_.size()) return false;
        ++p_; // closing quote
        out = xml_unescape(raw);
        return true;
    }
    bool parse_element(XmlNode& n, std::string& err) {
        skip_ws();
        if (p_ >= s_.size() || s_[p_] != '<') return fail(err, "expected '<'");
        n.line = line_;
        adv(1);
        if (p_ < s_.size() && s_[p_] == '/') return fail(err, "unexpected closing tag");
        if (!name(n.name)) return fail(err, "missing element name");
        for (;;) {
            skip_ws();
            if (starts("/>")) { adv(2); return true; }
            if (p_ < s_.size() && s_[p_] == '>') { adv(1); break; }
            std::string a;
            if (!name(a)) return fail(err, "bad attribute in <" + n.name + ">");
            skip_ws();
            if (p_ >= s_.size() || s_[p_] != '=') return fail(err, "missing '=' after " + a);
            adv(1);
            skip_ws();
            std::string v;
            if (!quoted(v)) return fail(err, "missing quoted value for " + a);
            n.attrs[a] = v;
        }
        while (p_ < s_.size()) {
            if (starts("</")) {
                adv(2);
                std::string close;
                if (!name(close)) return fail(err, "bad closing tag");
                skip_ws();
                if (p_ >= s_.size() || s_[p_] != '>')
                    return fail(err, "unterminated closing tag");
                adv(1);
                if (close != n.name)
                    return fail(err, "</" + close + "> closes <" + n.name + ">");
                return true;
            }
            if (starts("<!--")) {
                if (!skip_comment()) return fail(err, "unterminated comment");
                continue;
            }
            if (starts("<![CDATA[")) {
                size_t b = p_ + 9;
                size_t e = s_.find("]]>", b);
                if (e == std::string::npos) return fail(err, "unterminated CDATA");
                n.text += s_.substr(b, e - b);
                adv(e + 3 - p_);
                continue;
            }
            if (p_ < s_.size() && s_[p_] == '<') {
                XmlNode ch;
                if (!parse_element(ch, err)) return false;
                n.children.push_back(std::move(ch));
                continue;
            }
            size_t b = p_;
            while (p_ < s_.size() && s_[p_] != '<') adv(1);
            n.text += xml_unescape(s_.substr(b, p_ - b));
        }
        return fail(err, "unterminated <" + n.name + ">");
    }
};

bool xml_num(const XmlNode& n, const std::string& key, double& out,
             double fallback) {
    auto it = n.attrs.find(key);
    if (it == n.attrs.end() || it->second.empty()) { out = fallback; return true; }
    char* end = nullptr;
    double v = std::strtod(it->second.c_str(), &end);
    if (!end || *end != '\0') return false;
    out = v;
    return true;
}

bool xml_int(const XmlNode& n, const std::string& key, int& out, int fallback) {
    double v = fallback;
    if (!xml_num(n, key, v, fallback)) return false;
    out = int(v);
    return true;
}

std::string xml_bool(bool v) { return v ? "true" : "false"; }
bool parse_bool(const std::string& s, bool fallback) {
    if (s == "true" || s == "1" || s == "yes") return true;
    if (s == "false" || s == "0" || s == "no") return false;
    return fallback;
}

struct CardText {
    std::string kind, input, output, probe, title, port_p, port_n;
    double fs = 1.0, fe = 1e9, ctr = 10.0, pzr = 1000.0;
    int sweep = 0, points = 10, poleref = 0;
    bool prune = true, parallel = true, enabled = true, approx = true;
};

std::string card_unquote(std::istringstream& ls) {
    std::string s;
    ls >> std::ws;
    if (ls.peek() != '"') { ls >> s; return s; }
    ls.get();
    char c;
    while (ls.get(c) && c != '"') {
        if (c == '\\' && ls.peek() != EOF) ls.get(c);
        s += c;
    }
    return s;
}

bool parse_card_text(const std::string& line, CardText& c) {
    std::istringstream ls(line);
    std::string kw;
    ls >> kw;
    if (kw != "card") return false;
    c.kind = card_unquote(ls);
    c.input = card_unquote(ls);
    c.output = card_unquote(ls);
    c.probe = card_unquote(ls);
    int ty = 0, npts = 10, pr = 1, par = 1, en = 1, af = 1;
    if (!(ls >> c.fs >> c.fe >> ty >> npts >> pr >> par)) return false;
    // The old gm*ro field was removed from the middle of the record. Detect it
    // exactly as AnalysisPanel::deserialize does: the next token is quoted only
    // when the gm*ro field is absent.
    int x = 1;
    if (!(ls >> x)) return false;
    ls >> std::ws;
    if (ls.peek() == '"') {
        en = x;
    } else if (!(ls >> en)) {
        return false;
    }
    c.title = card_unquote(ls);
    if (!(ls >> af)) return false;
    c.sweep = ty;
    c.points = npts > 0 ? npts : 10;
    c.prune = pr != 0;
    c.parallel = par != 0;
    c.enabled = en != 0;
    c.approx = af != 0;
    ls >> std::ws;
    if (ls.peek() == '"') c.port_p = card_unquote(ls);
    ls >> std::ws;
    if (ls.peek() == '"') c.port_n = card_unquote(ls);
    ls >> std::ws;
    if (ls.peek() != EOF) {
        if (!(ls >> c.ctr >> c.pzr)) return true; // older truncated records
        if (c.ctr <= 1.0) c.ctr = 10.0;
        if (c.pzr <= 1.0) c.pzr = 1000.0;
        ls >> c.poleref;
    }
    if (c.title.empty()) c.title = c.kind;
    return true;
}

std::string card_line(const CardText& c) {
    auto q = [](const std::string& s) {
        std::string r = "\"";
        for (char ch : s) {
            if (ch == '"' || ch == '\\') r += '\\';
            r += ch;
        }
        r += '"';
        return r;
    };
    std::ostringstream o;
    o << "card " << q(c.kind) << " " << q(c.input) << " " << q(c.output)
      << " " << q(c.probe) << " " << c.fs << " " << c.fe << " " << c.sweep
      << " " << c.points << " " << (c.prune ? 1 : 0) << " "
      << (c.parallel ? 1 : 0) << " " << (c.enabled ? 1 : 0) << " "
      << q(c.title) << " " << (c.approx ? 1 : 0) << " " << q(c.port_p)
      << " " << q(c.port_n) << " " << c.ctr << " " << c.pzr << " "
      << c.poleref << "\n";
    return o.str();
}

std::string card_to_xml(const CardText& c, int indent) {
    std::string pad(size_t(indent), ' ');
    std::ostringstream o;
    o << pad << "<analysis kind=\"" << xml_escape(c.kind) << "\" input=\""
      << xml_escape(c.input) << "\" output=\"" << xml_escape(c.output)
      << "\" probe=\"" << xml_escape(c.probe) << "\" f-start=\"" << c.fs
      << "\" f-stop=\"" << c.fe << "\" sweep=\"" << c.sweep
      << "\" points=\"" << c.points << "\" prune=\"" << xml_bool(c.prune)
      << "\" parallel=\"" << xml_bool(c.parallel) << "\" enabled=\""
      << xml_bool(c.enabled) << "\" approx=\"" << xml_bool(c.approx)
      << "\" title=\"" << xml_escape(c.title) << "\" port-p=\""
      << xml_escape(c.port_p) << "\" port-n=\"" << xml_escape(c.port_n)
      << "\" component-threshold=\"" << c.ctr
      << "\" pole-zero-threshold=\"" << c.pzr << "\" pole-ref=\""
      << c.poleref << "\"/>\n";
    return o.str();
}

std::string card_from_xml(const XmlNode& n) {
    CardText c;
    c.kind = n.attr("kind", "Transfer function (H(s))");
    c.input = n.attr("input");
    c.output = n.attr("output");
    c.probe = n.attr("probe");
    c.title = n.attr("title", c.kind);
    c.port_p = n.attr("port-p");
    c.port_n = n.attr("port-n");
    xml_num(n, "f-start", c.fs, 1.0);
    xml_num(n, "f-stop", c.fe, 1e9);
    xml_int(n, "sweep", c.sweep, 0);
    xml_int(n, "points", c.points, 10);
    c.points = c.points > 0 ? c.points : 10;
    c.prune = parse_bool(n.attr("prune", "true"), true);
    c.parallel = parse_bool(n.attr("parallel", "true"), true);
    c.enabled = parse_bool(n.attr("enabled", "true"), true);
    c.approx = parse_bool(n.attr("approx", "true"), true);
    xml_num(n, "component-threshold", c.ctr, 10.0);
    xml_num(n, "pole-zero-threshold", c.pzr, 1000.0);
    xml_int(n, "pole-ref", c.poleref, 0);
    return card_line(c);
}

std::string fmt_num(double v) {
    std::ostringstream o;
    // Enough to round-trip normal component values and SI process settings
    // without turning 0.6 into 0.59999999999999998 in every hand-edited file.
    o << std::setprecision(12) << v;
    return o.str();
}

std::string xml_point(Pt p, int indent) {
    return std::string(size_t(indent), ' ') + "<point x=\"" + fmt_num(p.first) +
           "\" y=\"" + fmt_num(p.second) + "\"/>\n";
}

} // namespace

std::string Document::serialize() const {
    std::string resolve_err;
    syms::Circuit rc = resolved(resolve_err);
    if (rc.comps.size() != circuit.comps.size()) rc = circuit;

    auto net_of = [&](size_t ci, int pin) -> std::string {
        if (ci < rc.comps.size() && pin >= 0 &&
            pin < int(rc.comps[ci].nodes.size()))
            return rc.comps[ci].nodes[pin];
        if (ci < circuit.comps.size() && pin >= 0 &&
            pin < int(circuit.comps[ci].nodes.size()))
            return circuit.comps[ci].nodes[pin];
        return "";
    };

    std::ostringstream o;
    o << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    o << "<envlp version=\"2\">\n";
    o << "  <netlist>\n";

    o << "    <tech dc-mode=\"" << int(tech.dc_mode) << "\" vdd=\""
      << fmt_num(tech.vdd) << "\" vthn=\"" << fmt_num(tech.vthn)
      << "\" vthp=\"" << fmt_num(tech.vthp) << "\" is=\"" << fmt_num(tech.is)
      << "\" uncox=\"" << fmt_num(tech.uncox) << "\" upcox=\""
      << fmt_num(tech.upcox) << "\" assume-saturation=\""
      << xml_bool(tech.assume_saturation) << "\" include-clm=\""
      << xml_bool(tech.include_clm) << "\"/>\n";

    o << "    <request input=\"" << xml_escape(req.input_ref)
      << "\" output=\"" << xml_escape(req.output) << "\" f0=\""
      << fmt_num(req.f0_hz) << "\" f-start=\""
      << fmt_num(req.sweep.f_start_hz) << "\" f-stop=\""
      << fmt_num(req.sweep.f_stop_hz) << "\" sweep=\""
      << int(req.sweep.type) << "\" points=\""
      << req.sweep.points_per_interval << "\" prune=\""
      << xml_bool(req.prune) << "\" parallel=\"" << xml_bool(req.use_parallel)
      << "\" approx=\"" << xml_bool(req.approx_factor) << "\" pole-ref=\""
      << (req.pole_ref == syms::AnalysisRequest::PoleRef::UgBw ? 1 : 0)
      << "\" component-threshold=\"" << fmt_num(req.component_threshold_ratio)
      << "\" pole-zero-threshold=\"" << fmt_num(req.pole_zero_threshold_ratio)
      << "\" threshold-db=\"" << fmt_num(req.threshold_db)
      << "\" pole-zero-threshold-db=\""
      << fmt_num(req.pole_zero_threshold_db) << "\" global=\""
      << xml_bool(req.global_ref) << "\" normalize=\""
      << xml_bool(req.normalize) << "\"/>\n";

    o << "    <components>\n";
    for (size_t ci = 0; ci < circuit.comps.size(); ++ci) {
        const auto& c = circuit.comps[ci];
        o << "      <component id=\"" << xml_escape(c.ref) << "\" kind=\""
          << xml_escape(syms::kind_token(c.kind)) << "\" value=\""
          << xml_escape(c.value_text) << "\" size-db=\"" << c.size_db << "\"";
        if (syms::is_annotation(c.kind)) {
            o << " font-size=\"" << c.note_font_size << "\""
              << " bold=\"" << xml_bool(c.note_bold) << "\""
              << " italic=\"" << xml_bool(c.note_italic) << "\""
              << " underline=\"" << xml_bool(c.note_underline) << "\"";
            if (c.note_align != "cc")
                o << " text-align=\"" << xml_escape(c.note_align) << "\"";
        } else if (c.note_stroke != "#10141a") {
            // Electrical symbols carry one user ink colour (body + labels).
            o << " stroke=\"" << xml_escape(c.note_stroke) << "\"";
        }
        if (!c.show_ref) o << " show-ref=\"false\"";
        if (c.show_value) o << " show-value=\"true\"";
        if (c.ref_font_size != 16)
            o << " ref-font-size=\"" << c.ref_font_size << "\"";
        if (c.label_dx != 0.0 || c.label_dy != 0.0)
            o << " label-dx=\"" << fmt_num(c.label_dx)
              << "\" label-dy=\"" << fmt_num(c.label_dy) << "\"";
        if (c.value_dx != 0.0 || c.value_dy != 0.0)
            o << " value-dx=\"" << fmt_num(c.value_dx)
              << "\" value-dy=\"" << fmt_num(c.value_dy) << "\"";
        if (!c.poly_coeffs.empty()) {
            o << " poly=\"";
            for (size_t pi = 0; pi < c.poly_coeffs.size(); ++pi) {
                if (pi) o << ";";
                o << xml_escape(c.poly_coeffs[pi]);
            }
            o << "\"";
        }
        if (c.kind == syms::Kind::BSUM && c.sum_subtract_b)
            o << " subtract=\"true\"";
        if (syms::is_annotation(c.kind)) {
            if (c.note_stroke != "#10141a")
                o << " stroke=\"" << xml_escape(c.note_stroke) << "\"";
            if (c.note_fill != "#ffffff")
                o << " fill=\"" << xml_escape(c.note_fill) << "\"";
            if (c.note_filled) o << " filled=\"true\"";
            if (c.note_w != 44.0 || c.note_h != 32.0)
                o << " w=\"" << fmt_num(c.note_w) << "\" h=\""
                  << fmt_num(c.note_h) << "\"";
            if (c.note_opacity != 100)
                o << " opacity=\"" << c.note_opacity << "\"";
            if (c.note_layer != "foreground")
                o << " layer=\"" << xml_escape(c.note_layer) << "\"";
            if (c.note_order != 0)
                o << " order=\"" << c.note_order << "\"";
            if (!c.note_pts.empty()) {
                o << " points=\"";
                for (size_t pi = 0; pi < c.note_pts.size(); ++pi) {
                    if (pi) o << ";";
                    o << fmt_num(c.note_pts[pi].first) << ","
                      << fmt_num(c.note_pts[pi].second);
                }
                o << "\"";
            }
            if (c.kind == syms::Kind::ANNOT_ARROW) {
                if (c.note_arrow_start) o << " arrow-start=\"true\"";
                if (!c.note_arrow_end) o << " arrow-end=\"false\"";
            }
        }
        o << ">\n";
        auto pn = syms::pin_names(c.kind);
        for (size_t pi = 0; pi < pn.size(); ++pi)
            o << "        <pin name=\"" << xml_escape(pn[pi])
              << "\" net=\"" << xml_escape(net_of(ci, int(pi))) << "\"/>\n";
        if (syms::is_independent_source(c.kind))
            o << "        <source dc=\"" << xml_escape(c.dc_text)
              << "\" ac=\"" << xml_escape(c.ac_text) << "\"/>\n";
        std::set<std::string> pnames;
        for (const auto& kv : c.param_on) pnames.insert(kv.first);
        for (const auto& kv : c.param_text) pnames.insert(kv.first);
        for (const auto& kv : c.param_db) pnames.insert(kv.first);
        for (const auto& kv : c.param_show) pnames.insert(kv.first);
        for (const auto& p : pnames)
            o << "        <parameter name=\"" << xml_escape(p)
              << "\" enabled=\"" << xml_bool(c.param_enabled(p))
              << "\" value=\""
              << xml_escape(c.param_text.count(p) ? c.param_text.at(p)
                                                  : std::string())
              << "\" db=\"" << (c.param_db.count(p) ? c.param_db.at(p) : 0)
              << "\" show=\""
              << xml_bool(c.param_show.count(p) && c.param_show.at(p))
              << "\"/>\n";
        if (!c.mirror_ref.empty())
            o << "        <mirror ref=\"" << xml_escape(c.mirror_ref)
              << "\" mult=\"" << c.mirror_num() << "\" den=\""
              << c.mirror_dn() << "\"/>\n";
        for (const auto& lk : c.links)
            o << "        <link ref=\"" << xml_escape(lk) << "\"/>\n";
        o << "      </component>\n";
    }
    o << "    </components>\n";

    // Analyses are stored by the UI as canonical "card ..." lines. Expand them
    // into named XML fields, while preserving an unparseable line as a <card>.
    std::vector<std::string> card_lines;
    {
        std::istringstream in(analysis_cards);
        std::string line;
        while (std::getline(in, line))
            if (!line.empty()) card_lines.push_back(line);
    }
    if (card_lines.empty()) {
        o << "    <analyses/>\n";
    } else {
        o << "    <analyses>\n";
        for (const auto& line : card_lines) {
            CardText c;
            if (parse_card_text(line, c)) {
                o << card_to_xml(c, 6);
            } else {
                o << "      <card>" << xml_escape(line) << "</card>\n";
            }
        }
        o << "    </analyses>\n";
    }
    o << "  </netlist>\n";

    o << "  <schematic>\n";
    if (!placements.empty()) {
        o << "    <placements>\n";
        for (const auto& kv : placements) {
            const Placement& p = kv.second;
            o << "      <placement ref=\"" << xml_escape(kv.first)
              << "\" x=\"" << fmt_num(p.x) << "\" y=\"" << fmt_num(p.y)
              << "\" rot=\"" << p.rot << "\" flip-h=\"" << xml_bool(p.flip_h)
              << "\" flip-v=\"" << xml_bool(p.flip_v) << "\"/>\n";
        }
        o << "    </placements>\n";
    } else {
        o << "    <placements/>\n";
    }

    if (!wires.empty()) {
        o << "    <wires>\n";
        for (size_t wi = 0; wi < wires.size(); ++wi) {
            const Wire& w = wires[wi];
            std::string net;
            auto end_net = [&](const WireEnd& e) -> std::string {
                if (e.kind != WireEnd::Kind::Pin) return "";
                for (size_t ci = 0; ci < circuit.comps.size(); ++ci)
                    if (circuit.comps[ci].ref == e.ref)
                        return net_of(ci, e.pin);
                return "";
            };
            net = end_net(w.a);
            if (net.empty()) net = end_net(w.b);
            if (net.empty()) net = net_name_of_wire(int(wi));
            std::string id = w.id.empty() ? ("w" + std::to_string(wi + 1)) : w.id;
            o << "      <wire id=\"" << xml_escape(id) << "\" net=\""
              << xml_escape(net) << "\">\n";
            auto pin_name = [&](const WireEnd& e) -> std::string {
                for (const auto& c : circuit.comps)
                    if (c.ref == e.ref) {
                        auto names = syms::pin_names(c.kind);
                        if (e.pin >= 0 && e.pin < int(names.size()))
                            return names[e.pin];
                    }
                return std::to_string(e.pin);
            };
            auto emit_end = [&](const WireEnd& e, const char* tag, bool start) {
                if (e.kind == WireEnd::Kind::Pin)
                    o << "        <" << tag << " ref=\"" << xml_escape(e.ref)
                      << "\" pin=\"" << xml_escape(pin_name(e)) << "\"/>\n";
                else {
                    Pt p = w.pts.empty()
                               ? Pt{0, 0}
                               : (start ? w.pts.front() : w.pts.back());
                    o << "        <" << tag << " x=\"" << fmt_num(p.first)
                      << "\" y=\"" << fmt_num(p.second) << "\"/>\n";
                }
            };
            emit_end(w.a, "start", true);
            emit_end(w.b, "end", false);
            if (w.pts.size() > 2)
                for (size_t k = 1; k + 1 < w.pts.size(); ++k)
                    o << xml_point(w.pts[k], 8);
            for (const auto& wp : w.waypoints) {
                o << "        <waypoint x=\"" << fmt_num(wp.first)
                  << "\" y=\"" << fmt_num(wp.second) << "\"/>\n";
            }
            for (const auto& pp : w.pin_points) {
                if (pp.waypoint < 0 ||
                    pp.waypoint >= int(w.waypoints.size()))
                    continue;
                Pt q = w.waypoints[pp.waypoint];
                o << "        <pin-point ref=\"" << xml_escape(pp.end.ref)
                  << "\" pin=\"" << xml_escape(pin_name(pp.end))
                  << "\" x=\"" << fmt_num(q.first) << "\" y=\""
                  << fmt_num(q.second) << "\"/>\n";
            }
            o << "      </wire>\n";
        }
        o << "    </wires>\n";
    } else {
        o << "    <wires/>\n";
    }

    if (!labels.empty()) {
        o << "    <labels>\n";
        for (const auto& l : labels) {
            o << "      <label net=\"" << xml_escape(l.name) << "\" text=\""
              << xml_escape(l.name) << "\" x=\"" << fmt_num(l.anchor.first)
              << "\" y=\"" << fmt_num(l.anchor.second) << "\"";
            if (l.pt.first != l.anchor.first || l.pt.second != l.anchor.second)
                o << " text-x=\"" << fmt_num(l.pt.first) << "\" text-y=\""
                  << fmt_num(l.pt.second) << "\"";
            o << " font-size=\"" << l.font_size << "\" rotation=\"" << l.rot
              << "\"/>\n";
        }
        o << "    </labels>\n";
    } else {
        o << "    <labels/>\n";
    }
    o << "  </schematic>\n";
    o << "</envlp>\n";
    return o.str();
}

std::string Document::serialize_legacy() const {
    std::ostringstream o;
    o << "envlp 1\n";
    o << "req " << quote(req.input_ref) << " " << quote(req.output) << " "
      << req.sweep.f_start_hz << " " << req.sweep.f_stop_hz << " "
      << int(req.sweep.type) << " " << req.sweep.points_per_interval << " "
      << (req.prune ? 1 : 0) << " " << (req.use_parallel ? 1 : 0) << " "
      << (req.approx_factor ? 1 : 0)
      << "\n";
    // DC tech settings (large-signal model): mode, Vthn, Vthp, Is, uCox,
    // assume-saturation, supply. Absent in older files (defaults apply).
    o << "tech " << int(tech.dc_mode) << " " << tech.vthn << " " << tech.vthp
      << " " << tech.is << " " << tech.uncox << " " << tech.upcox << " "
      << (tech.assume_saturation ? 1 : 0) << " "
      << (tech.include_clm ? 1 : 0) << " " << tech.vdd << "\n";
    for (const auto& c : circuit.comps) {
        auto pl = placements.find(c.ref);
        double x = pl == placements.end() ? 0.0 : pl->second.x;
        double y = pl == placements.end() ? 0.0 : pl->second.y;
        int rot = pl == placements.end() ? 0 : pl->second.rot;
        int fh = pl != placements.end() && pl->second.flip_h ? 1 : 0;
        int fv = pl != placements.end() && pl->second.flip_v ? 1 : 0;
        o << "comp " << quote(c.ref) << " " << quote(syms::kind_token(c.kind))
          << " " << x << " " << y << " " << rot << " " << fh << " " << fv << " "
          << c.size_db << " " << quote(c.value_text);
        for (const auto& lk : c.links) o << " " << quote(lk);
        // Independent sources may carry non-default DC / AC values.
        if (syms::is_independent_source(c.kind)) {
            if (c.dc_text != "0" && !c.dc_text.empty())
                o << " dc=" << c.dc_text;
            if (c.ac_text != "1" && !c.ac_text.empty())
                o << " ac=" << c.ac_text;
        }
        if (c.label_dx != 0.0 || c.label_dy != 0.0)
            o << " label=" << c.label_dx << "," << c.label_dy;
        if (c.value_dx != 0.0 || c.value_dy != 0.0)
            o << " valuepos=" << c.value_dx << "," << c.value_dy;
        // Mirror copies carry "mirror=<unit> mult=<m>" after the links.
        if (!c.mirror_ref.empty())
            o << " mirror=" << c.mirror_ref << " mult=" << c.mirror_num()
              << " den=" << c.mirror_dn();
        if (c.show_value) o << " show-value=1";
        o << "\n";
        // Emit every parameter the user has touched (a parasitic toggle, an
        // estimate, or a size offset) -- not only the ones with a toggle, so a
        // plain parameter such as a transformer's Lp/Ls/k survives a round-trip.
        std::set<std::string> pnames;
        for (const auto& kv : c.param_on) pnames.insert(kv.first);
        for (const auto& kv : c.param_text) pnames.insert(kv.first);
        for (const auto& kv : c.param_db) pnames.insert(kv.first);
        for (const auto& kv : c.param_show) pnames.insert(kv.first);
        for (const auto& p : pnames)
            o << "param " << quote(c.ref) << " " << quote(p) << " "
              << (c.param_enabled(p) ? 1 : 0) << " "
              << quote(c.param_text.count(p) ? c.param_text.at(p)
                                             : std::string())
              << " " << (c.param_db.count(p) ? c.param_db.at(p) : 0)
              << " " << (c.param_show.count(p) && c.param_show.at(p) ? 1 : 0)
              << "\n";
    }
    for (const auto& w : wires) {
        // Format: "wire x,y x,y ... [a=<pin|free>] [b=<pin|free>]"
        // The endpoint binding is appended so reloading keeps the wire
        // attached to its pins. Older files without it deserialize as free
        // ends and are re-bound on load.
        o << "wire";
        for (auto& p : w.pts)
            o << " " << p.first << "," << p.second;
        auto emit_end = [&](const WireEnd& e) {
            if (e.kind == WireEnd::Kind::Pin)
                o << " pin:" << e.ref << ":" << e.pin;
            else
                o << " free";
        };
        emit_end(w.a);
        emit_end(w.b);
        // Authored interior waypoints (so a loaded route re-syncs from the
        // same pinned vertices). Omitted when there are none (a plain route).
        for (const auto& wp : w.waypoints)
            o << " wp=" << wp.first << "," << wp.second;
        // A merged wire can pass through a pin between its ends; remember
        // which waypoint that is so a component move keeps carrying the wire.
        for (const auto& pp : w.pin_points)
            if (pp.end.kind == WireEnd::Kind::Pin)
                o << " pinwp=" << pp.waypoint << ":" << pp.end.ref << ":"
                  << pp.end.pin;
        o << "\n";
    }
    for (const auto& l : labels) {
        // Format: "netlabel ax,ay [x,y] \"name\" [fs] [rot]"
        // The display point is omitted when equal to the anchor (typical case).
        o << "netlabel " << l.anchor.first << "," << l.anchor.second;
        if (l.pt.first != l.anchor.first || l.pt.second != l.anchor.second)
            o << " " << l.pt.first << "," << l.pt.second;
        o << " " << quote(l.name) << " " << l.font_size << " " << l.rot;
        if (l.bind_wire >= 0)
            o << " bind=" << l.bind_wire << ":" << l.bind_frac;
        o << "\n";
    }
    if (!analysis_cards.empty()) o << analysis_cards;
    return o.str();
}

namespace {

std::string canonical_card_kind(const std::string& k) {
    if (k == "TransferFunction") return "Transfer function (H(s))";
    if (k == "AC") return "AC (small-signal)";
    if (k == "DC") return "DC operating point";
    if (k == "PSRR") return "PSR / PSRR";
    if (k == "LoopGain") return "Loop gain (return ratio)";
    if (k == "ShortCircuitCurrent") return "Short-circuit current";
    if (k == "InputImpedance") return "Input impedance";
    if (k == "OutputImpedance") return "Output impedance";
    if (k == "Differential") return "Differential (Adm/Acm/CMRR)";
    return k;
}

int pin_index_named(syms::Kind k, const std::string& name) {
    auto names = syms::pin_names(k);
    for (size_t i = 0; i < names.size(); ++i)
        if (names[i] == name) return int(i);
    // Wire ends on notation connections are stored by numeric index, because
    // those pins have no electrical names.
    if (!name.empty()) {
        char* end = nullptr;
        long v = std::strtol(name.c_str(), &end, 10);
        if (end && *end == '\0' && v >= 0 &&
            v < long(pin_offsets(k).size()))
            return int(v);
    }
    return -1;
}

double node_num(const XmlNode& n, const std::string& key, double fallback) {
    double v = fallback;
    xml_num(n, key, v, fallback);
    return v;
}

bool deserialize_xml(Document& d, const XmlNode& root, std::string& err) {
    auto fail = [&](const std::string& m) {
        err = "line " + std::to_string(root.line) + ": " + m;
        return false;
    };
    if (root.name != "envlp" && root.name != "symcirc")
        return fail("root element must be <envlp>");
    const XmlNode* netlist = root.child("netlist");
    if (!netlist) return fail("missing <netlist> section");

    d.circuit.comps.clear();
    d.placements.clear();
    d.wires.clear();
    d.labels.clear();
    d.analysis_cards.clear();
    d.req = syms::AnalysisRequest{};

    if (const XmlNode* t = netlist->child("tech")) {
        int mode = 0;
        xml_int(*t, "dc-mode", mode, 0);
        d.tech.dc_mode = mode == 0 ? syms::DcMode::GmOverId
                                   : syms::DcMode::SquareLaw;
        d.tech.vdd = node_num(*t, "vdd", 5.0);
        d.tech.vthn = node_num(*t, "vthn", 0.6);
        d.tech.vthp = node_num(*t, "vthp", 0.6);
        d.tech.is = node_num(*t, "is", 1e-16);
        d.tech.uncox = node_num(*t, "uncox", 200e-6);
        d.tech.upcox = node_num(*t, "upcox", 100e-6);
        d.tech.assume_saturation = parse_bool(t->attr("assume-saturation", "true"), true);
        d.tech.include_clm = parse_bool(t->attr("include-clm", "false"), false);
    }
    if (const XmlNode* r = netlist->child("request")) {
        d.req.input_ref = r->attr("input");
        d.req.output = r->attr("output");
        d.req.f0_hz = node_num(*r, "f0", 1000.0);
        d.req.sweep.f_start_hz = node_num(*r, "f-start", 1.0);
        d.req.sweep.f_stop_hz = node_num(*r, "f-stop", 1e9);
        int ty = 0, npts = 10, poleref = 0;
        xml_int(*r, "sweep", ty, 0);
        xml_int(*r, "points", npts, 10);
        xml_int(*r, "pole-ref", poleref, 0);
        d.req.sweep.type = ty == 1 ? syms::SweepType::Octave
                                   : ty == 2 ? syms::SweepType::Linear
                                             : syms::SweepType::Decade;
        d.req.sweep.points_per_interval = npts > 0 ? npts : 10;
        d.req.prune = parse_bool(r->attr("prune", "true"), true);
        d.req.use_parallel = parse_bool(r->attr("parallel", "true"), true);
        d.req.approx_factor = parse_bool(r->attr("approx", "true"), true);
        d.req.pole_ref = poleref ? syms::AnalysisRequest::PoleRef::UgBw
                                 : syms::AnalysisRequest::PoleRef::Dominant;
        d.req.component_threshold_ratio = node_num(*r, "component-threshold", 10.0);
        d.req.pole_zero_threshold_ratio = node_num(*r, "pole-zero-threshold", 1000.0);
        d.req.threshold_db = node_num(*r, "threshold-db", 20.0);
        d.req.pole_zero_threshold_db = node_num(*r, "pole-zero-threshold-db", 60.0);
        d.req.global_ref = parse_bool(r->attr("global", "false"), false);
        d.req.normalize = parse_bool(r->attr("normalize", "true"), true);
    }

    const XmlNode* comps = netlist->child("components");
    if (comps) {
        for (const auto& x : comps->children) {
            if (x.name != "component") continue;
            syms::Kind kind;
            if (!syms::kind_from_token(x.attr("kind"), kind))
                return fail("unknown component kind " + x.attr("kind"));
            syms::Component c;
            c.ref = x.attr("id");
            c.kind = kind;
            c.value_text = x.attr("value");
            apply_passive_default(c);
            c.size_db = int(node_num(x, "size-db", 0.0));
            c.note_font_size = int(node_num(x, "font-size", 14.0));
            c.note_align = x.attr("text-align", "cc");
            c.note_bold = parse_bool(x.attr("bold", "false"), false);
            c.note_italic = parse_bool(x.attr("italic", "false"), false);
            c.note_underline = parse_bool(x.attr("underline", "false"), false);
            c.show_ref = parse_bool(x.attr("show-ref", "true"), true);
            c.show_value = parse_bool(x.attr("show-value", "false"), false);
            c.ref_font_size = int(node_num(x, "ref-font-size", 16.0));
            c.label_dx = node_num(x, "label-dx", 0.0);
            c.label_dy = node_num(x, "label-dy", 0.0);
            c.value_dx = node_num(x, "value-dx", 0.0);
            c.value_dy = node_num(x, "value-dy", 0.0);
            c.note_arrow_start =
                parse_bool(x.attr("arrow-start", "false"), false);
            c.note_arrow_end = parse_bool(x.attr("arrow-end", "true"), true);
            c.note_stroke = x.attr("stroke", "#10141a");
            c.note_fill = x.attr("fill", "#ffffff");
            c.note_filled = parse_bool(x.attr("filled", "false"), false);
            c.note_w = node_num(x, "w", 44.0);
            c.note_h = node_num(x, "h", 32.0);
            c.note_opacity = int(node_num(x, "opacity", 100.0));
            c.note_layer = x.attr("layer", "foreground");
            c.note_order = int(node_num(x, "order", 0.0));
            c.sum_subtract_b = parse_bool(x.attr("subtract", "false"), false);
            {
                const std::string raw = x.attr("poly");
                size_t start = 0;
                while (start < raw.size()) {
                    size_t semi = raw.find(';', start);
                    c.poly_coeffs.push_back(raw.substr(
                        start, semi == std::string::npos ? std::string::npos
                                                         : semi - start));
                    if (semi == std::string::npos) break;
                    start = semi + 1;
                }
            }
            {
                const std::string raw = x.attr("points");
                size_t start = 0;
                while (start < raw.size()) {
                    size_t semi = raw.find(';', start);
                    std::string item = raw.substr(start, semi == std::string::npos
                                                            ? std::string::npos
                                                            : semi - start);
                    size_t comma = item.find(',');
                    if (comma != std::string::npos) {
                        try {
                            c.note_pts.push_back(
                                {std::stod(item.substr(0, comma)),
                                 std::stod(item.substr(comma + 1))});
                        } catch (...) {
                        }
                    }
                    if (semi == std::string::npos) break;
                    start = semi + 1;
                }
            }
            c.nodes.assign(syms::pin_count(kind), "");
            for (const auto& ch : x.children) {
                if (ch.name == "pin") {
                    int pi = pin_index_named(kind, ch.attr("name"));
                    if (pi < 0)
                        return fail("component " + c.ref + " has unknown pin " +
                                    ch.attr("name"));
                    // Cosmetic notation has no electrical node slots; a
                    // stray <pin> line there is ignored rather than indexing
                    // past the empty node list.
                    if (pi >= int(c.nodes.size())) continue;
                    c.nodes[pi] = ch.attr("net");
                } else if (ch.name == "source") {
                    c.dc_text = ch.attr("dc", "0");
                    c.ac_text = ch.attr("ac", "1");
                } else if (ch.name == "parameter") {
                    std::string p = ch.attr("name");
                    if (p.empty()) continue;
                    c.param_on[p] = parse_bool(ch.attr("enabled", "true"), true);
                    c.param_text[p] = ch.attr("value");
                    c.param_db[p] = int(node_num(ch, "db", 0.0));
                    c.param_show[p] = parse_bool(ch.attr("show", "false"), false);
                } else if (ch.name == "mirror") {
                    c.mirror_ref = ch.attr("ref");
                    c.mirror_mult = int(node_num(ch, "mult", 1.0));
                    c.mirror_den = int(node_num(ch, "den", 1.0));
                    if (c.mirror_mult < 1) c.mirror_mult = 1;
                    if (c.mirror_den < 1) c.mirror_den = 1;
                } else if (ch.name == "link") {
                    c.links.push_back(ch.attr("ref"));
                }
            }
            if (c.ref.empty()) return fail("component without id");
            d.circuit.comps.push_back(c);
        }
    }

    if (const XmlNode* analyses = netlist->child("analyses")) {
        for (const auto& x : analyses->children) {
            if (x.name == "analysis") {
                CardText c;
                // Allow either the UI's display name or the enum-like token.
                c.kind = canonical_card_kind(x.attr("kind", "Transfer function (H(s))"));
                c.input = x.attr("input");
                c.output = x.attr("output");
                c.probe = x.attr("probe");
                c.title = x.attr("title", c.kind);
                c.port_p = x.attr("port-p");
                c.port_n = x.attr("port-n");
                c.fs = node_num(x, "f-start", 1.0);
                c.fe = node_num(x, "f-stop", 1e9);
                c.sweep = int(node_num(x, "sweep", 0.0));
                c.points = int(node_num(x, "points", 10.0));
                if (c.points <= 0) c.points = 10;
                c.prune = parse_bool(x.attr("prune", "true"), true);
                c.parallel = parse_bool(x.attr("parallel", "true"), true);
                c.enabled = parse_bool(x.attr("enabled", "true"), true);
                c.approx = parse_bool(x.attr("approx", "true"), true);
                c.ctr = node_num(x, "component-threshold", 10.0);
                c.pzr = node_num(x, "pole-zero-threshold", 1000.0);
                c.poleref = int(node_num(x, "pole-ref", 0.0));
                d.analysis_cards += card_line(c);
            } else if (x.name == "card") {
                std::string text = x.text;
                while (!text.empty() &&
                       std::isspace((unsigned char)text.back())) text.pop_back();
                size_t b = 0;
                while (b < text.size() &&
                       std::isspace((unsigned char)text[b])) ++b;
                text = text.substr(b);
                if (!text.empty()) d.analysis_cards += text + "\n";
            }
        }
    }

    if (const XmlNode* sch = root.child("schematic")) {
        if (const XmlNode* ps = sch->child("placements")) {
            for (const auto& x : ps->children) {
                if (x.name != "placement") continue;
                Placement p;
                p.x = node_num(x, "x", 0.0);
                p.y = node_num(x, "y", 0.0);
                p.rot = int(node_num(x, "rot", 0.0));
                p.flip_h = parse_bool(x.attr("flip-h", "false"), false);
                p.flip_v = parse_bool(x.attr("flip-v", "false"), false);
                d.placements[x.attr("ref")] = p;
            }
        }
        if (const XmlNode* ws = sch->child("wires")) {
            int auto_id = 1;
            for (const auto& x : ws->children) {
                if (x.name != "wire") continue;
                Wire w;
                w.id = x.attr("id");
                if (w.id.empty()) w.id = "w" + std::to_string(auto_id);
                auto get_pin = [&](const XmlNode* e, WireEnd& out, Pt& pt) -> bool {
                    if (!e) return false;
                    std::string ref = e->attr("ref");
                    if (!ref.empty()) {
                        const syms::Component* c = d.circuit.find(ref);
                        if (!c) return false;
                        int pi = pin_index_named(c->kind, e->attr("pin"));
                        if (pi < 0) return false;
                        out.kind = WireEnd::Kind::Pin;
                        out.ref = ref;
                        out.pin = pi;
                        auto pl = d.placements.find(ref);
                        if (pl != d.placements.end())
                            pt = pin_world(*c, pl->second, pi);
                        else
                            pt = {node_num(*e, "x", 0.0), node_num(*e, "y", 0.0)};
                        return true;
                    }
                    out.kind = WireEnd::Kind::Free;
                    pt = {node_num(*e, "x", 0.0), node_num(*e, "y", 0.0)};
                    return true;
                };
                const XmlNode* se = x.child("start");
                const XmlNode* ee = x.child("end");
                Pt start{0, 0}, end{0, 0};
                bool have_start = get_pin(se, w.a, start);
                bool have_end = get_pin(ee, w.b, end);
                std::vector<Pt> interior, waypoints;
                for (const auto& ch : x.children) {
                    if (ch.name == "point")
                        interior.push_back({node_num(ch, "x", 0.0),
                                            node_num(ch, "y", 0.0)});
                    else if (ch.name == "waypoint")
                        waypoints.push_back({node_num(ch, "x", 0.0),
                                             node_num(ch, "y", 0.0)});
                }
                if (have_start) w.pts.push_back(start);
                for (const auto& p : interior) w.pts.push_back(p);
                if (have_end) w.pts.push_back(end);
                if (w.pts.size() < 2) {
                    // Allow a compact "points only" wire: first/last are free
                    // endpoints and the rest are bends.
                    if (w.pts.size() == 1) w.pts.push_back(w.pts.front());
                    else continue;
                    w.a.kind = w.b.kind = WireEnd::Kind::Free;
                }
                if (waypoints.empty()) w.waypoints = interior;
                else w.waypoints = waypoints;
                for (const auto& ch : x.children) {
                    if (ch.name != "pin-point") continue;
                    Pt q{node_num(ch, "x", 0.0), node_num(ch, "y", 0.0)};
                    int best = -1;
                    double bd = std::numeric_limits<double>::infinity();
                    for (size_t k = 0; k < w.waypoints.size(); ++k) {
                        double dx = w.waypoints[k].first - q.first;
                        double dy = w.waypoints[k].second - q.second;
                        double dd = dx * dx + dy * dy;
                        if (dd < bd) { bd = dd; best = int(k); }
                    }
                    if (best >= 0) {
                        Wire::PinPoint pp;
                        pp.waypoint = best;
                        pp.end.kind = WireEnd::Kind::Pin;
                        pp.end.ref = ch.attr("ref");
                        const syms::Component* c = d.circuit.find(pp.end.ref);
                        if (c) pp.end.pin = pin_index_named(c->kind, ch.attr("pin"));
                        w.pin_points.push_back(pp);
                    }
                }
                d.wires.push_back(w);
                ++auto_id;
            }
        }
        if (const XmlNode* ls = sch->child("labels")) {
            for (const auto& x : ls->children) {
                if (x.name != "label") continue;
                NetLabel l;
                l.name = x.attr("text", x.attr("net"));
                l.anchor = {node_num(x, "x", 0.0), node_num(x, "y", 0.0)};
                l.pt = {node_num(x, "text-x", l.anchor.first),
                        node_num(x, "text-y", l.anchor.second)};
                l.font_size = int(node_num(x, "font-size", 9.0));
                if (l.font_size <= 0) l.font_size = 9;
                l.rot = int(node_num(x, "rotation", 0.0));
                for (size_t wi = 0; wi < d.wires.size(); ++wi) {
                    const auto& w = d.wires[wi];
                    for (size_t k = 1; k < w.pts.size(); ++k) {
                        if (point_on_seg(l.anchor, w.pts[k - 1], w.pts[k],
                                         kJoinTol)) {
                            l.bind_wire = int(wi);
                            l.bind_frac = d.wire_frac_of(int(wi), l.anchor);
                            break;
                        }
                    }
                    if (l.bind_wire >= 0) break;
                }
                d.labels.push_back(l);
            }
        }
    }

    // Geometry-only endpoints without a semantic binding are captured against
    // the pins, exactly like a legacy hand-written file.
    for (auto& w : d.wires) {
        if (w.a.kind != WireEnd::Kind::Pin || w.b.kind != WireEnd::Kind::Pin)
            d.bind_wire_ends(w);
    }

    d.dirty = false;
    return true;
}

// ---------------------------------------------------------------------------
// LTspice .asc import
//
// LTspice stores a sheet as a sequence of SYMBOL / WIRE / FLAG / SYMATTR
// records. Its coordinates are an integer grid (usually 16 units) with y
// growing downward, which matches ENVLP's canvas. The two symbol libraries do
// not use identical pin spans, so the importer places each part with the ENVLP
// orientation whose pin pattern best matches the LTspice pin pattern, then
// snaps wire endpoints from the LTspice pin coordinates onto the ENVLP pins.
// The drawn wire may therefore shorten or lengthen by a few pixels at a pin,
// while connectivity remains exact.
// ---------------------------------------------------------------------------

std::string asc_trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace((unsigned char)s[b])) ++b;
    while (e > b && std::isspace((unsigned char)s[e - 1])) --e;
    return s.substr(b, e - b);
}

std::string asc_lower(std::string s) {
    for (auto& ch : s) ch = char(std::tolower((unsigned char)ch));
    return s;
}

bool asc_starts_with(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() &&
           asc_lower(s.substr(0, prefix.size())) == asc_lower(prefix);
}

std::string asc_unquote(std::string s) {
    s = asc_trim(s);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"')
        s = s.substr(1, s.size() - 2);
    return s;
}

// The bare symbol name: drop the library path and the .asy suffix, exactly
// as the spec matcher sees it. Used for both matching and import notes.
std::string asc_base_name(const std::string& raw) {
    std::string n = asc_lower(asc_trim(raw));
    for (auto& ch : n)
        if (ch == '\\') ch = '/';
    const size_t slash = n.find_last_of('/');
    if (slash != std::string::npos) n = n.substr(slash + 1);
    if (n.size() > 4 && n.substr(n.size() - 4) == ".asy")
        n.resize(n.size() - 4);
    return n;
}

// LTspice's eight orientation transforms, with y pointing down. These are the
// official R/M pin transforms: M means rotate first, then mirror horizontally.
Pt asc_transform(Pt p, const std::string& orientation) {
    std::string o = asc_lower(asc_trim(orientation));
    if (o.empty()) return p;
    const bool mirror = o[0] == 'm';
    int rot = 0;
    try {
        rot = std::stoi(o.substr(1));
    } catch (...) {
        rot = 0;
    }
    rot = ((rot % 360) + 360) % 360;
    Pt r = p;
    switch (rot) {
        case 90:  r = {-p.second, p.first}; break;
        case 180: r = {-p.first, -p.second}; break;
        case 270: r = {p.second, -p.first}; break;
        default:  r = p; break;
    }
    if (mirror) r.first = -r.first;
    return r;
}

struct AscPinSpec {
    std::vector<Pt> pins;   // local pin coordinates, in ENVLP pin order
    std::vector<int> env;   // corresponding ENVLP pin indices
};

bool asc_symbol_spec(const std::string& raw_name, syms::Kind& kind,
                     AscPinSpec& spec) {
    std::string n = asc_base_name(raw_name);

    auto two = [&](Pt a, Pt b) {
        spec.pins = {a, b};
        spec.env = {0, 1};
    };

    if (n == "res" || n == "r") {
        kind = syms::Kind::R; two({16, 16}, {16, 96}); return true;
    }
    if (n == "res2") {
        kind = syms::Kind::R; two({16, 0}, {16, 64}); return true;
    }
    if (n == "cap" || n == "polcap" || n == "c") {
        kind = syms::Kind::C; two({16, 0}, {16, 64}); return true;
    }
    if (n == "ind" || n == "ind2" || n == "l") {
        kind = syms::Kind::L; two({16, 16}, {16, 96}); return true;
    }
    if (n == "voltage" || n == "v") {
        kind = syms::Kind::V; two({0, 16}, {0, 96}); return true;
    }
    if (n == "current" || n == "i") {
        kind = syms::Kind::I; two({0, 0}, {0, 80}); return true;
    }
    if (n == "diode" || n == "schottky" || n == "zener" ||
        n == "led" || n == "d") {
        kind = syms::Kind::D; two({16, 0}, {16, 64}); return true;
    }
    if (n == "nmos") {
        kind = syms::Kind::NMOS;
        spec.pins = {{48, 0}, {0, 80}, {48, 96}};
        spec.env = {0, 1, 2};
        return true;
    }
    if (n == "nmos4") {
        // The four-pin variant adds a bulk lead on the right; ENVLP has no
        // bulk pin, so its endpoints snap onto the source (the discrete
        // convention) further down.
        kind = syms::Kind::NMOS;
        spec.pins = {{48, 0}, {0, 80}, {48, 96}, {96, 48}};
        spec.env = {0, 1, 2};
        return true;
    }
    if (n == "pmos") {
        kind = syms::Kind::PMOS;
        spec.pins = {{48, 0}, {0, 80}, {48, 96}};
        spec.env = {0, 1, 2};
        return true;
    }
    if (n == "pmos4") {
        kind = syms::Kind::PMOS;
        spec.pins = {{48, 0}, {0, 80}, {48, 96}, {96, 48}};
        spec.env = {0, 1, 2};
        return true;
    }
    if (n == "npn" || n == "npn2" || n == "npn3") {
        kind = syms::Kind::NPN;
        spec.pins = {{64, 0}, {0, 48}, {64, 96}};
        spec.env = {0, 1, 2};
        return true;
    }
    if (n == "pnp" || n == "pnp2" || n == "pnp3") {
        kind = syms::Kind::PNP;
        spec.pins = {{64, 0}, {0, 48}, {64, 96}};
        spec.env = {0, 1, 2};
        return true;
    }
    if (n == "gnd") {
        kind = syms::Kind::GND;
        spec.pins = {{0, 0}};
        spec.env = {0};
        return true;
    }
    if (n == "vdd") {
        kind = syms::Kind::VDD;
        spec.pins = {{0, 0}};
        spec.env = {0};
        return true;
    }
    if (n == "opamp" || n == "opamp2" || n == "universalopamp2") {
        // ENVLP's op-amp exposes in+, in- and out; the supply pins have no
        // equivalent in the core model, so they are left disconnected.
        kind = syms::Kind::OPAMP;
        spec.pins = {{-32, 16}, {-32, -16}, {32, 0}};
        spec.env = {0, 1, 2};
        return true;
    }
    return false;
}

// Choose the ENVLP rotation/flip whose pin pattern most closely matches the
// LTspice pins. The placement origin is the centroid-aligned offset, not the
// LTspice symbol origin: the two symbol libraries draw their bodies around
// different local origins anyway.
Placement asc_best_placement(const AscPinSpec& spec, syms::Kind kind,
                             const std::vector<Pt>& lt_pins, double& out_err) {
    Placement best;
    out_err = std::numeric_limits<double>::max();
    if (lt_pins.empty() || spec.env.empty()) return best;

    Pt lt_c{0, 0};
    for (const auto& p : lt_pins) {
        lt_c.first += p.first;
        lt_c.second += p.second;
    }
    lt_c.first /= double(lt_pins.size());
    lt_c.second /= double(lt_pins.size());

    const auto offs = pin_offsets(kind);
    int best_flips = 99;
    for (int rot : {0, 90, 180, 270}) {
        for (int flips = 0; flips < 4; ++flips) {
            Placement pl;
            pl.rot = rot;
            pl.flip_h = (flips & 1) != 0;
            pl.flip_v = (flips & 2) != 0;
            std::vector<Pt> rel;
            Pt env_c{0, 0};
            bool ok = true;
            for (int pi : spec.env) {
                if (pi < 0 || pi >= int(offs.size())) { ok = false; break; }
                Pt q = transform_pt(offs[pi], pl);
                rel.push_back(q);
                env_c.first += q.first;
                env_c.second += q.second;
            }
            if (!ok || rel.empty()) continue;
            env_c.first /= double(rel.size());
            env_c.second /= double(rel.size());
            const double ox = lt_c.first - env_c.first;
            const double oy = lt_c.second - env_c.second;
            double err = 0.0;
            for (size_t i = 0; i < rel.size(); ++i) {
                const double dx = ox + rel[i].first - lt_pins[i].first;
                const double dy = oy + rel[i].second - lt_pins[i].second;
                err += dx * dx + dy * dy;
            }
            // Prefer the simpler orientation when the error is otherwise tied.
            const int flip_count = (pl.flip_h ? 1 : 0) + (pl.flip_v ? 1 : 0);
            if (err < out_err - 1e-9 ||
                (std::fabs(err - out_err) <= 1e-9 && flip_count < best_flips)) {
                out_err = err;
                best_flips = flip_count;
                best = pl;
                best.x = ox;
                best.y = oy;
            }
        }
    }
    return best;
}

bool asc_is_ltspice_text(const std::string& data) {
    size_t i = 0;
    if (data.size() >= 3 && (unsigned char)data[0] == 0xEF &&
        (unsigned char)data[1] == 0xBB && (unsigned char)data[2] == 0xBF)
        i = 3;
    while (i < data.size() && std::isspace((unsigned char)data[i])) ++i;
    if (data.compare(i, 7, "Version") == 0) return true;
    // A few hand-written sheets omit the version but still have the record
    // structure. Avoid treating an ENVLP legacy file as LTspice.
    return data.find("\nSHEET ") != std::string::npos &&
           data.find("\nSYMBOL ") != std::string::npos;
}

bool deserialize_ltspice_asc(Document& d, const std::string& data,
                             std::string& err) {
    struct Sym {
        std::string name, orient;
        double x = 0, y = 0;
        syms::Kind kind = syms::Kind::R;
        AscPinSpec spec;
        bool supported = false;
        std::map<std::string, std::string> attrs;
    };
    struct Seg {
        Pt a, b;
    };
    struct Flag {
        Pt p;
        std::string name;
    };
    struct PinMap {
        Pt lt, env;
    };

    std::vector<Sym> syms;
    std::vector<Seg> segs;
    std::vector<Flag> flags;
    std::string ac_line;
    std::string tran_line;
    bool op_seen = false;
    int extra_parts = 0;
    std::map<std::string, int> skipped_syms;
    std::vector<std::string> skipped_dirs;

    // A multi-sheet .asc carries one SHEET block per page. Only the first
    // sheet is imported (mixing pages would weld unrelated designs together);
    // the rest are counted for the import notes.
    bool first_sheet = true;
    std::istringstream in(data);
    std::string line;
    Sym* current = nullptr;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::istringstream ls(line);
        std::string kw;
        if (!(ls >> kw)) continue;
        const std::string key = asc_lower(kw);
        if (key == "sheet") {
            int n = 0;
            ls >> n;
            if (n != 0 && n != 1) first_sheet = false;
            current = nullptr;
        } else if (key == "symbol") {
            if (!first_sheet) {
                extra_parts++;
                continue;
            }
            Sym s;
            std::string name;
            ls >> name >> s.x >> s.y >> s.orient;
            s.name = asc_unquote(name);
            s.supported = asc_symbol_spec(s.name, s.kind, s.spec);
            syms.push_back(std::move(s));
            current = &syms.back();
        } else if (key == "symattr" && current) {
            std::string aname;
            if (!(ls >> aname)) continue;
            std::string rest;
            std::getline(ls, rest);
            current->attrs[asc_lower(aname)] = asc_unquote(rest);
        } else if (key == "wire") {
            if (!first_sheet) continue;
            Seg s;
            if (ls >> s.a.first >> s.a.second >> s.b.first >> s.b.second)
                segs.push_back(s);
        } else if (key == "flag") {
            if (!first_sheet) continue;
            Flag f;
            if (ls >> f.p.first >> f.p.second) {
                std::string rest;
                std::getline(ls, rest);
                f.name = asc_unquote(rest);
                if (!f.name.empty()) flags.push_back(f);
            }
        } else if (key == "text") {
            if (!first_sheet) continue;
            // Directives carry simulation intent: .ac sets the sweep, .op asks
            // for the operating point, .tran the transient stop time. Other
            // directives (.meas, .dc, .model, ...) have no ENVLP equivalent
            // yet and are listed in the import notes rather than dropped.
            const size_t bang = line.find('!');
            if (bang == std::string::npos) continue;
            std::string body = asc_trim(line.substr(bang + 1));
            if (body.empty() || body[0] != '.') continue;
            const std::string low = asc_lower(body);
            if (ac_line.empty() && low.find(".ac ") == 0)
                ac_line = body;
            else if (low.find(".tran ") == 0 || low == ".tran")
                tran_line = body;
            else if (low.find(".op ") == 0 || low == ".op")
                op_seen = true;
            else
                skipped_dirs.push_back(body);
        }
        // Version, SHEET, WINDOW, LINE, RECTANGLE, CIRCLE and unknown records
        // are either visual-only or outside the current ENVLP model.
    }

    d.circuit.comps.clear();
    d.placements.clear();
    d.wires.clear();
    d.labels.clear();
    d.analysis_cards.clear();
    d.req = syms::AnalysisRequest{};
    d.tech = syms::TechParams{};

    auto attr = [](const Sym& s, const std::string& key) {
        auto it = s.attrs.find(asc_lower(key));
        return it == s.attrs.end() ? std::string() : it->second;
    };
    auto extract_assign = [](const std::string& text, const std::string& name,
                             std::string& out) {
        const std::string low = asc_lower(text);
        const std::string needle = asc_lower(name) + "=";
        size_t pos = 0;
        while ((pos = low.find(needle, pos)) != std::string::npos) {
            const bool boundary =
                pos == 0 || !(std::isalnum((unsigned char)low[pos - 1]) ||
                              low[pos - 1] == '_');
            if (!boundary) {
                pos += needle.size();
                continue;
            }
            size_t b = pos + needle.size();
            while (b < text.size() && std::isspace((unsigned char)text[b])) ++b;
            size_t e = b;
            while (e < text.size() && !std::isspace((unsigned char)text[e]) &&
                   text[e] != ',' && text[e] != ')' && text[e] != ';')
                ++e;
            out = text.substr(b, e - b);
            return !out.empty();
        }
        return false;
    };

    std::set<std::string> used_refs;
    auto unique_ref = [&](const std::string& wanted, syms::Kind kind) {
        std::string base = asc_trim(wanted);
        if (base.empty()) base = syms::ref_prefix(kind);
        if (base.empty()) base = "X";
        if (!used_refs.count(base)) {
            used_refs.insert(base);
            return base;
        }
        for (int n = 2;; ++n) {
            const std::string cand = base + std::to_string(n);
            if (!used_refs.count(cand)) {
                used_refs.insert(cand);
                return cand;
            }
        }
    };

    std::vector<PinMap> pin_map;

    // Components first, so every wire endpoint can snap to an ENVLP pin.
    for (const auto& s : syms) {
        if (!s.supported) {
            skipped_syms[asc_base_name(s.name)]++;
            continue;
        }
        std::vector<Pt> lt_pins;
        for (const auto& p : s.spec.pins) {
            Pt r = asc_transform(p, s.orient);
            lt_pins.push_back({s.x + r.first, s.y + r.second});
        }
        double placement_err = 0.0;
        Placement pl = asc_best_placement(s.spec, s.kind, lt_pins, placement_err);

        syms::Component c;
        c.kind = s.kind;
        c.nodes.assign(syms::pin_count(s.kind), "");
        c.ref = unique_ref(attr(s, "instname"), s.kind);

        if (s.kind == syms::Kind::R || s.kind == syms::Kind::C ||
            s.kind == syms::Kind::L) {
            c.value_text = attr(s, "value");
            apply_passive_default(c);
        } else if (s.kind == syms::Kind::V || s.kind == syms::Kind::I) {
            // LTspice keeps source waveforms in Value/Value2. ENVLP separates
            // the DC and AC excitations; the common DC/AC forms map directly,
            // while a transient waveform becomes an AC stimulus with zero DC.
            std::string val = attr(s, "value");
            if (val.empty()) val = attr(s, "value2");
            // Keep the original waveform text for transient analysis; the
            // DC/AC fields below are the small-signal view of the same source.
            c.value_text = val;
            const std::string low = asc_lower(asc_trim(val));
            auto number_after = [&](const std::string& body, size_t at,
                                    std::string& out) {
                size_t b = at;
                while (b < body.size() && std::isspace((unsigned char)body[b])) ++b;
                size_t e = b;
                while (e < body.size() && !std::isspace((unsigned char)body[e]))
                    ++e;
                out = body.substr(b, e - b);
                return !out.empty();
            };
            c.dc_text = "0";
            c.ac_text = "0";
            if (asc_starts_with(low, "ac")) {
                number_after(val, 2, c.ac_text);
                if (c.ac_text.empty()) c.ac_text = "1";
            } else if (asc_starts_with(low, "dc")) {
                number_after(val, 2, c.dc_text);
            } else if (!low.empty()) {
                if (asc_starts_with(low, "sine") ||
                    asc_starts_with(low, "pulse") ||
                    asc_starts_with(low, "pwl") ||
                    asc_starts_with(low, "exp")) {
                    c.ac_text = "1";
                } else {
                    c.dc_text = asc_trim(val);
                }
            }
        } else if (s.kind == syms::Kind::NMOS ||
                   s.kind == syms::Kind::PMOS) {
            // LTspice often carries the device size in SpiceLine/Value2 (for
            // example "W=20u L=1u"). Pull those two parameters into ENVLP's
            // model table and make them visible, as they are on the LTspice
            // symbol by default.
            std::string blob;
            for (const auto& kv : s.attrs) {
                if (kv.first == "instname") continue;
                blob += " " + kv.second;
            }
            std::string w, l;
            if (extract_assign(blob, "W", w)) {
                c.param_text["W"] = w;
                c.param_show["W"] = true;
            }
            if (extract_assign(blob, "L", l)) {
                c.param_text["L"] = l;
                c.param_show["L"] = true;
            }
        }

        d.circuit.comps.push_back(c);
        d.placements[c.ref] = pl;
        for (size_t i = 0; i < s.spec.env.size() && i < lt_pins.size(); ++i) {
            pin_map.push_back(
                {lt_pins[i], pin_world(c, pl, s.spec.env[i])});
        }
        // The four-pin MOSFET's bulk lead has no ENVLP pin; discrete designs
        // tie body to source, so anything drawn on the bulk lead joins the
        // source net instead of dangling unconnected.
        if (lt_pins.size() > s.spec.env.size() &&
            (s.kind == syms::Kind::NMOS || s.kind == syms::Kind::PMOS)) {
            pin_map.push_back({lt_pins.back(), pin_world(c, pl, 2)});
        }
    }

    // LTspice's 0 flag is its ground symbol. Make a real ENVLP GND so the
    // imported sheet retains the familiar ground glyph.
    for (const auto& f : flags) {
        if (!is_gnd_name(f.name)) continue;
        syms::Component g;
        g.kind = syms::Kind::GND;
        g.nodes.assign(syms::pin_count(g.kind), "");
        g.ref = unique_ref("GND", g.kind);
        Placement pl;
        pl.x = f.p.first;
        pl.y = f.p.second;
        d.circuit.comps.push_back(g);
        d.placements[g.ref] = pl;
        pin_map.push_back({f.p, pin_world(g, pl, 0)});
    }

    auto snap_pin = [&](Pt p, Pt& out) {
        for (const auto& m : pin_map) {
            if (std::hypot(m.lt.first - p.first, m.lt.second - p.second) <= 1.0) {
                out = m.env;
                return true;
            }
        }
        out = p;
        return false;
    };

    // Convert each LTspice WIRE record into an ENVLP wire. A wire endpoint
    // that coincides with an imported pin is moved onto the ENVLP pin; all
    // other geometry stays exactly where the .asc author drew it.
    int wire_id = 1;
    for (const auto& s : segs) {
        Pt a, b;
        snap_pin(s.a, a);
        snap_pin(s.b, b);
        if (std::hypot(a.first - b.first, a.second - b.second) < 0.1) continue;
        Wire w;
        w.pts = {a, b};
        w.id = "w" + std::to_string(wire_id++);
        d.bind_wire_ends(w);
        d.wires.push_back(std::move(w));
    }

    // Named flags become net labels. Ground flags are already GND components.
    for (const auto& f : flags) {
        if (is_gnd_name(f.name)) continue;
        NetLabel l;
        l.name = f.name;
        Pt anchor;
        snap_pin(f.p, anchor);
        l.anchor = anchor;
        l.font_size = 9;
        l.rot = 0;
        int bind = -1;
        for (size_t wi = 0; wi < d.wires.size() && bind < 0; ++wi) {
            const auto& w = d.wires[wi];
            for (size_t k = 1; k < w.pts.size(); ++k) {
                if (point_on_seg(anchor, w.pts[k - 1], w.pts[k], kJoinTol)) {
                    bind = int(wi);
                    break;
                }
            }
        }
        if (bind >= 0) {
            l.bind_wire = bind;
            l.bind_frac = d.wire_frac_of(bind, anchor);
            l.pt = d.label_display_pt(bind, anchor, int(l.name.size()));
        } else {
            l.pt = {anchor.first + 10, anchor.second - 10};
        }
        d.labels.push_back(l);
    }

    // Give the imported sheet a useful default analysis request: the first
    // independent source drives it, and "out" (or the first named signal net)
    // is the output. The analysis panel can still override both.
    if (d.req.input_ref.empty()) {
        for (const auto& c : d.circuit.comps) {
            if (c.kind == syms::Kind::V || c.kind == syms::Kind::I) {
                d.req.input_ref = c.ref;
                break;
            }
        }
    }
    if (d.req.output.empty()) {
        std::string out_net;
        for (const auto& l : d.labels) {
            if (asc_lower(l.name) == "out") { out_net = l.name; break; }
            if (out_net.empty() && !is_gnd_name(l.name) && !is_vdd_name(l.name))
                out_net = l.name;
        }
        if (!out_net.empty()) d.req.output = "V(" + out_net + ")";
    }

    // .ac dec/oct/lin <points> <start> <stop>
    if (!ac_line.empty()) {
        std::istringstream ls(ac_line);
        std::string cmd, sweep, spts, sf0, sf1;
        ls >> cmd >> sweep >> spts >> sf0 >> sf1;
        double f0 = 0, f1 = 0;
        if (syms::eng::parse_value(sf0, f0) &&
            syms::eng::parse_value(sf1, f1)) {
            d.req.sweep.f_start_hz = f0;
            d.req.sweep.f_stop_hz = f1;
            d.req.f0_hz = f0;
            try {
                const int n = std::stoi(spts);
                if (n > 0) d.req.sweep.points_per_interval = n;
            } catch (...) {
            }
            const std::string sw = asc_lower(sweep);
            d.req.sweep.type = sw == "oct" ? syms::SweepType::Octave
                              : sw == "lin" ? syms::SweepType::Linear
                                            : syms::SweepType::Decade;
        }
    }

    // Directives that carry simulation intent become analysis content: .op
    // asks for the operating-point card. .tran has nowhere to land yet (the
    // analysis panel has no transient kind and the document request carries
    // no time controls), so its stop time goes into the import notes rather
    // than being silently dropped.
    std::string tran_note;
    if (op_seen) {
        CardText c;
        c.kind = "DC operating point";
        c.title = "DC operating point";
        c.input = d.req.input_ref;
        c.output = d.req.output;
        d.analysis_cards += card_line(c);
    }
    if (!tran_line.empty()) {
        std::istringstream ts(tran_line);
        std::string cmd;
        double stop = 0.0;
        ts >> cmd >> stop;
        tran_note = ".tran " + (stop > 0.0 ? syms::eng::format_si(stop, 6)
                                           : asc_trim(tran_line)) +
                    " read but not applied: this build has no transient "
                    "card or request time controls yet";
    }

    {
        std::ostringstream ns;
        if (extra_parts > 0)
            ns << extra_parts << " part(s) on sheets past the first were not "
                  "imported\n";
        for (const auto& kv : skipped_syms) {
            ns << "skipped unsupported symbol: " << kv.first;
            if (kv.second > 1) ns << " (x" << kv.second << ")";
            ns << "\n";
        }
        for (const auto& dr : skipped_dirs)
            ns << "directive not imported: " << dr << "\n";
        if (!tran_note.empty()) ns << tran_note << "\n";
        d.import_notes = ns.str();
    }

    d.dirty = false;
    err.clear();
    return true;
}

} // namespace

bool Document::deserialize(const std::string& data, std::string& err) {
    import_notes.clear();
    size_t i = 0;
    if (data.size() >= 3 && (unsigned char)data[0] == 0xEF &&
        (unsigned char)data[1] == 0xBB && (unsigned char)data[2] == 0xBF)
        i = 3;
    while (i < data.size() && std::isspace((unsigned char)data[i])) ++i;
    if (i < data.size() && data[i] == '<') {
        XmlNode root;
        XmlParser parser(data.substr(i));
        if (!parser.parse(root, err)) return false;
        return deserialize_xml(*this, root, err);
    }
    if (asc_is_ltspice_text(data))
        return deserialize_ltspice_asc(*this, data, err);
    return deserialize_legacy(data, err);
}

bool Document::deserialize_legacy(const std::string& data, std::string& err) {
    circuit.comps.clear();
    placements.clear();
    wires.clear();
    labels.clear();
    analysis_cards.clear();
    req = syms::AnalysisRequest{};

    std::istringstream in(data);
    std::string line;
    bool saw_header = false;
    bool tech_vdd_seen = false;
    int lineno = 0;
    while (std::getline(in, line)) {
        ++lineno;
        if (line.empty()) continue;
        size_t i = 0;
        std::string kw;
        if (!next_token(line, i, kw)) continue;
        auto fail = [&](const std::string& m) {
            err = "line " + std::to_string(lineno) + ": " + m;
            return false;
        };
        auto need = [&](std::string& t) { return next_token(line, i, t); };

        if (kw == "envlp" || kw == "symcirc") {
            // "envlp 1" is the current header; the legacy "symcirc 1" is
            // accepted so circuits saved before the rename still load.
            saw_header = true;
        } else if (kw == "req") {
            std::string a, b;
            if (!need(a) || !need(b)) return fail("bad req");
            req.input_ref = a;
            req.output = b;
            // Collect the remaining numeric tokens; interpret by count so
            // both the old (f0/threshold/global) and the new sweep forms load.
            std::vector<std::string> rest;
            std::string t;
            while (next_token(line, i, t)) rest.push_back(t);
            if (rest.size() >= 8) {
                // new, with the legacy gm_ro field: fstart fstop stype npts
                // prune par gro approx  (the gro field is ignored).
                req.sweep.f_start_hz = std::atof(rest[0].c_str());
                req.sweep.f_stop_hz = std::atof(rest[1].c_str());
                int ty = std::atoi(rest[2].c_str());
                req.sweep.type = ty == 1 ? syms::SweepType::Octave
                                         : ty == 2 ? syms::SweepType::Linear
                                                   : syms::SweepType::Decade;
                req.sweep.points_per_interval = std::atoi(rest[3].c_str());
                req.prune = rest[4] != "0";
                req.use_parallel = rest[5] != "0";
                req.approx_factor = rest[7] != "0";
            } else if (rest.size() == 7) {
                // new, no gm_ro field: fstart fstop stype npts prune par approx
                req.sweep.f_start_hz = std::atof(rest[0].c_str());
                req.sweep.f_stop_hz = std::atof(rest[1].c_str());
                int ty = std::atoi(rest[2].c_str());
                req.sweep.type = ty == 1 ? syms::SweepType::Octave
                                         : ty == 2 ? syms::SweepType::Linear
                                                   : syms::SweepType::Decade;
                req.sweep.points_per_interval = std::atoi(rest[3].c_str());
                req.prune = rest[4] != "0";
                req.use_parallel = rest[5] != "0";
                req.approx_factor = rest[6] != "0";
            } else if (rest.size() >= 5) {
                // old: f0 threshold global prune par [approx]
                req.f0_hz = std::atof(rest[0].c_str());
                req.threshold_db = std::atof(rest[1].c_str());
                req.global_ref = rest[2] != "0";
                if (rest.size() > 3) req.prune = rest[3] != "0";
                if (rest.size() > 4) req.use_parallel = rest[4] != "0";
                if (rest.size() > 5) req.approx_factor = rest[5] != "0";
                req.sweep.f_start_hz = req.f0_hz > 0 ? req.f0_hz : 1.0;
                req.sweep.f_stop_hz = req.sweep.f_start_hz * 1e6;
            }
        } else if (kw == "tech") {
            // Collect every token so the current layout (mode Vthn Vthp Is uCox
            // assumeSat Vdd) and the older layouts load.
            std::vector<std::string> t;
            std::string tok;
            while (next_token(line, i, tok)) t.push_back(tok);
            if (t.size() < 8) return fail("bad tech");
            int md = std::atoi(t[0].c_str());
            tech.dc_mode = md == 0 ? syms::DcMode::GmOverId
                                   : syms::DcMode::SquareLaw;
            size_t k = 1; // index of the first process value
            auto is01 = [](const std::string& s) {
                return s == "0" || s == "1";
            };
            const bool new_layout =
                (t.size() == 9 && is01(t[6]) && is01(t[7])) || t.size() == 8;
            if (t.size() >= 11 || new_layout) {
                tech.vthn = std::atof(t[k++].c_str());
                tech.vthp = std::atof(t[k++].c_str());
            } else {
                // Older files carried a single Vth; use it for both polarities.
                double v = std::atof(t[k++].c_str());
                tech.vthn = v;
                tech.vthp = v;
            }
            tech.is = std::atof(t[k++].c_str());
            tech.uncox = std::atof(t[k++].c_str());
            tech.upcox = std::atof(t[k++].c_str());
            if (new_layout) {
                tech.assume_saturation = t[k++] != "0";
                if (t.size() >= 9) tech.include_clm = t[k++] != "0";
                tech.vdd = std::atof(t[k++].c_str());
                tech_vdd_seen = true;
            } else {
                // Legacy: model_file, nmos_model, pmos_model, override[, vdd].
                if (t.size() >= 11) {
                    k += 3; // skip model file + model names
                    k += 1; // skip override
                } else {
                    k += 3;
                    if (k < t.size()) k += 1;
                }
                if (k < t.size()) {
                    tech.vdd = std::atof(t[k].c_str());
                    tech_vdd_seen = true;
                }
            }
        } else if (kw == "comp") {
            std::string ref, tok, sx, sy, srot, sfh, sfv, sdb, val;
            if (!need(ref) || !need(tok) || !need(sx) || !need(sy) ||
                !need(srot) || !need(sfh) || !need(sfv) || !need(sdb) ||
                !need(val))
                return fail("bad comp");
            syms::Kind k;
            if (!syms::kind_from_token(tok, k)) return fail("unknown kind " + tok);
            syms::Component c;
            c.ref = ref;
            c.kind = k;
            c.value_text = val;
            apply_passive_default(c);
            c.size_db = std::atoi(sdb.c_str());
            c.nodes.assign(syms::pin_count(k), "");
            // K stores its two coupled-inductor refs at the end of the line;
            // mirror copies append "mirror=<unit> mult=<m>".
            std::string extra;
            while (next_token(line, i, extra)) {
                if (extra.rfind("mirror=", 0) == 0) {
                    c.mirror_ref = extra.substr(7);
                } else if (extra.rfind("mult=", 0) == 0) {
                    c.mirror_mult = std::atoi(extra.c_str() + 5);
                    if (c.mirror_mult < 1) c.mirror_mult = 1;
                } else if (extra.rfind("den=", 0) == 0) {
                    c.mirror_den = std::atoi(extra.c_str() + 4);
                    if (c.mirror_den < 1) c.mirror_den = 1;
                } else if (extra.rfind("dc=", 0) == 0) {
                    c.dc_text = extra.substr(3);
                } else if (extra.rfind("ac=", 0) == 0) {
                    c.ac_text = extra.substr(3);
                } else if (extra.rfind("label=", 0) == 0) {
                    double lx = 0.0, ly = 0.0;
                    if (std::sscanf(extra.c_str() + 6, "%lf,%lf", &lx, &ly) == 2) {
                        c.label_dx = lx;
                        c.label_dy = ly;
                    }
                } else if (extra.rfind("valuepos=", 0) == 0) {
                    double vx = 0.0, vy = 0.0;
                    if (std::sscanf(extra.c_str() + 9, "%lf,%lf", &vx, &vy) == 2) {
                        c.value_dx = vx;
                        c.value_dy = vy;
                    }
                } else if (extra == "show-value=1") {
                    c.show_value = true;
                } else {
                    c.links.push_back(extra);
                }
            }
            circuit.comps.push_back(c);
            Placement pl;
            pl.x = std::atof(sx.c_str());
            pl.y = std::atof(sy.c_str());
            pl.rot = std::atoi(srot.c_str());
            pl.flip_h = sfh != "0";
            pl.flip_v = sfv != "0";
            placements[ref] = pl;
        } else if (kw == "param") {
            std::string ref, name, son, text, sdb;
            if (!need(ref) || !need(name) || !need(son) || !need(text) ||
                !need(sdb))
                return fail("bad param");
            auto* c = const_cast<syms::Component*>(circuit.find(ref));
            if (!c) return fail("param for unknown ref " + ref);
            c->param_on[name] = son != "0";
            c->param_text[name] = text;
            c->param_db[name] = std::atoi(sdb.c_str());
            std::string sshow;
            c->param_show[name] =
                next_token(line, i, sshow) && sshow != "0";
        } else if (kw == "wire") {
            Wire w;
            std::string t;
            bool saw_binding = false;
            while (next_token(line, i, t)) {
                if (t.rfind("wp=", 0) == 0) {
                    // Authored interior waypoint "wp=x,y".
                    double x, y;
                    if (std::sscanf(t.c_str() + 3, "%lf,%lf", &x, &y) != 2)
                        return fail("bad wire waypoint " + t);
                    w.waypoints.push_back({x, y});
                    continue;
                }
                if (t.rfind("pinwp=", 0) == 0) {
                    // Interior pin binding "pinwp=<waypoint>:<REF>:<N>".
                    std::string body = t.substr(6);
                    size_t first = body.find(':');
                    size_t last = body.rfind(':');
                    if (first == std::string::npos || last == std::string::npos ||
                        first == last)
                        return fail("bad wire interior pin binding " + t);
                    Wire::PinPoint pp;
                    pp.waypoint = std::atoi(body.substr(0, first).c_str());
                    pp.end.kind = WireEnd::Kind::Pin;
                    pp.end.ref = body.substr(first + 1, last - first - 1);
                    pp.end.pin = std::atoi(body.c_str() + last + 1);
                    w.pin_points.push_back(pp);
                    continue;
                }
                if (t.rfind("pin:", 0) == 0 || t == "free") {
                    // Endpoint binding: "pin:REF:N" or "free".
                    WireEnd e;
                    if (t == "pin:") return fail("bad wire binding " + t);
                    if (t.rfind("pin:", 0) == 0) {
                        // pin:REF:N  (REF may itself contain ':'; split on
                        // the last colon)
                        std::string body = t.substr(4);
                        size_t colon = body.rfind(':');
                        if (colon == std::string::npos)
                            return fail("bad wire pin binding " + t);
                        e.kind = WireEnd::Kind::Pin;
                        e.ref = body.substr(0, colon);
                        e.pin = std::atoi(body.c_str() + colon + 1);
                    }
                    if (!saw_binding) { w.a = e; saw_binding = true; }
                    else w.b = e;
                    continue;
                }
                double x, y;
                if (std::sscanf(t.c_str(), "%lf,%lf", &x, &y) != 2)
                    return fail("bad wire point " + t);
                w.pts.push_back({x, y});
            }
            if (w.pts.size() < 2) return fail("wire needs 2+ points");
            wires.push_back(w);
        } else if (kw == "netlabel") {
            std::string sa, sp, name;
            if (!need(sa)) return fail("bad netlabel");
            NetLabel l;
            if (std::sscanf(sa.c_str(), "%lf,%lf", &l.anchor.first,
                            &l.anchor.second) != 2)
                return fail("bad netlabel anchor");
            l.pt = l.anchor;
            // The next token may be the display point "x,y" or the name. A
            // display point contains a comma and no spaces; a name may contain
            // any characters but is unlikely to have a comma without a space.
            // Try to sscanf as x,y; on failure it must be the name.
            std::string nxt;
            if (!next_token(line, i, nxt)) return fail("netlabel missing name");
            double dx, dy;
            if (std::sscanf(nxt.c_str(), "%lf,%lf", &dx, &dy) == 2 &&
                nxt.find(' ') == std::string::npos) {
                l.pt = {dx, dy};
                if (!need(name)) return fail("netlabel missing name");
                l.name = name;
            } else {
                l.name = nxt;
            }
            // Optional font size; older files omit it.
            std::string fs;
            if (next_token(line, i, fs)) {
                int n = std::atoi(fs.c_str());
                if (n > 0) l.font_size = n;
            }
            // Optional rotation (degrees, multiples of 90), then an optional
            // wire binding "bind=<index>:<frac>".
            std::string srot;
            if (next_token(line, i, srot)) {
                if (srot.rfind("bind=", 0) == 0) {
                    std::string body = srot.substr(5);
                    size_t colon = body.find(':');
                    l.bind_wire = std::atoi(body.c_str());
                    if (colon != std::string::npos)
                        l.bind_frac = std::atof(body.c_str() + colon + 1);
                } else {
                    l.rot = std::atoi(srot.c_str());
                    std::string sbind;
                    if (next_token(line, i, sbind) &&
                        sbind.rfind("bind=", 0) == 0) {
                        std::string body = sbind.substr(5);
                        size_t colon = body.find(':');
                        l.bind_wire = std::atoi(body.c_str());
                        if (colon != std::string::npos)
                            l.bind_frac = std::atof(body.c_str() + colon + 1);
                    }
                }
            }
            labels.push_back(l);
        } else if (kw == "card") {
            // analysis card line: keep it verbatim in analysis_cards
            analysis_cards += line + "\n";
        } else {
            return fail("unknown keyword " + kw);
        }
    }
    if (!saw_header) {
        err = "not an ENVLP file (missing header)";
        return false;
    }
    // Older files carried the supply voltage on each VDD symbol instead of in
    // the tech settings. Migrate the first one so a saved schematic keeps its
    // rail voltage.
    if (!tech_vdd_seen) {
        bool got = false;
        for (auto& c : circuit.comps) {
            if (c.kind != syms::Kind::VDD) continue;
            if (!got && !c.value_text.empty()) {
                double v = 0.0;
                if (syms::eng::parse_value(c.value_text, v)) tech.vdd = v;
                got = true;
            }
            c.value_text.clear(); // now carried by tech, not the symbol
        }
    }
    // Re-bind any wire end that wasn't explicitly tagged. Old .scx files
    // predate the binding, and hand-written files often omit it; binding by
    // coincidence with a current pin position gets them attached.
    for (auto& w : wires) {
        if (!w.pts.empty()) {
            bool a_tagged = w.a.kind == WireEnd::Kind::Pin;
            bool b_tagged = w.b.kind == WireEnd::Kind::Pin;
            if (!a_tagged || !b_tagged) {
                Wire tmp = w;
                bind_wire_ends(tmp);
                if (!a_tagged) w.a = tmp.a;
                if (!b_tagged) w.b = tmp.b;
            }
        }
    }
    dirty = false;
    return true;
}

bool Document::save(const std::string& p, std::string& err) {
    std::ofstream f(p, std::ios::binary);
    if (!f) {
        err = "cannot open '" + p + "' for writing";
        return false;
    }
    // Every save is canonical XML. The old line format is import-only; an
    // explicit legacy writer remains available for conversion tools, but a
    // normal Ctrl+S must not silently produce another .scx-style document.
    f << serialize();
    if (!f) {
        err = "write failed";
        return false;
    }
    path = p;
    dirty = false;
    return true;
}

bool Document::load(const std::string& p, std::string& err) {
    std::ifstream f(p, std::ios::binary);
    if (!f) {
        err = "cannot open '" + p + "'";
        return false;
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    if (!deserialize(ss.str(), err)) return false;
    path = p;
    dirty = false;
    undo_.clear();
    redo_.clear();
    return true;
}

// ---------------------------------------------------------------------------
// undo / redo
// ---------------------------------------------------------------------------
namespace {
constexpr size_t kMaxUndo = 100;
} // namespace

void Document::push_undo() {
    undo_.push_back(serialize());
    if (undo_.size() > kMaxUndo) undo_.erase(undo_.begin());
    redo_.clear();
}

bool Document::undo() {
    if (undo_.empty()) return false;
    redo_.push_back(serialize());
    std::string snap = undo_.back();
    undo_.pop_back();
    std::string err;
    if (!deserialize(snap, err)) return false;
    dirty = true;
    return true;
}

bool Document::redo() {
    if (redo_.empty()) return false;
    undo_.push_back(serialize());
    std::string snap = redo_.back();
    redo_.pop_back();
    std::string err;
    if (!deserialize(snap, err)) return false;
    dirty = true;
    return true;
}

} // namespace envlp
