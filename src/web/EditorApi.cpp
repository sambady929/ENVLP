// The schematic-editor backend, exposed to the browser.
//
// The web editor is a canvas front-end over the *same* document model the
// desktop app uses: components, wire bindings, waypoints, net naming and .scx
// serialisation all stay in C++ (envlp::Document), so there is exactly one
// implementation of the electrical rules. The page only renders the geometry
// it is handed and sends batched edits back.
//
// A single document is held (a browser tab edits one schematic at a time).
#include "app/Document.h"
#include "app/SymbolGeom.h"
#include "core/Analysis.h"
#include "core/Netlist.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

envlp::Document g_doc;
envlp::NetMap g_nets;
// True between an editor "begin"/"end" pair (a drag): the intermediate edits of
// one gesture must collapse into a single undo step, not one per mouse move.
bool g_in_batch = false;

// --- the in-app clipboard (copy / paste) -----------------------------------
//
// The desktop keeps the copied components and the wires between them in the
// canvas; the browser build keeps them here, next to the document.
struct ClipComp {
    syms::Component comp;
    envlp::Placement place;
};
struct ClipWire {
    std::vector<envlp::Pt> pts;
    envlp::WireEnd a, b;
    // The authored interior geometry. A copy that keeps only the rendered
    // polyline would be re-derived from empty waypoints on the next sync,
    // losing every corner (and every interior pin crossing) -- the paste
    // must carry the route the user actually drew.
    std::vector<envlp::Pt> waypoints;
    std::vector<envlp::Wire::PinPoint> pin_points;
};
std::vector<ClipComp> g_clip_comps;
std::vector<ClipWire> g_clip_wires;
// The components the engine wants selected (a paste selects what it pasted).
std::vector<std::string> g_selected;
// The wire the last wire operation produced (after any joining), so the
// front-end can keep extending the right wire.
int g_last_wire = -1;

// --- tiny JSON helpers (flat objects / arrays of flat objects) ------------
std::string unesc(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char c = s[++i];
            switch (c) {
                case 'n': o += '\n'; break;
                case 't': o += '\t'; break;
                case 'r': o += '\r'; break;
                case 'u': {
                    // \uXXXX: JSON.stringify emits these for control
                    // characters; decode the code point as UTF-8.
                    unsigned cp = 0;
                    bool ok = true;
                    for (int k = 0; k < 4 && i + 1 < s.size(); ++k) {
                        char h = s[++i];
                        unsigned v;
                        if (h >= '0' && h <= '9') v = unsigned(h - '0');
                        else if (h >= 'a' && h <= 'f') v = unsigned(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') v = unsigned(h - 'A' + 10);
                        else { ok = false; break; }
                        cp = cp * 16 + v;
                    }
                    if (!ok) { o += 'u'; break; }
                    if (cp < 0x80) {
                        o += char(cp);
                    } else if (cp < 0x800) {
                        o += char(0xC0 | (cp >> 6));
                        o += char(0x80 | (cp & 0x3F));
                    } else {
                        o += char(0xE0 | (cp >> 12));
                        o += char(0x80 | ((cp >> 6) & 0x3F));
                        o += char(0x80 | (cp & 0x3F));
                    }
                    break;
                }
                default: o += c; break;
            }
        } else {
            o += s[i];
        }
    }
    return o;
}

// Parses an array of flat objects: [{"a":1,"b":"x"}, ...]. Values are strings,
// numbers or booleans; enough for the editor's op batches.
std::vector<std::map<std::string, std::string>> parse_ops(const std::string& j) {
    std::vector<std::map<std::string, std::string>> ops;
    size_t i = 0;
    auto ws = [&] { while (i < j.size() && std::isspace((unsigned char)j[i])) ++i; };
    ws();
    if (i >= j.size() || j[i] != '[') return ops;
    ++i;
    while (i < j.size()) {
        ws();
        if (i < j.size() && j[i] == ']') break;
        if (i >= j.size() || j[i] != '{') { ++i; continue; }
        ++i;
        std::map<std::string, std::string> o;
        while (i < j.size()) {
            ws();
            if (i < j.size() && j[i] == '}') { ++i; break; }
            if (i >= j.size() || j[i] != '"') { ++i; continue; }
            std::string k;
            ++i;
            while (i < j.size() && j[i] != '"') {
                if (j[i] == '\\' && i + 1 < j.size()) { k += j[i]; k += j[i + 1]; i += 2; continue; }
                k += j[i++];
            }
            ++i;
            ws();
            if (i < j.size() && j[i] == ':') ++i;
            ws();
            std::string v;
            if (i < j.size() && j[i] == '"') {
                ++i;
                while (i < j.size() && j[i] != '"') {
                    if (j[i] == '\\' && i + 1 < j.size()) { v += j[i]; v += j[i + 1]; i += 2; continue; }
                    v += j[i++];
                }
                ++i;
                v = unesc(v);
            } else {
                while (i < j.size() && j[i] != ',' && j[i] != '}') v += j[i++];
                while (!v.empty() && std::isspace((unsigned char)v.back())) v.pop_back();
            }
            o[unesc(k)] = v;
            ws();
            if (i < j.size() && j[i] == ',') ++i;
        }
        ops.push_back(o);
        ws();
        if (i < j.size() && j[i] == ',') ++i;
    }
    return ops;
}

std::string q(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if ((unsigned char)c < 0x20) {
                    char b[8];
                    std::snprintf(b, sizeof(b), "\\u%04x", c);
                    o += b;
                } else {
                    o += c;
                }
        }
    }
    return o + "\"";
}
std::string num(double v) {
    if (!std::isfinite(v)) return "0";
    char b[40];
    std::snprintf(b, sizeof(b), "%.6g", v);
    return b;
}
std::string get(const std::map<std::string, std::string>& m, const char* k,
                const std::string& d = "") {
    auto it = m.find(k);
    return it == m.end() ? d : it->second;
}
double getn(const std::map<std::string, std::string>& m, const char* k, double d) {
    auto it = m.find(k);
    if (it == m.end() || it->second.empty()) return d;
    try { return std::stod(it->second); } catch (...) { return d; }
}
bool getb(const std::map<std::string, std::string>& m, const char* k, bool d) {
    auto it = m.find(k);
    if (it == m.end()) return d;
    return it->second == "true" || it->second == "1";
}

const char* dup(const std::string& s) {
    char* p = (char*)std::malloc(s.size() + 1);
    std::memcpy(p, s.c_str(), s.size() + 1);
    return p;
}

// The failure response for a document operation: the CURRENT geometry with
// ok/error spliced in. The front-end keeps drawing the sheet -- and stays in
// sync with the backend, whose document already reflects the edits made
// before the failing op -- while afterChange() surfaces the error. (A bare
// error object would blank the canvas and desync the two sides.)
std::string geometry();
const char* err_geometry(const std::string& msg) {
    std::string g = geometry();
    return dup("{\"ok\":false,\"error\":" + q(msg) + "," +
               std::string(g.substr(1)));
}

syms::Kind kind_of(const std::string& t, bool& found) {
    syms::Kind k = syms::Kind::R;
    found = syms::kind_from_token(t, k);
    return k;
}

// When two electrical pins land on the same point, Cadence-style editing
// treats that as a connection. The net resolver already merges coincident
// points, but without a route the connection has no visible geometry and
// cannot stretch when one of the parts is dragged. Add a zero-length,
// pin-bound wire for each newly touching pair; sync_wire_endpoints() then
// turns it into a normal orthogonal route as soon as a part moves.
void auto_connect_refs(const std::vector<std::string>& focus) {
    if (focus.empty()) return;
    struct PinRef {
        std::string ref;
        int pin;
        envlp::Pt pt;
    };
    std::vector<PinRef> pins;
    for (const auto& c : g_doc.circuit.comps) {
        if (syms::is_annotation(c.kind)) continue;
        auto pl = g_doc.placements.find(c.ref);
        if (pl == g_doc.placements.end()) continue;
        const auto offs = envlp::electrical_pin_offsets(c.kind);
        for (int i = 0; i < int(offs.size()); ++i) {
            envlp::Pt w = envlp::pin_world(c, pl->second, i);
            pins.push_back({c.ref, i, w});
        }
    }
    auto wired = [&](const PinRef& a, const PinRef& b) {
        for (const auto& w : g_doc.wires) {
            if (w.a.kind != envlp::WireEnd::Kind::Pin ||
                w.b.kind != envlp::WireEnd::Kind::Pin)
                continue;
            if ((w.a.ref == a.ref && w.a.pin == a.pin &&
                 w.b.ref == b.ref && w.b.pin == b.pin) ||
                (w.a.ref == b.ref && w.a.pin == b.pin &&
                 w.b.ref == a.ref && w.b.pin == a.pin))
                return true;
        }
        return false;
    };
    std::set<std::string> seen;
    int created = 0;
    constexpr double kTouch = 1.0; // only pins that actually coincide
    for (const auto& focus_ref : focus) {
        if (!seen.insert(focus_ref).second) continue;
        for (const auto& a : pins) {
            if (a.ref != focus_ref) continue;
            for (const auto& b : pins) {
                if (b.ref == a.ref) continue;
                if (std::hypot(a.pt.first - b.pt.first,
                               a.pt.second - b.pt.second) > kTouch)
                    continue;
                if (wired(a, b)) continue;
                envlp::Wire w;
                w.a.kind = envlp::WireEnd::Kind::Pin;
                w.a.ref = a.ref;
                w.a.pin = a.pin;
                w.b.kind = envlp::WireEnd::Kind::Pin;
                w.b.ref = b.ref;
                w.b.pin = b.pin;
                w.pts = {a.pt, b.pt};
                g_doc.wires.push_back(w);
                ++created;
            }
        }
    }
    if (created) {
        g_doc.sync_wire_endpoints();
        g_doc.dirty = true;
    }
}

bool is_shape_kind(syms::Kind k) {
    return k == syms::Kind::ANNOT_CIRCLE || k == syms::Kind::ANNOT_RECT ||
           k == syms::Kind::ANNOT_TRIANGLE || k == syms::Kind::ANNOT_DIAMOND;
}

std::vector<std::pair<syms::Component*, size_t>> shape_layer_stack(
    const std::string& layer) {
    std::vector<std::pair<syms::Component*, size_t>> out;
    for (size_t i = 0; i < g_doc.circuit.comps.size(); ++i) {
        syms::Component& c = g_doc.circuit.comps[i];
        if (!is_shape_kind(c.kind)) continue;
        if ((c.note_layer == "background" ? "background" : "foreground") != layer)
            continue;
        out.push_back({&c, i});
    }
    std::stable_sort(out.begin(), out.end(),
                     [](const auto& a, const auto& b) {
                         if (a.first->note_order != b.first->note_order)
                             return a.first->note_order < b.first->note_order;
                         return a.second < b.second;
                     });
    return out;
}

void normalize_shape_layer(const std::string& layer) {
    auto stack = shape_layer_stack(layer);
    for (size_t i = 0; i < stack.size(); ++i)
        stack[i].first->note_order = int(i);
}

int next_shape_order(const std::string& layer) {
    auto stack = shape_layer_stack(layer);
    return stack.empty() ? 0 : stack.back().first->note_order + 1;
}

void place_shape_on_layer(syms::Component& c, const std::string& layer) {
    c.note_layer = layer == "background" ? "background" : "foreground";
    auto stack = shape_layer_stack(c.note_layer);
    if (c.note_layer == "foreground") {
        // Coming from behind the circuit enters just in front of it; Move up
        // then walks the object through the existing foreground stack.
        c.note_order = stack.empty() ? 0 : stack.front().first->note_order - 1;
    } else {
        // Entering the background from the foreground lands closest to the
        // circuit; Move down walks it farther away.
        c.note_order = stack.empty() ? 0 : stack.back().first->note_order + 1;
    }
    normalize_shape_layer(c.note_layer);
}

void move_shape_order(const std::string& ref, int dir) {
    syms::Component* c = nullptr;
    for (auto& cc : g_doc.circuit.comps)
        if (cc.ref == ref) { c = &cc; break; }
    if (!c || !is_shape_kind(c->kind)) return;
    const std::string layer =
        c->note_layer == "background" ? "background" : "foreground";
    normalize_shape_layer(layer);
    auto stack = shape_layer_stack(layer);
    int at = -1;
    for (int i = 0; i < int(stack.size()); ++i)
        if (stack[i].first == c) { at = i; break; }
    int to = at + (dir > 0 ? 1 : -1);
    if (at < 0 || to < 0 || to >= int(stack.size())) return;
    std::swap(stack[at].first->note_order, stack[to].first->note_order);
    normalize_shape_layer(layer);
    g_doc.dirty = true;
}

// --- geometry -------------------------------------------------------------
//
// Everything the renderer and the hit-tester need, in one object: components
// (with their pins and nets), wires (resolved polylines + bindings) and labels.
std::string geometry() {
    g_doc.sync_wire_endpoints();
    g_doc.sync_label_anchors();
    std::string derr;
    syms::Circuit rc = g_doc.resolved(derr);
    g_nets = g_doc.net_map();

    std::ostringstream js;
    js << "{\"ok\":true,\"dirty\":" << (g_doc.dirty ? "true" : "false");
    // The analysis defaults travel with the document, so opening a saved bias
    // example uses its supply/process values instead of whatever was left in
    // the panel from the previous circuit.
    {
        const auto& tech = g_doc.tech;
        js << ",\"tech\":{\"vdd\":" << num(tech.vdd)
           << ",\"vthn\":" << num(tech.vthn)
           << ",\"vthp\":" << num(tech.vthp)
           << ",\"uncox\":" << num(tech.uncox)
           << ",\"upcox\":" << num(tech.upcox)
           << ",\"dc_mode\":" << (static_cast<int>(tech.dc_mode) + 1)
           << ",\"assume_saturation\":"
           << (tech.assume_saturation ? "true" : "false")
           << ",\"include_clm\":" << (tech.include_clm ? "true" : "false")
           << "}";
    }
    js << ",\"rev\":" << g_doc.undo_depth();
    js << ",\"can_undo\":" << (g_doc.can_undo() ? "true" : "false");
    js << ",\"can_redo\":" << (g_doc.can_redo() ? "true" : "false");
    js << ",\"error\":" << q(derr);

    // --- components
    js << ",\"components\":[";
    bool first = true;
    for (size_t ci = 0; ci < g_doc.circuit.comps.size(); ++ci) {
        const syms::Component& c = g_doc.circuit.comps[ci];
        auto it = g_doc.placements.find(c.ref);
        if (it == g_doc.placements.end()) continue;
        const envlp::Placement& pl = it->second;
        const syms::Component* rcp = rc.find(c.ref);
        if (!first) js << ",";
        first = false;
        js << "{\"ref\":" << q(c.ref);
        js << ",\"kind\":" << q(syms::kind_token(c.kind));
        js << ",\"label\":" << q(syms::kind_display(c.kind));
        js << ",\"x\":" << num(pl.x) << ",\"y\":" << num(pl.y);
        js << ",\"rot\":" << pl.rot;
        js << ",\"flip_h\":" << (pl.flip_h ? "true" : "false");
        js << ",\"flip_v\":" << (pl.flip_v ? "true" : "false");
        js << ",\"value\":" << q(c.value_text);
        js << ",\"poly\":[";
        for (size_t pi = 0; pi < c.poly_coeffs.size(); ++pi) {
            if (pi) js << ",";
            js << q(c.poly_coeffs[pi]);
        }
        js << "]";
        js << ",\"poly_text\":" << q(syms::poly_display(c));
        js << ",\"sum_subtract_b\":"
           << (c.sum_subtract_b ? "true" : "false");
        js << ",\"prefix\":" << q(syms::ref_prefix(c.kind));
        js << ",\"show_ref\":" << (c.show_ref ? "true" : "false");
        js << ",\"show_value\":" << (c.show_value ? "true" : "false");
        js << ",\"ref_font_size\":" << c.ref_font_size;
        js << ",\"label_dx\":" << num(c.label_dx)
           << ",\"label_dy\":" << num(c.label_dy);
        js << ",\"value_dx\":" << num(c.value_dx)
           << ",\"value_dy\":" << num(c.value_dy);
        // Cosmetic text/port notes carry their content in `value` and their
        // presentation in these fields. They are ignored by the analysis.
        js << ",\"font_size\":" << c.note_font_size;
        js << ",\"text_align\":" << q(c.note_align);
        js << ",\"bold\":" << (c.note_bold ? "true" : "false");
        js << ",\"italic\":" << (c.note_italic ? "true" : "false");
        js << ",\"underline\":" << (c.note_underline ? "true" : "false");
        js << ",\"stroke\":" << q(c.note_stroke);
        js << ",\"fill\":" << q(c.note_fill);
        js << ",\"filled\":" << (c.note_filled ? "true" : "false");
        js << ",\"w\":" << num(c.note_w) << ",\"h\":" << num(c.note_h);
        js << ",\"opacity\":" << c.note_opacity;
        js << ",\"layer\":" << q(c.note_layer);
        js << ",\"order\":" << c.note_order;
        js << ",\"points\":[";
        for (size_t pi = 0; pi < c.note_pts.size(); ++pi) {
            if (pi) js << ",";
            js << "[" << num(c.note_pts[pi].first) << ","
               << num(c.note_pts[pi].second) << "]";
        }
        js << "]";
        // Arrow/line annotations can put a head at either end.
        js << ",\"arrow_start\":"
           << (c.note_arrow_start ? "true" : "false");
        js << ",\"arrow_end\":" << (c.note_arrow_end ? "true" : "false");
        // The editor only offers a value field where one is meaningful; the
        // label and unit come from the same core helpers as the desktop app.
        js << ",\"has_value\":" << (syms::has_value(c.kind) ? "true" : "false");
        js << ",\"value_label\":" << q(syms::value_label(c.kind));
        js << ",\"value_unit\":" << q(syms::value_unit(c.kind));
        js << ",\"dc\":" << q(c.dc_text);
        js << ",\"ac\":" << q(c.ac_text);
        // The coupled inductors of a coupling marker (K).
        js << ",\"links\":[";
        for (size_t li = 0; li < c.links.size(); ++li) {
            if (li) js << ",";
            js << q(c.links[li]);
        }
        js << "]";
        js << ",\"mirror\":" << q(c.mirror_ref);
        js << ",\"mult\":" << c.mirror_num() << ",\"den\":" << c.mirror_dn();
        // The model parameters of this kind (gm, ro, Cgs, the passives'
        // parasitics...), with the value in force and whether it is enabled.
        {
            const auto& defs = syms::param_defs(c.kind);
            js << ",\"params\":[";
            bool f2 = true;
            for (const auto& pd : defs) {
                if (!f2) js << ",";
                f2 = false;
                auto tit = c.param_text.find(pd.name);
                const std::string txt =
                    (tit != c.param_text.end() && !tit->second.empty())
                        ? tit->second
                        : pd.default_text;
                js << "{\"name\":" << q(pd.name) << ",\"text\":" << q(txt)
                   << ",\"unit\":" << q(pd.unit) << ",\"parasitic\":"
                   << (pd.parasitic ? "true" : "false") << ",\"on\":"
                   << (c.param_enabled(pd.name) ? "true" : "false")
                   << ",\"show\":"
                   << (c.param_show.count(pd.name) && c.param_show.at(pd.name)
                           ? "true" : "false")
                   << ",\"desc\":" << q(pd.desc) << "}";
            }
            js << "]";
        }
        double x0, y0, x1, y1;
        envlp::symbol_bbox(c, pl, x0, y0, x1, y1, 0.0);
        js << ",\"bbox\":[" << num(x0) << "," << num(y0) << "," << num(x1) << ","
           << num(y1) << "]";
        // The artwork-only box, used to hug the reference/value text to the
        // symbol instead of the tips of its (sometimes long) leads.
        envlp::symbol_body_bbox(c, pl, x0, y0, x1, y1, 0.0);
        js << ",\"body\":[" << num(x0) << "," << num(y0) << "," << num(x1) << ","
           << num(y1) << "]";
        js << ",\"note\":" << (syms::is_annotation(c.kind) ? "true" : "false");
        js << ",\"pins\":[";
        const auto pin_names = syms::pin_names(c.kind);
        const auto pin_offs = envlp::pin_offsets(c.kind);
        for (int pi = 0; pi < int(pin_offs.size()); ++pi) {
            envlp::Pt w = envlp::pin_world(c, pl, pi);
            if (pi) js << ",";
            js << "{\"i\":" << pi << ",\"x\":" << num(w.first)
               << ",\"y\":" << num(w.second) << ",\"name\":"
               << q(pi < int(pin_names.size()) ? pin_names[pi]
                                               : std::to_string(pi))
               << ",\"net\":"
               << q(rcp && pi < int(rcp->nodes.size()) ? rcp->nodes[pi] : "")
               << "}";
        }
        js << "]}";
    }
    js << "]";

    // --- wires
    js << ",\"wires\":[";
    for (size_t wi = 0; wi < g_doc.wires.size(); ++wi) {
        const envlp::Wire& w = g_doc.wires[wi];
        if (wi) js << ",";
        js << "{\"i\":" << wi << ",\"pts\":[";
        for (size_t k = 0; k < w.pts.size(); ++k) {
            if (k) js << ",";
            js << "[" << num(w.pts[k].first) << "," << num(w.pts[k].second) << "]";
        }
        js << "]";
        auto end = [&](const envlp::WireEnd& e) {
            if (e.kind == envlp::WireEnd::Kind::Pin)
                js << "{\"pin\":true,\"ref\":" << q(e.ref) << ",\"index\":" << e.pin
                   << "}";
            else
                js << "{\"pin\":false}";
        };
        js << ",\"a\":";
        end(w.a);
        js << ",\"b\":";
        end(w.b);
        js << ",\"net\":" << q(g_doc.net_name_of_wire(int(wi))) << "}";
    }
    js << "]";

    // --- labels
    js << ",\"labels\":[";
    for (size_t li = 0; li < g_doc.labels.size(); ++li) {
        const envlp::NetLabel& l = g_doc.labels[li];
        if (li) js << ",";
        js << "{\"i\":" << li << ",\"name\":" << q(l.name) << ",\"x\":"
           << num(l.pt.first) << ",\"y\":" << num(l.pt.second) << ",\"ax\":"
           << num(l.anchor.first) << ",\"ay\":" << num(l.anchor.second) << "}";
    }
    js << "]";

    // --- net list (for the highlight + the label UI)
    js << ",\"nets\":[";
    {
        bool f = true;
        for (const auto& kv : g_nets.name) {
            if (!f) js << ",";
            f = false;
            js << "{\"name\":" << q(kv.second) << "}";
        }
    }
    js << "]";

    // --- the components the engine wants selected (a paste)
    js << ",\"selected\":[";
    for (size_t i = 0; i < g_selected.size(); ++i) {
        if (i) js << ",";
        js << q(g_selected[i]);
    }
    js << "]";
    // --- the wire the last wire operation produced (after any joining), so
    // the front-end can keep extending the right one.
    js << ",\"last_wire\":" << g_last_wire;
    js << "}";
    return js.str();
}

} // namespace

extern "C" {

// Open (or clear) the document from .scx text and return the geometry. A
// failed parse keeps the current document intact: the error rides back
// inside the geometry response, so the front-end never blanks the sheet.
const char* envlp_doc_open(const char* scx) {
    if (scx && *scx) {
        envlp::Document nd;
        std::string err;
        if (!nd.deserialize(std::string(scx), err) && !err.empty())
            return err_geometry(err);
        g_doc = std::move(nd);
    } else {
        g_doc = envlp::Document();
    }
    return dup(geometry());
}

const char* envlp_doc_geometry() { return dup(geometry()); }

const char* envlp_doc_serialize() {
    return dup("{\"ok\":true,\"scx\":" + q(g_doc.serialize()) + "}");
}

    // The palette: one entry per placeable kind, with its display name and the
    // reference prefix the document will hand out. The order is the one the
    // palette shows: the passives and the transistors, then the amplifiers,
    // then the controlled sources together, then the ideal blocks.
const char* envlp_doc_palette() {
    std::ostringstream js;
    js << "{\"ok\":true,\"kinds\":[";
    bool first = true;
    auto emit = [&](syms::Kind k, const char* group) {
        if (!first) js << ",";
        first = false;
        js << "{\"token\":" << q(syms::kind_token(k)) << ",\"label\":"
           << q(syms::kind_display(k)) << ",\"prefix\":"
           << q(syms::ref_prefix(k)) << ",\"pins\":" << syms::pin_count(k)
           << ",\"group\":" << q(group) << "}";
    };
    // Electrical parts, in the order the palette has always shown them.
    for (syms::Kind k : {syms::Kind::R, syms::Kind::C, syms::Kind::L,
                         syms::Kind::V, syms::Kind::I, syms::Kind::D,
                         syms::Kind::NMOS, syms::Kind::PMOS, syms::Kind::NPN,
                         syms::Kind::PNP, syms::Kind::GND, syms::Kind::VDD,
                         syms::Kind::OPAMP, syms::Kind::OTA,
                         syms::Kind::FDOTA, syms::Kind::FDOPAMP,
                         syms::Kind::AMP, syms::Kind::GM,
                         syms::Kind::T, syms::Kind::K, syms::Kind::NULLOR,
                         syms::Kind::E, syms::Kind::G,
                         syms::Kind::CCCS, syms::Kind::CCVS,
                         syms::Kind::IS, syms::Kind::SBLK,
                         syms::Kind::BSUM, syms::Kind::BMUL})
        emit(k, "part");
    // Drawing/cosmetic notation: no pins, no netlist, no analysis. Text and
    // Pin are the two most-used annotation objects, so they lead the tab.
    for (syms::Kind k : {syms::Kind::ANNOT_TEXT, syms::Kind::ANNOT_PIN,
                         syms::Kind::ANNOT_PLUS, syms::Kind::ANNOT_MINUS,
                         syms::Kind::ANNOT_ARROW, syms::Kind::ANNOT_AND,
                         syms::Kind::ANNOT_OR, syms::Kind::ANNOT_NOT,
                         syms::Kind::ANNOT_NAND, syms::Kind::ANNOT_NOR,
                         syms::Kind::ANNOT_XOR, syms::Kind::ANNOT_XNOR,
                         syms::Kind::ANNOT_COMPARATOR,
                         syms::Kind::ANNOT_SWITCH, syms::Kind::ANNOT_SPDT,
                         syms::Kind::ANNOT_TGATE, syms::Kind::ANNOT_ADC,
                         syms::Kind::ANNOT_DAC, syms::Kind::ANNOT_SUM,
                         syms::Kind::ANNOT_MUL, syms::Kind::ANNOT_CIRCLE,
                         syms::Kind::ANNOT_RECT, syms::Kind::ANNOT_TRIANGLE,
                         syms::Kind::ANNOT_DIAMOND, syms::Kind::ANNOT_DOT})
        emit(k, "note");
    js << "]}";
    return dup(js.str());
}

void envlp_doc_undo() { g_doc.undo(); }
void envlp_doc_redo() { g_doc.redo(); }

// Apply a batch of edits. One undo step per batch.
const char* envlp_doc_set(const char* ops_json) {
    std::vector<std::map<std::string, std::string>> ops =
        parse_ops(ops_json ? ops_json : "[]");
    if (ops.empty()) return dup(geometry());

    // A gesture (a drag) brackets many small edits; they are one undo step.
    bool ended = false;
    for (const auto& o : ops) {
        const std::string op = get(o, "op");
        if (op == "begin") {
            if (!g_in_batch) {
                g_doc.push_undo();
                g_in_batch = true;
            }
        } else if (op == "end") {
            g_in_batch = false;
            ended = true;   // the closing call must not push another snapshot
        }
    }
    if (!g_in_batch && !ended) g_doc.push_undo();
    std::string error;
    for (const auto& o : ops) {
        const std::string op = get(o, "op");
        if (op == "add") {
            bool ok = false;
            syms::Kind k = kind_of(get(o, "kind"), ok);
            if (!ok) { error = "unknown component kind"; continue; }
            syms::Component c;
            c.kind = k;
            c.nodes.assign(syms::pin_count(k), "");
            c.value_text = get(o, "value");
            c.note_font_size = int(getn(o, "font_size", 14));
            c.note_align = get(o, "text_align", "cc");
            c.note_bold = getb(o, "bold", false);
            c.note_italic = getb(o, "italic", false);
            c.note_underline = getb(o, "underline", false);
            c.note_stroke = get(o, "stroke", "#10141a");
            c.note_fill = get(o, "fill", "#ffffff");
            c.note_filled = getb(o, "filled", false);
            c.note_w = getn(o, "w", 0);
            c.note_h = getn(o, "h", 0);
            if (c.note_w <= 0) c.note_w = 44;
            if (c.note_h <= 0)
                c.note_h = (k == syms::Kind::ANNOT_CIRCLE ||
                            k == syms::Kind::ANNOT_DIAMOND) ? 44 :
                           (k == syms::Kind::ANNOT_TRIANGLE ? 38 : 32);
            c.note_opacity = int(std::max(0.0, std::min(100.0,
                                                    getn(o, "opacity", 100))));
            c.note_arrow_start = getb(o, "arrow_start", false);
            c.note_arrow_end = getb(o, "arrow_end", true);
            c.note_layer = get(o, "layer", "foreground");
            if (is_shape_kind(k))
                c.note_order = next_shape_order(
                    c.note_layer == "background" ? "background" : "foreground");
            c.sum_subtract_b = getb(o, "subtract", false);
            {
                const std::string raw = get(o, "poly");
                size_t start = 0;
                while (start < raw.size()) {
                    size_t semi = raw.find(';', start);
                    c.poly_coeffs.push_back(raw.substr(
                        start, semi == std::string::npos ? std::string::npos
                                                         : semi - start));
                    if (semi == std::string::npos) break;
                    start = semi + 1;
                }
                if (c.poly_coeffs.empty() &&
                    (k == syms::Kind::IS || k == syms::Kind::SBLK))
                    c.poly_coeffs = {"0", "1"};
            }
            {
                const std::string raw = get(o, "points");
                size_t start = 0;
                while (start < raw.size()) {
                    size_t semi = raw.find(';', start);
                    std::string item = raw.substr(start, semi == std::string::npos
                                                            ? std::string::npos
                                                            : semi - start);
                    const size_t comma = item.find(',');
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
            const std::string ref = g_doc.add(c, getn(o, "x", 0), getn(o, "y", 0));
            // The orientation of the placed part (the ghost's rotation and
            // flips), so the browser can place a part the way the desktop's
            // ghost does.
            auto it = g_doc.placements.find(ref);
            if (it != g_doc.placements.end()) {
                it->second.rot = int(getn(o, "rot", 0)) % 360;
                if (it->second.rot < 0) it->second.rot += 360;
                it->second.flip_h = getb(o, "flip_h", false);
                it->second.flip_v = getb(o, "flip_v", false);
            }
            auto_connect_refs({ref});
        } else if (op == "remove") {
            g_doc.remove(get(o, "ref"));
        } else if (op == "move") {
            auto it = g_doc.placements.find(get(o, "ref"));
            if (it != g_doc.placements.end()) {
                it->second.x = std::round(getn(o, "x", it->second.x) / 5.0) * 5.0;
                it->second.y = std::round(getn(o, "y", it->second.y) / 5.0) * 5.0;
            }
            g_doc.sync_wire_endpoints();
            auto_connect_refs({get(o, "ref")});
        } else if (op == "nudge") {
            // relative move, used while dragging a component
            auto it = g_doc.placements.find(get(o, "ref"));
            if (it != g_doc.placements.end()) {
                it->second.x += getn(o, "dx", 0);
                it->second.y += getn(o, "dy", 0);
                it->second.x = std::round(it->second.x / 5.0) * 5.0;
                it->second.y = std::round(it->second.y / 5.0) * 5.0;
            }
            g_doc.sync_wire_endpoints();
            auto_connect_refs({get(o, "ref")});
        } else if (op == "rotate") {
            auto it = g_doc.placements.find(get(o, "ref"));
            if (it != g_doc.placements.end()) {
                int d = int(getn(o, "dir", 1));
                it->second.rot = ((it->second.rot + (d > 0 ? 90 : -90)) % 360 + 360) % 360;
            }
            g_doc.sync_wire_endpoints();
            auto_connect_refs({get(o, "ref")});
        } else if (op == "flip") {
            auto it = g_doc.placements.find(get(o, "ref"));
            if (it != g_doc.placements.end()) {
                if (get(o, "axis") == "v") it->second.flip_v = !it->second.flip_v;
                else it->second.flip_h = !it->second.flip_h;
            }
            g_doc.sync_wire_endpoints();
            auto_connect_refs({get(o, "ref")});
        } else if (op == "value") {
            syms::Component* c = nullptr;
            for (auto& cc : g_doc.circuit.comps)
                if (cc.ref == get(o, "ref")) c = &cc;
            if (c) {
                // The field: the value itself, or a source's DC / AC level.
                const std::string field = get(o, "field", "value");
                if (field == "dc") c->dc_text = get(o, "text");
                else if (field == "ac") c->ac_text = get(o, "text");
                else c->value_text = get(o, "text");
            }
        } else if (op == "label_offset") {
            syms::Component* c = nullptr;
            for (auto& cc : g_doc.circuit.comps)
                if (cc.ref == get(o, "ref")) c = &cc;
            if (c) {
                c->label_dx = getn(o, "x", 0.0);
                c->label_dy = getn(o, "y", 0.0);
            }
        } else if (op == "value_offset") {
            syms::Component* c = nullptr;
            for (auto& cc : g_doc.circuit.comps)
                if (cc.ref == get(o, "ref")) c = &cc;
            if (c) {
                c->value_dx = getn(o, "x", 0.0);
                c->value_dy = getn(o, "y", 0.0);
            }
        } else if (op == "rename") {
            std::string err;
            if (!g_doc.rename_component(get(o, "ref"), get(o, "name"), err))
                error = err;
        } else if (op == "show_ref") {
            const std::string ref = get(o, "ref");
            for (auto& c : g_doc.circuit.comps) {
                if (c.ref != ref) continue;
                c.show_ref = getb(o, "on", true);
            }
            g_doc.dirty = true;
        } else if (op == "show_value") {
            const std::string ref = get(o, "ref");
            for (auto& c : g_doc.circuit.comps) {
                if (c.ref != ref) continue;
                c.show_value = getb(o, "on", false);
            }
            g_doc.dirty = true;
        } else if (op == "ref_font") {
            const std::string ref = get(o, "ref");
            for (auto& c : g_doc.circuit.comps) {
                if (c.ref != ref) continue;
                long n = std::lround(getn(o, "value", c.ref_font_size));
                c.ref_font_size = int(std::max(6L, std::min(72L, n)));
            }
            g_doc.dirty = true;
        } else if (op == "mirror") {
            syms::Component* c = nullptr;
            for (auto& cc : g_doc.circuit.comps)
                if (cc.ref == get(o, "ref")) c = &cc;
            if (c) {
                c->mirror_ref = get(o, "unit");
                c->mirror_mult = std::max(1, int(getn(o, "mult", 1)));
                c->mirror_den = std::max(1, int(getn(o, "den", 1)));
            }
        } else if (op == "wire") {
            envlp::Wire w;
            envlp::Pt a{getn(o, "x0", 0), getn(o, "y0", 0)};
            envlp::Pt b{getn(o, "x1", 0), getn(o, "y1", 0)};
            // The route is orthogonal, like the desktop's: the corner is the
            // horizontal-first or the vertical-first leg, and Space swaps it.
            // The corner sits *between* the two ends.
            const bool corner = std::fabs(b.first - a.first) > 1e-9 &&
                                std::fabs(b.second - a.second) > 1e-9;
            if (corner && getb(o, "h_first", true))
                w.pts = {a, envlp::Pt{b.first, a.second}, b};
            else if (corner)
                w.pts = {a, envlp::Pt{a.first, b.second}, b};
            else
                w.pts = {a, b};
            if (get(o, "start_pin") == "true") {
                w.a.kind = envlp::WireEnd::Kind::Pin;
                w.a.ref = get(o, "start_ref");
                w.a.pin = int(getn(o, "start_index", 0));
            } else {
                w.a.kind = envlp::WireEnd::Kind::Free;
            }
            if (get(o, "end_pin") == "true") {
                w.b.kind = envlp::WireEnd::Kind::Pin;
                w.b.ref = get(o, "end_ref");
                w.b.pin = int(getn(o, "end_index", 0));
            } else {
                w.b.kind = envlp::WireEnd::Kind::Free;
            }
            if (w.pts.size() > 2)
                w.waypoints.assign(w.pts.begin() + 1, w.pts.end() - 1);
            g_doc.bind_wire_ends(w);
            g_doc.wires.push_back(w);
            g_doc.sync_wire_endpoints();
            // Remember which wire was just created so the front-end can keep
            // extending it. End-to-end neighbours are joined when the wire is
            // finished (the `join` op), not after every segment.
            g_last_wire = int(g_doc.wires.size()) - 1;
        } else if (op == "wire_extend") {
            // Continue the wire that is being drawn: append the routed
            // segment (the desktop extends one wire, it does not start a new
            // one for every click).
            const int wi = int(getn(o, "wire", -1));
            if (wi < 0 || wi >= int(g_doc.wires.size())) {
                error = "no such wire";
                continue;
            }
            envlp::Wire& w = g_doc.wires[wi];
            if (w.pts.empty()) continue;
            const envlp::Pt last = w.pts.back();
            const envlp::Pt b{getn(o, "x", 0), getn(o, "y", 0)};
            if (std::fabs(b.first - last.first) > 1e-9 &&
                std::fabs(b.second - last.second) > 1e-9) {
                if (getb(o, "h_first", true))
                    w.pts.push_back(envlp::Pt{b.first, last.second});
                else
                    w.pts.push_back(envlp::Pt{last.first, b.second});
            }
            w.pts.push_back(b);
            std::vector<envlp::Pt> old_wp = w.waypoints;
            if (w.pts.size() > 2)
                w.waypoints.assign(w.pts.begin() + 1, w.pts.end() - 1);
            else
                w.waypoints.clear();
            g_doc.remap_pin_points(w, old_wp);
            if (get(o, "end_pin") == "true") {
                w.b.kind = envlp::WireEnd::Kind::Pin;
                w.b.ref = get(o, "end_ref");
                w.b.pin = int(getn(o, "end_index", 0));
            }
            g_doc.bind_wire_ends(w);
            g_doc.sync_wire_endpoints();
            g_last_wire = wi;
        } else if (op == "join") {
            // Finish the wire being drawn: if it meets another wire end to
            // end, the two become one shape (Virtuoso). This is done when the
            // wire is finished rather than after every segment so a route can
            // still be drawn from an existing endpoint and then merged.
            const int wi = int(getn(o, "wire", -1));
            if (wi < 0 || wi >= int(g_doc.wires.size())) {
                error = "no such wire";
                continue;
            }
            g_doc.join_with_neighbours(wi);
            // A global normalisation pass merges every collinear overlap,
            // including L+L and interior segment overlaps that the pairwise
            // join cannot express as one polyline.
            g_doc.normalize_wire_geometry();
            g_doc.sync_wire_endpoints();
            // The pass rebuilds the wire list, so the old drawing index is
            // meaningless; the front-end is finishing the wire anyway.
            g_last_wire = -1;
        } else if (op == "move_wire") {
            // Drag a wire (or one of its segments). A segment moves
            // perpendicular to itself, so its neighbours stretch instead of
            // the whole route going diagonal, and a pin-bound end gets a jog
            // inserted beside the pin -- the desktop's behaviour.
            const int wi = int(getn(o, "wire", -1));
            if (wi < 0 || wi >= int(g_doc.wires.size())) {
                error = "no such wire";
                continue;
            }
            const int seg = int(getn(o, "seg", -1));
            double dx = getn(o, "dx", 0);
            double dy = getn(o, "dy", 0);
            envlp::Wire& w = g_doc.wires[wi];
            const size_t npts = w.pts.size();
            if (npts < 2) continue;
            const bool segment = (seg >= 0 && seg + 1 < int(npts));
            int seg_a = -1, seg_b = -1;
            if (segment) {
                seg_a = seg;
                seg_b = seg + 1;
                const envlp::Pt& sa = w.pts[seg_a];
                const envlp::Pt& sb = w.pts[seg_b];
                const bool horizontal =
                    std::fabs(sa.second - sb.second) < std::fabs(sa.first - sb.first);
                if (horizontal) dx = 0.0;
                else dy = 0.0;
            }
            const bool a_pin = (w.a.kind == envlp::WireEnd::Kind::Pin);
            const bool b_pin = (w.b.kind == envlp::WireEnd::Kind::Pin);
            // Whole-wire translation for a group move. Pin-bound ends stay on
            // their components (their move already snapped them there); the
            // authored bends and any free end translate with the group. This
            // avoids the segment-drag behaviour of inserting a jog at a pin.
            if (!segment && getb(o, "move_pins", false)) {
                // Translate the authored bends, not the generated corners that
                // a previous sync may have inserted. Pin ends stay on their
                // components; free ends translate with the group.
                for (auto& wp : w.waypoints) {
                    wp.first += dx;
                    wp.second += dy;
                }
                if (!a_pin && !w.pts.empty()) {
                    w.pts.front().first += dx;
                    w.pts.front().second += dy;
                }
                if (!b_pin && !w.pts.empty()) {
                    w.pts.back().first += dx;
                    w.pts.back().second += dy;
                }
                g_doc.sync_label_anchors();
                g_doc.dirty = true;
                continue;
            }
            const std::vector<envlp::Pt> backup = w.pts;
            std::vector<envlp::Pt> nw;
            nw.reserve(backup.size() + 2);
            for (size_t k = 0; k < npts; ++k) {
                envlp::Pt p = backup[k];
                const bool moved_k = !segment || int(k) == seg_a || int(k) == seg_b;
                const bool pin_k = (k == 0 && a_pin) || (k + 1 == npts && b_pin);
                if (moved_k && pin_k) {
                    envlp::Pt m{p.first + dx, p.second + dy};
                    if (k == 0) {
                        nw.push_back(p);
                        nw.push_back(m);
                    } else {
                        nw.push_back(m);
                        nw.push_back(p);
                    }
                } else {
                    if (moved_k) {
                        p.first += dx;
                        p.second += dy;
                    }
                    nw.push_back(p);
                }
            }
            // Other wires that share a moved vertex follow it.
            std::map<std::pair<double, double>, envlp::Pt> moved;
            for (size_t k = 0; k < npts; ++k) {
                if (segment && int(k) != seg_a && int(k) != seg_b) continue;
                const bool pin_k = (k == 0 && a_pin) || (k + 1 == npts && b_pin);
                if (pin_k) continue;
                const envlp::Pt o = backup[k];
                if (dx != 0.0 || dy != 0.0)
                    moved[{o.first, o.second}] = envlp::Pt{o.first + dx, o.second + dy};
            }
            std::vector<envlp::Pt> old_wp = w.waypoints;
            w.pts = nw;
            if (nw.size() > 2) w.waypoints.assign(nw.begin() + 1, nw.end() - 1);
            else w.waypoints.clear();
            g_doc.remap_pin_points(w, old_wp);
            for (size_t other = 0; other < g_doc.wires.size(); ++other) {
                if (int(other) == wi) continue;
                envlp::Wire& ow = g_doc.wires[other];
                bool any = false;
                for (auto& v : ow.pts) {
                    auto it = moved.find({v.first, v.second});
                    if (it != moved.end()) {
                        v = it->second;
                        any = true;
                    }
                }
                if (any) {
                    std::vector<envlp::Pt> old_wp = ow.waypoints;
                    if (ow.pts.size() > 2)
                        ow.waypoints.assign(ow.pts.begin() + 1, ow.pts.end() - 1);
                    else
                        ow.waypoints.clear();
                    g_doc.remap_pin_points(ow, old_wp);
                }
            }
            g_doc.sync_label_anchors();
        } else if (op == "move_vertex") {
            // Drag a wire's *vertex* (Virtuoso corner grab): move one authored
            // vertex by (dx, dy). `carry` lists the other wires' vertices
            // ("w:v,w:v") and `labels` the label indices ("i,i") that shared
            // the vertex when the drag began; they move by the same step, by
            // identity, so a long drag never freezes on a coordinate that has
            // already moved. A pin-bound vertex (a bound end or an interior
            // pin point) does not move -- the pin stays where it is.
            const int wi = int(getn(o, "wire", -1));
            const int k = int(getn(o, "vertex", -1));
            if (wi < 0 || wi >= int(g_doc.wires.size())) {
                error = "no such wire";
                continue;
            }
            envlp::Wire& w = g_doc.wires[wi];
            if (k < 0 || k >= int(w.pts.size()) || w.pts.size() < 2) {
                error = "no such vertex";
                continue;
            }
            const size_t n = w.pts.size();
            if (k == 0 && w.a.kind == envlp::WireEnd::Kind::Pin) continue;
            if (k + 1 == n && w.b.kind == envlp::WireEnd::Kind::Pin) continue;
            bool interior_pin = false;
            for (const auto& pp : w.pin_points)
                if (pp.waypoint == k - 1) { interior_pin = true; break; }
            if (interior_pin) continue;
            const double dx = getn(o, "dx", 0);
            const double dy = getn(o, "dy", 0);
            if (dx == 0.0 && dy == 0.0) continue;
            // Keep the pts <-> waypoints invariant before the edit.
            if (n != w.waypoints.size() + 2)
                w.waypoints.assign(w.pts.begin() + 1, w.pts.end() - 1);
            w.pts[k].first += dx;
            w.pts[k].second += dy;
            if (k > 0 && k + 1 < int(n) && k - 1 < int(w.waypoints.size())) {
                w.waypoints[k - 1].first += dx;
                w.waypoints[k - 1].second += dy;
            }
            // Carry: the other wires' vertices, by identity.
            auto move_step = [&](envlp::Wire& ow, int v) {
                if (v < 0 || v >= int(ow.pts.size())) return;
                const size_t m = ow.pts.size();
                if (v == 0 && ow.a.kind == envlp::WireEnd::Kind::Pin) return;
                if (v + 1 == m && ow.b.kind == envlp::WireEnd::Kind::Pin)
                    return;
                bool oip = false;
                for (const auto& pp : ow.pin_points)
                    if (pp.waypoint == v - 1) { oip = true; break; }
                if (oip) return;
                ow.pts[v].first += dx;
                ow.pts[v].second += dy;
                if (v > 0 && v + 1 < int(m) && v - 1 < int(ow.waypoints.size())) {
                    ow.waypoints[v - 1].first += dx;
                    ow.waypoints[v - 1].second += dy;
                }
            };
            const std::string carry = get(o, "carry");
            size_t pos = 0;
            while (pos < carry.size()) {
                size_t comma = carry.find(',', pos);
                std::string item = carry.substr(
                    pos, comma == std::string::npos ? std::string::npos
                                                    : comma - pos);
                pos = comma == std::string::npos ? carry.size() : comma + 1;
                size_t colon = item.find(':');
                if (colon == std::string::npos) continue;
                int j = std::atoi(item.substr(0, colon).c_str());
                int v = std::atoi(item.substr(colon + 1).c_str());
                if (j < 0 || j >= int(g_doc.wires.size())) continue;
                move_step(g_doc.wires[j], v);
            }
            // Carry: the labels anchored on the vertex follow it.
            const std::string litems = get(o, "labels");
            pos = 0;
            while (pos < litems.size()) {
                size_t comma = litems.find(',', pos);
                std::string item = litems.substr(
                    pos, comma == std::string::npos ? std::string::npos
                                                    : comma - pos);
                pos = comma == std::string::npos ? litems.size() : comma + 1;
                if (item.empty()) continue;
                int li = std::atoi(item.c_str());
                if (li < 0 || li >= int(g_doc.labels.size())) continue;
                envlp::NetLabel& l = g_doc.labels[li];
                l.anchor.first += dx;
                l.anchor.second += dy;
                l.pt.first += dx;
                l.pt.second += dy;
            }
            g_doc.sync_label_anchors();
            g_doc.dirty = true;
        } else if (op == "links") {
            // The two inductors a coupling marker ties together.
            const std::string ref = get(o, "ref");
            for (auto& c : g_doc.circuit.comps) {
                if (c.ref != ref) continue;
                c.links.clear();
                const std::string a = get(o, "a"), b = get(o, "b");
                if (!a.empty()) c.links.push_back(a);
                if (!b.empty()) c.links.push_back(b);
            }
            g_doc.dirty = true;
        } else if (op == "param") {
            // A model parameter's value (a parasitic, gm, ro, ...).
            const std::string ref = get(o, "ref");
            for (auto& c : g_doc.circuit.comps) {
                if (c.ref != ref) continue;
                c.param_text[get(o, "name")] = get(o, "text");
            }
            g_doc.dirty = true;
        } else if (op == "param_on") {
            const std::string ref = get(o, "ref");
            for (auto& c : g_doc.circuit.comps) {
                if (c.ref != ref) continue;
                c.param_on[get(o, "name")] = getb(o, "on", true);
            }
            g_doc.dirty = true;
        } else if (op == "param_show") {
            const std::string ref = get(o, "ref");
            for (auto& c : g_doc.circuit.comps) {
                if (c.ref != ref) continue;
                c.param_show[get(o, "name")] = getb(o, "on", false);
            }
            g_doc.dirty = true;
        } else if (op == "note") {
            // Presentation of a cosmetic text note or port label.
            const std::string ref = get(o, "ref");
            const std::string field = get(o, "field");
            for (auto& c : g_doc.circuit.comps) {
                if (c.ref != ref) continue;
                if (field == "font_size") {
                    long n = std::lround(getn(o, "value", c.note_font_size));
                    c.note_font_size = int(std::max(6L, std::min(72L, n)));
                } else if (field == "align") {
                    c.note_align = get(o, "value", c.note_align);
                } else if (field == "bold") {
                    c.note_bold = getb(o, "value", false);
                } else if (field == "italic") {
                    c.note_italic = getb(o, "value", false);
                } else if (field == "underline") {
                    c.note_underline = getb(o, "value", false);
                } else if (field == "stroke") {
                    c.note_stroke = get(o, "value", "#10141a");
                } else if (field == "fill") {
                    c.note_fill = get(o, "value", "#ffffff");
                } else if (field == "filled") {
                    c.note_filled = getb(o, "value", false);
                } else if (field == "arrow_start") {
                    c.note_arrow_start = getb(o, "value", false);
                } else if (field == "arrow_end") {
                    c.note_arrow_end = getb(o, "value", true);
                } else if (field == "w") {
                    c.note_w = std::max(6.0, getn(o, "value", c.note_w));
                } else if (field == "h") {
                    c.note_h = std::max(6.0, getn(o, "value", c.note_h));
                } else if (field == "opacity") {
                    c.note_opacity = int(std::max(0.0, std::min(
                        100.0, getn(o, "value", c.note_opacity))));
                } else if (field == "layer") {
                    const std::string layer = get(o, "value", "foreground");
                    if (is_shape_kind(c.kind)) {
                        if ((c.note_layer == "background" ? "background" :
                             "foreground") != layer)
                            place_shape_on_layer(c, layer);
                    } else {
                        c.note_layer = layer;
                    }
                } else if (field == "poly") {
                    c.poly_coeffs.clear();
                    const std::string raw = get(o, "value");
                    size_t start = 0;
                    while (start < raw.size()) {
                        size_t semi = raw.find(';', start);
                        c.poly_coeffs.push_back(raw.substr(
                            start, semi == std::string::npos
                                       ? std::string::npos : semi - start));
                        if (semi == std::string::npos) break;
                        start = semi + 1;
                    }
                } else if (field == "subtract") {
                    c.sum_subtract_b = getb(o, "value", false);
                }
            }
            g_doc.dirty = true;
        } else if (op == "shape_geom") {
            // Resize handles move the centre and the two half-extents together.
            const std::string ref = get(o, "ref");
            syms::Component* c = nullptr;
            for (auto& cc : g_doc.circuit.comps)
                if (cc.ref == ref) { c = &cc; break; }
            if (c && is_shape_kind(c->kind)) {
                auto it = g_doc.placements.find(ref);
                if (it != g_doc.placements.end()) {
                    it->second.x = getn(o, "x", it->second.x);
                    it->second.y = getn(o, "y", it->second.y);
                }
                c->note_w = std::max(6.0, getn(o, "w", c->note_w));
                c->note_h = std::max(6.0, getn(o, "h", c->note_h));
                g_doc.dirty = true;
            }
        } else if (op == "shape_order") {
            move_shape_order(get(o, "ref"), int(getn(o, "dir", 1)));
        } else if (op == "copy") {
            // Copy the selected components (and the wires that connect only
            // them) into the clipboard.
            g_clip_comps.clear();
            g_clip_wires.clear();
            std::vector<std::string> refs;
            const std::string list = get(o, "refs");
            size_t pos = 0;
            while (pos < list.size()) {
                size_t comma = list.find(',', pos);
                if (comma == std::string::npos) comma = list.size();
                const std::string r = list.substr(pos, comma - pos);
                if (!r.empty()) refs.push_back(r);
                pos = comma + 1;
            }
            for (const auto& r : refs) {
                const syms::Component* c = g_doc.circuit.find(r);
                auto pl = g_doc.placements.find(r);
                if (!c || pl == g_doc.placements.end()) continue;
                g_clip_comps.push_back({*c, pl->second});
            }
            for (const auto& w : g_doc.wires) {
                auto pin_in = [&](const envlp::WireEnd& e) {
                    if (e.kind != envlp::WireEnd::Kind::Pin) return false;
                    for (const auto& r : refs) if (r == e.ref) return true;
                    return false;
                };
                if (pin_in(w.a) && pin_in(w.b))
                    g_clip_wires.push_back({w.pts, w.a, w.b, w.waypoints,
                                            w.pin_points});
            }
        } else if (op == "paste") {
            // Paste the clipboard at the cursor: new references, the wires
            // rebound to the new pins, and the mirror fields carried over.
            if (g_clip_comps.empty()) continue;
            const envlp::Pt at{getn(o, "x", 0), getn(o, "y", 0)};
            double ox = 1e300, oy = 1e300;
            for (const auto& cc : g_clip_comps) {
                ox = std::min(ox, cc.place.x);
                oy = std::min(oy, cc.place.y);
            }
            const double dx = at.first - ox, dy = at.second - oy;
            std::map<std::string, std::string> remap;
            std::vector<std::string> new_refs;
            for (const auto& cc : g_clip_comps) {
                const std::string nr =
                    g_doc.add(cc.comp, cc.place.x + dx, cc.place.y + dy);
                auto pl = g_doc.placements.find(nr);
                if (pl != g_doc.placements.end()) {
                    pl->second.rot = cc.place.rot;
                    pl->second.flip_h = cc.place.flip_h;
                    pl->second.flip_v = cc.place.flip_v;
                }
                remap[cc.comp.ref] = nr;
                new_refs.push_back(nr);
            }
            // A pasted copy of a unit points at the pasted unit, not the old one.
            for (const auto& r : new_refs) {
                for (auto& dst : g_doc.circuit.comps) {
                    if (dst.ref != r) continue;
                    if (!dst.mirror_ref.empty() && remap.count(dst.mirror_ref))
                        dst.mirror_ref = remap[dst.mirror_ref];
                }
            }
            for (const auto& cw : g_clip_wires) {
                envlp::Wire w;
                w.pts = cw.pts;
                for (auto& p : w.pts) {
                    p.first += dx;
                    p.second += dy;
                }
                // The authored bends travel with the route, so the next
                // sync rebuilds the same shape instead of a fresh corner.
                w.waypoints = cw.waypoints;
                for (auto& p : w.waypoints) {
                    p.first += dx;
                    p.second += dy;
                }
                w.a = cw.a;
                w.b = cw.b;
                if (w.a.kind == envlp::WireEnd::Kind::Pin && remap.count(w.a.ref))
                    w.a.ref = remap[w.a.ref];
                if (w.b.kind == envlp::WireEnd::Kind::Pin && remap.count(w.b.ref))
                    w.b.ref = remap[w.b.ref];
                w.pin_points = cw.pin_points;
                for (auto& pp : w.pin_points)
                    if (pp.end.kind == envlp::WireEnd::Kind::Pin &&
                        remap.count(pp.end.ref))
                        pp.end.ref = remap[pp.end.ref];
                g_doc.bind_wire_ends(w);
                g_doc.wires.push_back(w);
            }
            // The new components are selected, so they can be moved at once.
            g_selected.clear();
            for (const auto& r : new_refs) g_selected.push_back(r);
            auto_connect_refs(new_refs);
        } else if (op == "delete_wire") {
            g_doc.remove_wire(int(getn(o, "i", -1)));
        } else if (op == "label") {
            int wi = int(getn(o, "i", -1));
            if (wi < 0 || wi >= int(g_doc.wires.size())) {
                error = "no such wire";
                continue;
            }
            int li = g_doc.ensure_label_on_wire(wi, envlp::Pt{getn(o, "x", 0),
                                                             getn(o, "y", 0)});
            if (li >= 0 && li < int(g_doc.labels.size()))
                g_doc.labels[li].name = get(o, "name");
        } else if (op == "move_label") {
            int li = int(getn(o, "i", -1));
            if (li < 0 || li >= int(g_doc.labels.size())) {
                error = "no such label";
                continue;
            }
            g_doc.labels[li].pt = {getn(o, "x", g_doc.labels[li].pt.first),
                                   getn(o, "y", g_doc.labels[li].pt.second)};
            g_doc.dirty = true;
        } else if (op == "rename_label") {
            int li = int(getn(o, "i", -1));
            if (li < 0 || li >= int(g_doc.labels.size())) {
                error = "no such label";
                continue;
            }
            g_doc.labels[li].name = get(o, "name");
            g_doc.dirty = true;
        } else if (op == "label_font") {
            int li = int(getn(o, "i", -1));
            if (li < 0 || li >= int(g_doc.labels.size())) {
                error = "no such label";
                continue;
            }
            g_doc.labels[li].font_size =
                std::max(6, std::min(96, int(getn(o, "size", 9))));
            g_doc.dirty = true;
        } else if (op == "delete_label") {
            int li = int(getn(o, "i", -1));
            if (li >= 0 && li < int(g_doc.labels.size()))
                g_doc.labels.erase(g_doc.labels.begin() + li);
        } else if (op == "prune") {
            g_doc.prune_orphan_labels();
        } else if (op == "clear") {
            // Start from an empty sheet: the page boots with a demo circuit,
            // and an agent building a schematic wants a known blank state.
            g_doc = envlp::Document();
        } else if (op == "dirty") {
            g_doc.dirty = getb(o, "value", true);
        }
    }
    if (!error.empty()) return err_geometry(error);
    if (ended) {
        // Releasing a drag: re-derive every route from the bindings and the
        // authored waypoints, so a vertex drag's stretched legs settle into
        // clean orthogonal wiring (the desktop does this on mouse-up too).
        g_doc.sync_wire_endpoints();
        g_doc.sync_label_anchors();
    }
    return dup(geometry());
}

} // extern "C"

