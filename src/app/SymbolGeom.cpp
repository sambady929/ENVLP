// Pure-geometry helpers for component symbols (no wxWidgets dependency).
// Used by Document (net resolution), the canvas (hit-testing), and the symbol
// renderer.
#include "SymbolGeom.h"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace envlp {

using syms::Kind;

std::vector<Pt> pin_offsets(Kind k) {
    switch (k) {
    case Kind::R:
    case Kind::C:
    case Kind::L:
        return {{-30, 0}, {30, 0}};
    // V and I are drawn vertical (rotated 90 deg CCW): +/head up, -/tail down
    case Kind::V:
        return {{0, -30}, {0, 30}}; // + , -
    case Kind::I:
        return {{0, -30}, {0, 30}}; // head , tail
    case Kind::D:
        return {{-30, 0}, {30, 0}}; // A , K
    case Kind::IS:
    case Kind::SBLK:
        return {{-40, 0}, {40, 0}}; // in , out
    case Kind::BSUM:
    case Kind::BMUL:
        return {{-30, 0}, {0, 20}, {30, 0}}; // A , B , Y
    case Kind::AMP:
    case Kind::GM:
        return {{-30, 0}, {30, 0}}; // in , out
    case Kind::E:
    case Kind::G:
        // out+ , out- , ctrl+ , ctrl-   (output port on the right, the
        // control side on the left -- matches the drawn polarity marks)
        return {{40, -10}, {40, 10}, {-40, -10}, {-40, 10}};
    case Kind::CCCS:
    case Kind::CCVS:
        // ctrl+ , ctrl- , out+ , out- -- the opposite pin order to E/G, so
        // the control side (the input port, drawn with its polarity marks
        // on the left) gets the left-hand offsets.
        return {{-40, -10}, {-40, 10}, {40, -10}, {40, 10}};
    case Kind::NULLOR:
        // in+ , in- , out+ , out-   (nullator input port on the left, norator
        // output port on the right -- a boxed two-port like the sources above)
        return {{-40, -10}, {-40, 10}, {40, -10}, {40, 10}};
    case Kind::NMOS:
        // D , G , S  (D top, S bottom)
        return {{0, -40}, {-40, 0}, {0, 40}};
    case Kind::PMOS:
        // flipped vertically: S (with the arrow) on top, D on the bottom
        return {{0, 40}, {-40, 0}, {0, -40}};
    case Kind::NPN:
        // C , B , E  (C top, E bottom)
        return {{0, -40}, {-40, 0}, {0, 40}};
    case Kind::PNP:
        // flipped vertically: E (with the arrow) on top, C on the bottom
        return {{0, 40}, {-40, 0}, {0, -40}};
    case Kind::GND:
    case Kind::VDD:
        return {{0, 0}};
    case Kind::T:
        // p+ , p- , s+ , s-
        return {{-34, -20}, {-34, 20}, {34, -20}, {34, 20}};
    case Kind::OPAMP:
        // in+ , in- , out. The inputs sit at +/-10 (one grid step) so a
        // grid-placed op-amp lands its pins on the grid too.
        return {{-40, -10}, {-40, 10}, {40, 0}};
    case Kind::OTA:
        // in+ , in- , out on the transconductance trapezoid: the inputs
        // sit on the tall left side, the output on the short right one.
        return {{-30, -10}, {-30, 10}, {30, 0}};
    case Kind::FDOTA:
        // in+ , in- , out+ , out-
        return {{-30, -10}, {-30, 10}, {30, 10}, {30, -10}};
    case Kind::FDOPAMP:
        // in+ , in- , out+ , out-.
        //
        // The outputs are deliberately *sign-swapped* vertically against the
        // inputs (out- above, out+ below), which is the standard fully
        // differential amplifier convention: each feedback resistor then runs
        // straight across the symbol from an input to the output it feeds back
        // to (out+ -> in-, out- -> in+). Drawing them the other way forces the
        // feedback to cross, which is why an FD amp drawn "normally" ends up
        // mis-wired.
        return {{-40, -10}, {-40, 10}, {34, 10}, {34, -10}};
    case Kind::K:
        return {};
    // The component-like notation still has connection points: they can be
    // wired for drawing, but electrical_pin_offsets() keeps them out of the
    // netlist. The dot/arrow/text/plus/minus stay pin-free.
    case Kind::ANNOT_AND:
    case Kind::ANNOT_OR: return {{-30, -10}, {-30, 10}, {20, 0}};
    case Kind::ANNOT_NAND:
    case Kind::ANNOT_NOR:
    case Kind::ANNOT_XOR:
    case Kind::ANNOT_XNOR: return {{-30, -10}, {-30, 10}, {30, 0}};
    case Kind::ANNOT_NOT: return {{-30, 0}, {20, 0}};
    case Kind::ANNOT_ADC: return {{-50, 0}, {40, 0}};
    case Kind::ANNOT_DAC: return {{-40, 0}, {50, 0}};
    case Kind::ANNOT_SWITCH: return {{-20, 0}, {20, 0}};
    case Kind::ANNOT_SPDT: return {{-20, 0}, {20, -10}, {20, 10}};
    case Kind::ANNOT_TGATE: return {{-30, 0}, {30, 0}, {0, -30}, {0, 30}};
    case Kind::ANNOT_COMPARATOR: return {{-40, -10}, {-40, 10}, {30, 0}};
    case Kind::ANNOT_SUM:
    case Kind::ANNOT_MUL: return {{-20, 0}, {0, 20}, {20, 0}};
    case Kind::ANNOT_PIN: return {{0, 15}};
    default:
        return {}; // arrow/text/plus/minus/dot have no connection points
    }
}

std::vector<Pt> electrical_pin_offsets(Kind k) {
    if (syms::is_annotation(k)) return {};
    return pin_offsets(k);
}

Pt rotate_pt(Pt p, int rot) {
    switch (((rot % 360) + 360) % 360) {
    case 90:  return {p.second, -p.first};
    case 180: return {-p.first, -p.second};
    case 270: return {-p.second, p.first};
    default:  return p;
    }
}

Pt transform_pt(Pt p, const Placement& pl) {
    if (pl.flip_h) p.first = -p.first;
    if (pl.flip_v) p.second = -p.second;
    return rotate_pt(p, pl.rot);
}

Pt annotation_transform_pt(Pt p, const Placement& pl) {
    if (pl.flip_h) p.first = -p.first;
    if (pl.flip_v) p.second = -p.second;
    const double a = pl.rot * M_PI / 180.0;
    const double c = std::cos(a), s = std::sin(a);
    return {p.first * c - p.second * s, p.first * s + p.second * c};
}

Pt pin_world(const syms::Component& c, const Placement& pl, int pin_index) {
    auto offs = pin_offsets(c.kind);
    if (pin_index < 0 || pin_index >= int(offs.size())) return {pl.x, pl.y};
    Pt r = syms::is_annotation(c.kind) ? annotation_transform_pt(offs[pin_index], pl)
                                       : transform_pt(offs[pin_index], pl);
    return {pl.x + r.first, pl.y + r.second};
}

Pt pin_outward(const syms::Component& c, const Placement& pl, int pin_index) {
    // Local-frame outward direction per kind/pin. This mirrors analog-canvas's
    // SymbolPinSchema.direction: a wire must leave a pin along this axis.
    // The vector is then run through transform_pt so rotation/flip follow.
    Pt local{0, 0};
    switch (c.kind) {
    case Kind::R:
    case Kind::C:
    case Kind::L:
    case Kind::D:
    case Kind::IS:
    case Kind::SBLK:
    case Kind::AMP:
    case Kind::GM:
        // two-terminal horizontal: pin0 (left) escapes west, pin1 (right) east
        local = (pin_index == 0) ? Pt{-1, 0} : Pt{1, 0};
        break;
    case Kind::V:
    case Kind::I:
        // drawn vertical: +/head (pin0) escapes north, -/tail (pin1) south
        local = (pin_index == 0) ? Pt{0, -1} : Pt{0, 1};
        break;
    case Kind::NMOS:
    case Kind::NPN:
        // D/C top -> north, G/B left -> west, S/E bottom -> south
        local = (pin_index == 0) ? Pt{0, -1}
                : (pin_index == 1) ? Pt{-1, 0}
                                   : Pt{0, 1};
        break;
    case Kind::PMOS:
    case Kind::PNP:
        // S/E top, G/B left, D/C bottom: the vertical mapping is the
        // NMOS/NPN one upside down -- pin 0 (D/C) sits at +y (bottom),
        // pin 2 (S/E) at -y (top). The old mapping sent wires from D/C
        // north and S/E south: straight through the symbol body.
        local = (pin_index == 0) ? Pt{0, 1}
                : (pin_index == 1) ? Pt{-1, 0}
                                   : Pt{0, -1};
        break;
    case Kind::E:
    case Kind::G:
        // out+ , out- , ctrl+ , ctrl-
        local = (pin_index == 0 || pin_index == 1) ? Pt{1, 0} : Pt{-1, 0};
        break;
    case Kind::CCCS:
    case Kind::CCVS:
        // ctrl+ , ctrl- , out+ , out- -- the opposite order to E/G: the
        // control side (input) escapes west, the output side east.
        local = (pin_index == 0 || pin_index == 1) ? Pt{-1, 0} : Pt{1, 0};
        break;
    case Kind::OPAMP:
    case Kind::OTA:
        // in+ , in- , out
        local = (pin_index >= 2) ? Pt{1, 0} : Pt{-1, 0};
        break;
    case Kind::FDOTA:
        // in+ , in- , out+ , out-
        local = (pin_index >= 2) ? Pt{1, 0} : Pt{-1, 0};
        break;
    case Kind::ANNOT_AND:
    case Kind::ANNOT_NAND:
    case Kind::ANNOT_OR:
    case Kind::ANNOT_NOR:
    case Kind::ANNOT_XOR:
    case Kind::ANNOT_XNOR:
        local = (pin_index >= 2) ? Pt{1, 0} : Pt{-1, 0};
        break;
    case Kind::ANNOT_NOT:
    case Kind::ANNOT_ADC:
    case Kind::ANNOT_DAC:
    case Kind::ANNOT_SWITCH:
        local = (pin_index == 0) ? Pt{-1, 0} : Pt{1, 0};
        break;
    case Kind::ANNOT_SPDT:
        local = (pin_index == 0) ? Pt{-1, 0} : Pt{1, 0};
        break;
    case Kind::ANNOT_TGATE:
        if (pin_index == 0) local = {-1, 0};
        else if (pin_index == 1) local = {1, 0};
        else if (pin_index == 2) local = {0, -1};
        else local = {0, 1};
        break;
    case Kind::ANNOT_COMPARATOR:
        local = (pin_index >= 2) ? Pt{1, 0} : Pt{-1, 0};
        break;
    case Kind::ANNOT_SUM:
    case Kind::ANNOT_MUL:
    case Kind::BSUM:
    case Kind::BMUL:
        if (pin_index == 0) local = {-1, 0};
        else if (pin_index == 1) local = {0, 1};
        else local = {1, 0};
        break;
    case Kind::ANNOT_PIN:
        local = {0, 1};
        break;
    case Kind::FDOPAMP:
        local = (pin_index >= 2) ? Pt{1, 0} : Pt{-1, 0};
        break;
    case Kind::NULLOR:
        // in+ , in- (left, escape west); out+ , out- (right, escape east)
        local = (pin_index >= 2) ? Pt{1, 0} : Pt{-1, 0};
        break;
    case Kind::VDD:
    case Kind::GND:
        local = {0, -1}; // rail above the pin
        break;
    default:
        return {0, 0}; // no single outward axis; caller routes freely
    }
    Pt r = syms::is_annotation(c.kind) ? annotation_transform_pt(local, pl)
                                       : transform_pt(local, pl);
    double len = std::hypot(r.first, r.second);
    if (len < 1e-9) return {0, 0};
    return {r.first / len, r.second / len};
}

// Half-extents of a symbol's *drawn body* in its own local frame, ignoring
// pins. Used so ref/value labels clear the artwork, not just the pin line.
// Returns {x0,y0,x1,y1}; a kind with no local body returns a degenerate box
// at the origin.
namespace {
struct LocalBox { double x0, y0, x1, y1; };
LocalBox body_local_box(Kind k) {
    switch (k) {
    // horizontal two-terminal bodies: zigzag / plates / coils span y
    case Kind::R: return {-13, -9, 13, 9};
    case Kind::C: return {-5, -13, 5, 13};
    case Kind::L: return {-14, -9, 14, 9};
    case Kind::D: return {-13, -12, 13, 12};
    // sources: circle radius ~13, plus a small cap above
    case Kind::V: return {-13, -17, 13, 13};
    case Kind::I: return {-13, -17, 13, 13};
    // MOSFET: gate bar + channel, roughly this footprint
    case Kind::NMOS: return {-16, -22, 12, 22};
    case Kind::PMOS: return {-16, -22, 12, 22};
    case Kind::NPN: return {-14, -22, 16, 22};
    case Kind::PNP: return {-14, -22, 16, 22};
    // controlled sources: the box is ±26 wide, ±20 tall
    case Kind::E:
    case Kind::G:
    case Kind::CCCS:
    case Kind::CCVS: return {-26, -20, 26, 20};
    case Kind::OPAMP: return {-26, -22, 30, 22};
    case Kind::OTA: return {-20, -35, 30, 35};
    case Kind::FDOTA: return {-20, -35, 30, 35};
    case Kind::NULLOR: return {-26, -20, 26, 20};
    case Kind::FDOPAMP: return {-26, -22, 34, 22};
    case Kind::AMP: return {-26, -20, 30, 20};
    case Kind::GM: return {-20, -35, 30, 35};
    case Kind::IS: return {-26, -20, 26, 20};
    case Kind::SBLK: return {-26, -20, 26, 20};
    case Kind::BSUM:
    case Kind::BMUL: return {-20, -18, 20, 20};
    case Kind::T: return {-34, -22, 34, 22};
    case Kind::K: return {-8, -8, 8, 8};
    case Kind::GND: return {-12, 0, 12, 21};
    case Kind::VDD: return {-13, -15, 13, 0};
    // Cosmetic notation. These boxes only drive hit-testing and the palette
    // swatch; the artwork itself is in SymbolDraw.
    case Kind::ANNOT_PLUS:
    case Kind::ANNOT_MINUS: return {-8, -8, 8, 8};
    case Kind::ANNOT_ARROW: return {-20, -12, 20, 12};
    case Kind::ANNOT_AND: return {-31, -17, 21, 17};
    case Kind::ANNOT_NAND: return {-31, -17, 31, 17};
    case Kind::ANNOT_OR: return {-31, -19, 21, 19};
    case Kind::ANNOT_NOR: return {-31, -19, 31, 19};
    case Kind::ANNOT_XOR: return {-31, -19, 31, 19};
    case Kind::ANNOT_XNOR: return {-31, -19, 31, 19};
    case Kind::ANNOT_NOT: return {-31, -17, 21, 17};
    case Kind::ANNOT_ADC: return {-52, -22, 42, 22};
    case Kind::ANNOT_DAC: return {-42, -22, 52, 22};
    case Kind::ANNOT_SWITCH: return {-20, -12, 20, 12};
    case Kind::ANNOT_SPDT: return {-20, -14, 20, 14};
    case Kind::ANNOT_TGATE: return {-14, -15, 14, 15};
    case Kind::ANNOT_COMPARATOR: return {-32, -30, 32, 30};
    case Kind::ANNOT_SUM:
    case Kind::ANNOT_MUL: return {-22, -20, 22, 22};
    case Kind::ANNOT_CIRCLE: return {-20, -20, 20, 20};
    case Kind::ANNOT_RECT: return {-22, -16, 22, 16};
    case Kind::ANNOT_TRIANGLE: return {-22, -20, 22, 18};
    case Kind::ANNOT_DIAMOND: return {-22, -22, 22, 22};
    case Kind::ANNOT_PIN: return {-8, -10, 8, 16};
    case Kind::ANNOT_TEXT: return {-12, -10, 12, 10};
    case Kind::ANNOT_DOT: return {-6, -6, 6, 6};
    }
    return {0, 0, 0, 0};
}

// The multi-segment arrow stores its own local polyline, so its grab box must
// follow that run instead of the palette's default straight-arrow box.
LocalBox component_body_local_box(const syms::Component& c) {
    if (c.kind == Kind::ANNOT_CIRCLE || c.kind == Kind::ANNOT_RECT ||
        c.kind == Kind::ANNOT_TRIANGLE || c.kind == Kind::ANNOT_DIAMOND) {
        const double w = std::max(6.0, c.note_w);
        const double h = std::max(6.0, c.note_h);
        return {-w / 2.0, -h / 2.0, w / 2.0, h / 2.0};
    }
    if (c.kind == Kind::ANNOT_ARROW && !c.note_pts.empty()) {
        LocalBox b{c.note_pts[0].first, c.note_pts[0].second,
                   c.note_pts[0].first, c.note_pts[0].second};
        for (const auto& p : c.note_pts) {
            b.x0 = std::min(b.x0, p.first);
            b.y0 = std::min(b.y0, p.second);
            b.x1 = std::max(b.x1, p.first);
            b.y1 = std::max(b.y1, p.second);
        }
        const double head = 10.0; // arrowhead clearance
        b.x0 -= head;
        b.y0 -= head;
        b.x1 += head;
        b.y1 += head;
        return b;
    }
    return body_local_box(c.kind);
}

// The character count a typeset note will actually display. TeX command
// names (\cdot, \frac, \left(, greek letters, ...) are far longer than the
// glyphs they render, and braces, `$`, `^`/`_` and whitespace render
// nothing; counting raw characters overestimates an equation note's width
// two- to three-fold, and an inflated box inflates every export crop and
// frame around it.
size_t note_visible_len(const std::string& s) {
    // Commands that render no glyph of their own; their contents are
    // counted by the main loop.
    static const char* kStructural[] = {
        "frac", "dfrac", "tfrac", "left", "right", "sqrt", "text", "textrm",
        "mathrm", "mathbf", "mathit", "mathtt", "mathsf", "mathbb",
        "underline", "overline", "hat", "bar", "vec", "tilde", "dot",
        "ddot", "widehat", "widetilde", "overrightarrow", "begin", "end",
        "displaystyle", "limits", "substack", "smash", "raisebox", "hspace",
        "kern", "mkern", "mskip", "allowbreak", "mbox", "phantom",
        "hphantom", "vphantom", "stackrel", "binom", "brace", nullptr};
    size_t n = 0;
    for (size_t i = 0; i < s.size();) {
        char ch = s[i];
        if (ch == '\\') {
            ++i;
            size_t j = i;
            while (j < s.size() && std::isalpha((unsigned char)s[j])) ++j;
            const std::string cmd = s.substr(i, j - i);
            i = j;
            bool structural = false;
            for (const char** g = kStructural; *g; ++g)
                if (cmd == *g) { structural = true; break; }
            if (!structural) n += 1; // symbols and operators are one glyph
            continue;
        }
        if (ch == '{' || ch == '}' || ch == '$' || ch == '^' || ch == '_' ||
            ch == ' ' || ch == '\t' || ch == '\n') {
            ++i; // TeX math mode renders none of these
            continue;
        }
        ++i;
        n += 1;
    }
    return n;
}

// The text/port notations have content-dependent bounds: the glyph alone is
// not enough, because a long note or port name is still part of the object.
void note_world_box(const syms::Component& c, const Placement& pl,
                    double pad, double& x0, double& y0, double& x1,
                    double& y1) {
    const double fs = std::max(6, std::min(72, c.note_font_size));
    // The width follows the glyphs the note will actually show, not the
    // length of its TeX source (see note_visible_len).
    const double len =
        double(std::max<size_t>(1, note_visible_len(c.value_text)));
    const double text_w = std::max(20.0, 0.62 * fs * len);
    if (c.kind == Kind::ANNOT_TEXT) {
        x0 = pl.x - text_w / 2.0;
        x1 = pl.x + text_w / 2.0;
        // A fraction or radical stands roughly twice as tall as a line of
        // plain text; give it the room so a crop never shears the numerator.
        const bool tall =
            c.value_text.find("frac") != std::string::npos ||
            c.value_text.find("sqrt") != std::string::npos ||
            c.value_text.find("sum") != std::string::npos ||
            c.value_text.find("int") != std::string::npos;
        const double hy = fs * (tall ? 1.15 : 0.7);
        y0 = pl.y - hy;
        y1 = pl.y + hy;
    } else { // ANNOT_PIN: glyph at the origin, label beside its circle
        // The circle is local (0,-7). Rotation/flip moves it, but the port
        // text is always drawn horizontally beside the rotated circle. The
        // web canvas and the desktop use opposite rotation signs, so include
        // both possible text positions in the hit box.
        x0 = pl.x - 20.0;
        x1 = pl.x + 20.0;
        y0 = pl.y - 20.0;
        y1 = pl.y + 20.0;
        auto add_text = [&](Pt circle, Pt stem) {
            const double circle_x = pl.x + circle.first;
            const double circle_y = pl.y + circle.second;
            const double stem_x = pl.x + stem.first;
            const bool right = !(stem_x > circle_x + 0.01);
            const double tx = right ? circle_x + 9.0 : circle_x - 9.0;
            x0 = std::min(x0, right ? tx : tx - text_w);
            x1 = std::max(x1, right ? tx + text_w : tx);
            y0 = std::min(y0, circle_y - fs * 0.7);
            y1 = std::max(y1, circle_y + fs * 0.7);
        };
        add_text(annotation_transform_pt({0.0, -7.0}, pl),
                 annotation_transform_pt({0.0, 16.0}, pl));
        auto canvas_pt = [&](Pt p) {
            if (pl.flip_h) p.first = -p.first;
            if (pl.flip_v) p.second = -p.second;
            const double a = pl.rot * M_PI / 180.0;
            const double c = std::cos(a), s = std::sin(a);
            return Pt{p.first * c - p.second * s,
                      p.first * s + p.second * c};
        };
        add_text(canvas_pt({0.0, -7.0}), canvas_pt({0.0, 16.0}));
    }
    x0 -= pad;
    y0 -= pad;
    x1 += pad;
    y1 += pad;
}
} // namespace

void symbol_bbox(const syms::Component& c, const Placement& pl, double& x0,
                 double& y0, double& x1, double& y1, double pad) {
    if (c.kind == Kind::ANNOT_TEXT || c.kind == Kind::ANNOT_PIN) {
        note_world_box(c, pl, pad, x0, y0, x1, y1);
        return;
    }
    auto offs = pin_offsets(c.kind);
    x0 = y0 = 1e18;
    x1 = y1 = -1e18;
    auto acc = [&](Pt w) {
        x0 = std::min(x0, w.first);
        y0 = std::min(y0, w.second);
        x1 = std::max(x1, w.first);
        y1 = std::max(y1, w.second);
    };
    acc({pl.x, pl.y});
    for (size_t i = 0; i < offs.size(); ++i) {
        Pt r = syms::is_annotation(c.kind) ? annotation_transform_pt(offs[i], pl)
                                           : transform_pt(offs[i], pl);
        acc({pl.x + r.first, pl.y + r.second});
    }
    // Union in the drawn body so labels sit beside the artwork, not on it.
    LocalBox lb = component_body_local_box(c);
    Pt corners[4] = {{lb.x0, lb.y0}, {lb.x1, lb.y0},
                     {lb.x1, lb.y1}, {lb.x0, lb.y1}};
    for (const auto& cpt : corners) {
        Pt r = syms::is_annotation(c.kind) ? annotation_transform_pt(cpt, pl)
                                           : transform_pt(cpt, pl);
        acc({pl.x + r.first, pl.y + r.second});
    }
    x0 -= pad;
    y0 -= pad;
    x1 += pad;
    y1 += pad;
}

void symbol_body_bbox(const syms::Component& c, const Placement& pl,
                      double& x0, double& y0, double& x1, double& y1,
                      double pad) {
    if (c.kind == Kind::ANNOT_TEXT || c.kind == Kind::ANNOT_PIN) {
        note_world_box(c, pl, pad, x0, y0, x1, y1);
        return;
    }
    LocalBox lb = component_body_local_box(c);
    double bx0 = 1e18, by0 = 1e18, bx1 = -1e18, by1 = -1e18;
    auto acc = [&](Pt w) {
        bx0 = std::min(bx0, w.first);
        by0 = std::min(by0, w.second);
        bx1 = std::max(bx1, w.first);
        by1 = std::max(by1, w.second);
    };
    Pt corners[4] = {{lb.x0, lb.y0}, {lb.x1, lb.y0},
                     {lb.x1, lb.y1}, {lb.x0, lb.y1}};
    for (const auto& cpt : corners) {
        Pt r = syms::is_annotation(c.kind) ? annotation_transform_pt(cpt, pl)
                                           : transform_pt(cpt, pl);
        acc({pl.x + r.first, pl.y + r.second});
    }
    // Include the origin so a body-less kind still has a small grab box.
    acc({pl.x, pl.y});
    x0 = bx0 - pad;
    y0 = by0 - pad;
    x1 = bx1 + pad;
    y1 = by1 + pad;
}

} // namespace envlp
