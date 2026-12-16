#include "SymbolTarget.h"
#include "SymbolGeom.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>

// The symbol artwork, free of any GUI toolkit: the desktop draws it through a
// wxDC target and the browser build through a path-data target, so there is one
// implementation of the art.
namespace envlp {

using syms::Kind;

namespace {

// Stroke weights (the same values as Theme.h). A touch heavier than the
// original 1.6/2.4 so the artwork reads like an LT application-note figure.
constexpr double kWire = 1.8;
constexpr double kBody = 2.7;
// The MOSFET gate/channel bars read a little heavier than the rest of the
// body, the way the reference drawings do.
constexpr double kGate = 3.8;

struct Ctx {
    SymbolTarget* t;
    double ox, oy;
    int rot;
    bool flip_h = false, flip_v = false;
    Rgb col;

    // set the pen width for the next strokes
    void w(double width) const { t->set_width(width); }

    Pt P(double x, double y) const {
        Pt r = rotate_pt({flip_h ? -x : x, flip_v ? -y : y}, rot);
        return {ox + r.first, oy + r.second};
    }
    void line(double x0, double y0, double x1, double y1) const {
        Pt a = P(x0, y0), b = P(x1, y1);
        t->line(a.first, a.second, b.first, b.second);
    }
    void polyline(const std::vector<Pt>& pts, bool close = false) const {
        for (size_t i = 1; i < pts.size(); ++i)
            line(pts[i - 1].first, pts[i - 1].second, pts[i].first,
                 pts[i].second);
        if (close && pts.size() > 2)
            line(pts.back().first, pts.back().second, pts.front().first,
                 pts.front().second);
    }
    void fillpoly(const std::vector<Pt>& pts) const {
        std::vector<Pt> wp;
        wp.reserve(pts.size());
        for (const auto& p : pts) wp.push_back(P(p.first, p.second));
        t->fill_poly(wp);
    }
    // filled rectangle between two corners (axis-aligned in symbol space)
    void fillrect(double x0, double y0, double x1, double y1) const {
        fillpoly({{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}});
    }
    void circle(double cx, double cy, double r) const {
        Pt p = P(cx, cy);
        t->circle(p.first, p.second, r);
    }
    // ellipse in symbol space; `rot`-flip-aware at the endpoints via P()
    void ellipse(double cx, double cy, double rx, double ry,
                 int steps = 32) const {
        std::vector<Pt> pts;
        for (int i = 0; i <= steps; ++i) {
            double th = 2.0 * M_PI * i / steps;
            pts.push_back({cx + rx * std::cos(th), cy + ry * std::sin(th)});
        }
        polyline(pts);
    }
    void arc(double cx, double cy, double r, double a0, double a1,
             int steps = 18) const {
        std::vector<Pt> pts;
        for (int i = 0; i <= steps; ++i) {
            double th = a0 + (a1 - a0) * i / steps;
            pts.push_back({cx + r * std::cos(th), cy + r * std::sin(th)});
        }
        polyline(pts);
    }
    // solid triangular arrowhead, tip at (tx,ty), coming from (fx,fy)
    void arrow(double fx, double fy, double tx, double ty, double size) const {
        double dx = tx - fx, dy = ty - fy;
        double len = std::hypot(dx, dy);
        if (len < 1e-9) return;
        dx /= len;
        dy /= len;
        double px = -dy, py = dx;
        fillpoly({{tx, ty},
                  {tx - dx * size + px * size * 0.5,
                   ty - dy * size + py * size * 0.5},
                  {tx - dx * size - px * size * 0.5,
                   ty - dy * size - py * size * 0.5}});
    }
    void text(const std::string& s, double x, double y, bool centered) const {
        Pt p = P(x, y);
        t->text(s, p.first, p.second, centered);
    }
    // A cubic Bézier, flattened into short line segments in symbol space and
    // then transformed. Used by the notation gates, whose reference artwork
    // is expressed as SVG cubic paths.
    void cubic(double x0, double y0, double x1, double y1, double x2,
               double y2, double x3, double y3, int steps = 18) const {
        double px = x0, py = y0;
        for (int i = 1; i <= steps; ++i) {
            double u = 1.0 - double(i) / steps;
            double s = double(i) / steps;
            double x = u * u * u * x0 + 3.0 * u * u * s * x1 +
                       3.0 * u * s * s * x2 + s * s * s * x3;
            double y = u * u * u * y0 + 3.0 * u * u * s * y1 +
                       3.0 * u * s * s * y2 + s * s * s * y3;
            line(px, py, x, y);
            px = x;
            py = y;
        }
    }
};

// Minimal SVG path reader for M/L/C/Z, which is all the notation reference
// paths use. Keeping the source paths verbatim makes it easy to compare the
// ENVLP gate with the reference drawing.
void svg_path(Ctx& t, const char* d) {
    const char* p = d;
    auto skip = [&]() {
        while (*p == ' ' || *p == ',' || *p == '\n' || *p == '\r' ||
               *p == '\t')
            ++p;
    };
    auto number = [&]() -> double {
        skip();
        char* end = nullptr;
        double v = std::strtod(p, &end);
        if (end == p) {
            if (*p) ++p;
            return 0.0;
        }
        p = end;
        return v;
    };
    double cx = 0.0, cy = 0.0, sx = 0.0, sy = 0.0;
    char cmd = 0;
    while (true) {
        skip();
        if (!*p) break;
        if (std::isalpha(static_cast<unsigned char>(*p))) cmd = *p++;
        switch (cmd) {
        case 'M': {
            cx = number();
            cy = number();
            sx = cx;
            sy = cy;
            cmd = 'L'; // subsequent coordinate pairs are implicit lineto
            break;
        }
        case 'L': {
            double x = number(), y = number();
            t.line(cx, cy, x, y);
            cx = x;
            cy = y;
            break;
        }
        case 'C': {
            double x1 = number(), y1 = number();
            double x2 = number(), y2 = number();
            double x3 = number(), y3 = number();
            t.cubic(cx, cy, x1, y1, x2, y2, x3, y3);
            cx = x3;
            cy = y3;
            break;
        }
        case 'Z':
        case 'z':
            t.line(cx, cy, sx, sy);
            cx = sx;
            cy = sy;
            cmd = 0;
            break;
        default:
            if (*p) ++p;
            break;
        }
    }
}


// --- passives --------------------------------------------------------------
void draw_resistor(Ctx& t) {
    t.w(kWire);
    t.line(-30, 0, -13, 0);
    t.line(13, 0, 30, 0);
    t.polyline({{-13, 0},   {-10.8, -8}, {-6.5, 8}, {-2.2, -8},
                {2.2, 8},   {6.5, -8},   {10.8, 8}, {13, 0}});
}

void draw_capacitor(Ctx& t) {
    t.w(kWire);
    t.line(-30, 0, -5, 0);
    t.line(5, 0, 30, 0);
    t.w(kBody);
    t.line(-5, -13, -5, 13);
    t.line(5, -13, 5, 13);
}

void draw_inductor(Ctx& t) {
    t.w(kWire);
    t.line(-30, 0, -16, 0);
    t.line(16, 0, 30, 0);
    // four upward humps
    for (int i = 0; i < 4; ++i) t.arc(-12 + i * 8, 0, 4, M_PI, 2 * M_PI);
}

void draw_diode(Ctx& t) {
    t.w(kWire);
    t.line(-30, 0, -10, 0);
    t.line(9, 0, 30, 0);
    // anode triangle (outline) and cathode bar
    t.polyline({{-10, -10}, {-10, 10}, {9, 0}}, true);
    t.w(kBody);
    t.line(9, -10, 9, 10);
}

// --- sources ---------------------------------------------------------------
void draw_vsource(Ctx& t) {
    t.w(kWire);
    t.line(0, -30, 0, -15);
    t.line(0, 15, 0, 30);
    t.circle(0, 0, 15);
    // polarity marks inside the circle (+ upper, - lower)
    t.line(-7, -7, 7, -7);
    t.line(0, -12, 0, -2);
    t.line(-7, 7, 7, 7);
}

void draw_isource(Ctx& t) {
    t.w(kWire);
    t.line(0, -30, 0, -15);
    t.line(0, 15, 0, 30);
    t.circle(0, 0, 15);
    // arrow points down, away from the head pin (current source convention)
    t.line(0, -8, 0, -1);
    t.arrow(0, -1, 0, 8, 7);
}

void draw_vdd(Ctx& t) {
    t.w(kWire);
    t.line(0, 0, 0, -11);
    t.fillrect(-13, -15, 13, -11);
}

void draw_gnd(Ctx& t) {
    t.w(kWire);
    t.line(0, 0, 0, 8);
    t.w(kBody);
    t.line(-12, 8, 12, 8);
    t.line(-7.5, 15, 7.5, 15);
    t.line(-4, 21, 4, 21);
}

// --- controlled sources ----------------------------------------------------
//
// A plain box with the polarity marks at the pin rows. No letter inside: in
// SPICE a VCCS is also called a "G source", and the label only reads as a
// keyboard shortcut.
void draw_vcvs(Ctx& t, Kind k) {
    t.w(kWire);
    t.line(40, -10, 26, -10);
    t.line(40, 10, 26, 10);
    t.line(-40, -10, -26, -10);
    t.line(-40, 10, -26, 10);
    t.w(kBody);
    t.polyline({{-26, -20}, {26, -20}, {26, 20}, {-26, 20}}, true);
    // The name of the source inside the box, so the four of them are told
    // apart: in SPICE a VCCS is also called a "G source", and a letter in
    // the box only reads as a keyboard shortcut.
    t.text(k == Kind::E ? "VCVS" : "VCCS", 0, -4.0, true);
    // polarity marks just outside the box, at the pin rows
    t.w(kWire);
    t.line(-23, -10, -19, -10);
    t.line(-21, -12, -21, -8);
    t.line(-23, 10, -19, 10);
    t.line(19, -10, 23, -10);
    t.line(21, -12, 21, -8);
    t.line(19, 10, 23, 10);
}

void draw_body_ccvs_cccs(Ctx& t, Kind k) {
    t.w(kWire);
    t.line(40, -10, 26, -10);
    t.line(40, 10, 26, 10);
    t.line(-40, -10, -26, -10);
    t.line(-40, 10, -26, 10);
    t.w(kBody);
    t.polyline({{-26, -20}, {26, -20}, {26, 20}, {-26, 20}}, true);
    // The name of the source inside the box (see draw_vcvs).
    t.text(k == Kind::CCVS ? "CCVS" : "CCCS", 0, -4.0, true);
    // input port polarity marks just outside the box
    t.w(kWire);
    t.line(-23, -10, -19, -10);
    t.line(-21, -12, -21, -8);
    t.line(-23, 10, -19, 10);
    // output port polarity marks
    t.line(19, -10, 23, -10);
    t.line(21, -12, 21, -8);
    t.line(19, 10, 23, 10);
}

// --- transistors -----------------------------------------------------------
// Razavi / sym1 geometry: thin gate lead into a thick gate bar, a thick
// channel bar, drain and source taps, and a source-polarity arrow.
void draw_mosfet(Ctx& t, Kind k) {
    const bool n = (k == Kind::NMOS);
    t.w(kWire);
    t.line(-40, 0, -28.5, 0);
    // drain and source taps: closer to the centreline and closer to the gate
    t.polyline({{-20.67, -13.5}, {0, -13.5}, {0, -40}});
    t.polyline({{-20.67, 13.5}, {0, 13.5}, {0, 40}});
    // The gate and channel bars are the two prominent vertical strokes; make
    // them a little heavier and bring the gate bar in toward the channel.
    t.w(kGate);
    t.line(-28.5, -14, -28.5, 14);
    t.line(-20.67, -15.5, -20.67, 15.5);
    // Source arrow on the source tap. The NMOS arrow points to the right
    // (toward the drain/source pins); the PMOS is drawn mirrored so its arrow
    // points to the left. A larger filled head reads like the reference art.
    if (n)
        t.arrow(-17.5, 13.5, -1.5, 13.5, 12);   // NMOS: tip to the right
    else
        t.arrow(-1.5, -13.5, -17.5, -13.5, 12); // PMOS: tip to the left
}

void draw_bjt(Ctx& t, Kind k) {
    const bool npn = (k == Kind::NPN);
    t.w(kWire);
    t.line(-40, 0, -16.87, 0);
    t.w(kBody);
    t.line(-16.87, -13.35, -16.87, 13.34); // base bar
    t.w(kWire);
    if (npn) {
        // sym1 geometry: collector diagonal to the top, emitter diagonal to
        // the bottom, filled emitter arrow pointing down-right
        t.polyline({{-16.87, -6.4}, {0, -13.38}, {0, -40}});
        t.polyline({{-16.87, 6.4}, {0, 13.38}, {0, 40}});
        t.fillpoly({{-6.64, 6.79}, {-9.95, 13.38}, {0, 13.38}});
    } else {
        // PNP (upside down): emitter diagonal up-right with the arrow at the
        // base end pointing back toward the base
        t.polyline({{-8.58, -9.69}, {0, -13.38}, {0, -40}});
        t.polyline({{-16.87, 6.4}, {0, 13.38}, {0, 40}});
        t.fillpoly({{-10.23, -12.99}, {-6.92, -6.4}, {-16.87, -6.4}});
    }
}

// --- amplifiers / blocks ---------------------------------------------------
void draw_opamp(Ctx& t, bool fully_diff) {
    t.w(kWire);
    t.line(-40, -10, -30, -10);
    t.line(-40, 10, -30, 10);
    if (fully_diff) {
        // Output leads run from the triangle's slanted edge (at y = +/-10 the
        // edge is at x ~ 4.6) out to the pins, so the lead actually touches the
        // body instead of floating beside it.
        t.line(4.6, -10, 34, -10);
        t.line(4.6, 10, 34, 10);
    } else {
        t.line(21.96, 0, 40, 0);
    }
    t.w(kBody);
    t.polyline({{-30, -30}, {-30, 30}, {21.96, 0}}, true);
    t.w(kWire);
    if (fully_diff) {
        // inputs, marked inside the body near the left edge: + on the upper
        // pin (in+), - on the lower one (in-)
        t.line(-24, -10, -18, -10);
        t.line(-21, -13, -21, -7);
        t.line(-24, 10, -18, 10);
        // outputs, marked inside the body near the right edge: - on the upper
        // pin (out-), + on the lower one (out+). The sign swap against the
        // inputs is the standard FD-amp convention: each feedback resistor then
        // runs straight across from an input to the output it feeds back to.
        t.line(-8, -10, -3, -10);
        t.line(-8, 10, -3, 10);
        t.line(-5.5, 7.5, -5.5, 12.5);
    } else {
        t.line(-27, -10, -21, -10);
        t.line(-24, -13, -24, -7);
        t.line(-27, 10, -21, 10);
    }
}

void draw_amp(Ctx& t) {
    t.w(kWire);
    t.line(-30, 0, -26, 0);
    t.line(21, 0, 30, 0);
    t.w(kBody);
    t.polyline({{-26, -26}, {-26, 26}, {21, 0}}, true);
}

// The transconductance blocks: a trapezoid -- a tall input side and a short
// output side, the shape a current-output amplifier is drawn with -- with a
// "gm" label inside.
void draw_tranconductance(Ctx& t, bool differential) {
    t.w(kWire);
    if (differential) {
        t.line(-30, -10, -20, -10);
        t.line(-30, 10, -20, 10);
    } else {
        t.line(-30, 0, -20, 0);
    }
    t.w(kBody);
    t.polyline({{-20, -35}, {20, -17.5}, {20, 17.5}, {-20, 35}}, true);
    t.w(kWire);
    t.line(20, 0, 30, 0);
    if (differential) {
        // The polarity marks inside the body near the input edge: + on the
        // upper input, - on the lower one.
        t.line(-13, -10, -7, -10);
        t.line(-10, -13, -10, -7);
        t.line(-13, 10, -7, 10);
    }
    t.w(kBody);
    t.text("gm", differential ? 3 : 0, 0, true);
}

void draw_ota(Ctx& t) {
    draw_tranconductance(t, true);
}

// Fully differential transconductance block: the OTA trapezoid with two
// output leads (out- above, out+ below, the standard FD convention).
void draw_fdota(Ctx& t) {
    t.w(kWire);
    t.line(-30, -10, -20, -10);
    t.line(-30, 10, -20, 10);
    t.line(20, -10, 30, -10);
    t.line(20, 10, 30, 10);
    t.w(kBody);
    t.polyline({{-20, -35}, {20, -17.5}, {20, 17.5}, {-20, 35}}, true);
    t.w(kWire);
    // Input polarity: + on top, - on bottom.
    t.line(-13, -10, -7, -10);
    t.line(-10, -13, -10, -7);
    t.line(-13, 10, -7, 10);
    // Output polarity: - on top, + on bottom (matches the pin order).
    t.line(12, -10, 17, -10);
    t.line(12, 10, 17, 10);
    t.line(14.5, 7.5, 14.5, 12.5);
    t.w(kBody);
    t.text("gm", 0, 0, true);
}

void draw_gm(Ctx& t) {
    draw_tranconductance(t, false);
}

void draw_ratio(Ctx& t, const std::string& mark) {
    // Same box footprint and label placement as the VCVS block; the signal
    // enters at the left and leaves at the right.
    t.w(kWire);
    t.line(-40, 0, -26, 0);
    t.line(26, 0, 40, 0);
    t.w(kBody);
    t.polyline({{-26, -20}, {26, -20}, {26, 20}, {-26, 20}}, true);
    t.text(mark, 0, -4.0, true);
}

void draw_block_math(Ctx& t, Kind k) {
    t.w(kWire);
    t.line(-30, 0, -16, 0);
    t.line(16, 0, 30, 0);
    t.line(0, 16, 0, 20);
    t.w(kBody);
    t.circle(0, 0, 16);
    t.w(kWire);
    if (k == Kind::BSUM) {
        t.line(-6, 0, 6, 0);
        t.line(0, -6, 0, 6);
    } else {
        t.line(-4.243, -4.243, 4.243, 4.243);
        t.line(-4.243, 4.243, 4.243, -4.243);
    }
}

// standalone mutual-coupling marker: a literal letter K
void draw_coupling(Ctx& t) {
    // A bold, larger "K": the target owns the font (the wx target sets it on
    // the DC, the web target draws it bold in the canvas).
    t.w(kBody);
    t.t->set_emphasis(true);
    t.t->set_colour(t.col);
    t.text("K", 0, 0, true);
}

void draw_transformer(Ctx& t) {
    t.w(kWire);
    // A taller, tighter pair of windings: four full-radius humps meet at the
    // pin rows, and the two coils sit closer to the core and to each other
    // than the old wide layout.
    t.polyline({{-34, -20}, {-17, -20}});
    t.polyline({{-34, 20}, {-17, 20}});
    for (int i = 0; i < 4; ++i)
        t.arc(-17, -15 + i * 10, 5, -M_PI / 2, M_PI / 2);
    t.polyline({{34, -20}, {17, -20}});
    t.polyline({{34, 20}, {17, 20}});
    for (int i = 0; i < 4; ++i)
        t.arc(17, -15 + i * 10, 5, M_PI / 2, 3 * M_PI / 2);
    // core, close to the windings
    t.w(kBody);
    t.line(-3, -19, -3, 19);
    t.line(3, -19, 3, 19);
}

void draw_nullor(Ctx& t) {
    // Nullor as a boxed two-port, like the other controlled sources: the input
    // port (in+, in-) on the left holds the nullator glyph (a narrow ellipse
    // spanning the port), the output port (out+, out-) on the right holds the
    // norator glyph (two overlapping circles spanning the port).
    t.w(kWire);
    // leads from the pins to the box
    t.line(-40, -10, -26, -10);
    t.line(-40, 10, -26, 10);
    t.line(40, -10, 26, -10);
    t.line(40, 10, 26, 10);
    t.w(kBody);
    t.polyline({{-26, -20}, {26, -20}, {26, 20}, {-26, 20}}, true);
    // inside: nullator (left) and norator (right), each spanning its port
    t.w(kWire);
    t.ellipse(-13, 0, 5, 15, 36);            // nullator
    t.circle(11, -6, 7);                     // norator: two overlapping circles
    t.circle(11, 6, 7);
}

// --- cosmetic notation -----------------------------------------------------
// Drawing-only parts for annotating a schematic the way a datasheet or an
// application note does. They have no pins and never enter the netlist.
// Reference geometry for the notation gates, taken from the analog-canvas
// symbol definitions (Razavi-derived, reviewed). The coordinates are kept in
// the reference frame so the shapes match the source drawings closely.
constexpr const char* kAndPath = R"SVG(M -0.938181 -15.077165 C -0.938181 -15.077165 -0.938181 -15.077165 -0.781236 -15.077165 C -0.626035 -15.077165 -0.312146 -15.077165 -0.156945 -15.0388 C 0 -14.998692 0 -14.998692 0.676607 -14.895806 C 1.353213 -14.791176 2.70817 -14.58366 3.918389 -14.231406 C 5.130352 -13.879152 6.197576 -13.385648 7.357224 -12.590461 C 8.515128 -11.797018 9.765455 -10.701892 10.72805 -9.556195 C 11.692388 -8.410498 12.368995 -7.21423 12.8904 -5.988316 C 13.411806 -4.764147 13.776267 -3.515564 13.971576 -2.212922 C 14.166885 -0.912024 14.193042 0.442933 14.062255 1.707211 C 13.931468 2.969745 13.645479 4.141599 13.111867 5.43029 C 12.578255 6.718982 11.797018 8.126253 10.898945 9.284157 C 10.000872 10.443805 8.984218 11.354085 8.150667 12.030691 C 7.317116 12.709042 6.666667 13.153719 5.97611 13.502485 C 5.285553 13.854739 4.556631 14.116314 3.906182 14.323829 C 3.253989 14.533089 2.682013 14.690034 2.174558 14.777226 C 1.665359 14.869649 1.22417 14.89755 0.767286 14.909757 C 0.312146 14.921964 -0.156945 14.921964 -0.650449 14.921964 C -1.145697 14.921964 -1.667102 14.921964 -1.926933 14.921964 C -2.110036 14.921964 -2.110036 14.921964 -2.110036 14.921964 L -20 14.921964 L -20 -15.077165 Z)SVG";

constexpr const char* kOrPath = R"SVG(M 15.757259 0.002616 C 15.757259 0.002616 15.757259 0.002616 13.373442 2.213794 C 10.989624 4.426715 6.22199 8.849071 0.263319 11.829279 C -5.697096 14.809486 -12.850292 16.345802 -16.425146 17.114831 C -20 17.882117 -20 17.882117 -20 17.882117 C -20 17.882117 -20 17.882117 -18.139332 14.786817 C -16.275176 11.689772 -12.550353 5.497428 -12.550353 -0.438574 C -12.550353 -6.374575 -16.275176 -12.055977 -18.139332 -14.896678 C -20 -17.735635 -20 -17.735635 -20 -17.735635 C -20 -17.735635 -20 -17.735635 -16.425146 -16.991019 C -12.850292 -16.246403 -5.697096 -14.757172 0.263319 -11.799634 C 6.22199 -8.84384 10.989624 -4.41974 13.373442 -2.208562 C 15.757259 0.002616 15.757259 0.002616 15.757259 0.002616)SVG";

constexpr const char* kXorPath = R"SVG(M 22.287907 0.002616 C 22.287907 0.002616 22.287907 0.002616 19.90409 2.213794 C 17.520272 4.424972 12.752638 8.849071 6.792223 11.829279 C 0.833552 14.807743 -6.3179 16.344058 -9.894498 17.113087 C -13.471096 17.880373 -13.471096 17.880373 -13.471096 17.880373 C -13.471096 17.880373 -13.471096 17.880373 -11.608684 14.785073 C -9.746272 11.689772 -6.021449 5.497428 -6.021449 -0.440317 C -6.021449 -6.376319 -9.746272 -12.057721 -11.608684 -14.896678 C -13.471096 -17.737379 -13.471096 -17.737379 -13.471096 -17.737379 C -13.471096 -17.737379 -13.471096 -17.737379 -9.894498 -16.992763 C -6.3179 -16.248147 0.833552 -14.757172 6.792223 -11.801378 C 12.752638 -8.84384 17.520272 -4.421484 19.90409 -2.210306 C 22.287907 0.002616 22.287907 0.002616 22.287907 0.002616)SVG";

constexpr const char* kXorInputPath = R"SVG(M -20 -17.735635 C -20 -17.735635 -20 -17.735635 -18.177696 -14.910629 C -16.353649 -12.083878 -12.709041 -6.432121 -12.695091 -0.482169 C -12.682884 5.467783 -16.303077 11.717674 -18.11143 14.842619 C -19.921527 17.969309 -19.921527 17.969309 -19.921527 17.969309)SVG";

constexpr const char* kNotPath = R"SVG(M 3.750981 0 L -20 -15.000436 L -20 13.748365 L 3.750981 0)SVG";

void draw_annotation(Ctx& t, Kind k) {
    t.w(kBody);
    switch (k) {
    case Kind::ANNOT_PLUS:
        // A notation mark, not a terminal: keep it small enough to sit
        // comfortably beside a node or a component without reading as a pin.
        t.line(-6, 0, 6, 0);
        t.line(0, -6, 0, 6);
        break;
    case Kind::ANNOT_MINUS:
        t.line(-6, 0, 6, 0);
        break;
    case Kind::ANNOT_ARROW:
        t.line(-20, 0, 12, 0);
        t.arrow(-4, 0, 20, 0, 9);
        break;
    case Kind::ANNOT_AND:
    case Kind::ANNOT_NAND: {
        t.w(kWire);
        t.line(-30, -10, -20, -10);
        t.line(-30, 10, -20, 10);
        t.w(kBody);
        svg_path(t, kAndPath);
        if (k == Kind::ANNOT_NAND) {
            t.circle(19.653, 0.010, 3.375);
            t.w(kWire);
            t.line(23.028, 0, 30, 0);
        } else {
            t.w(kWire);
            t.line(14.688, 0, 20, 0);
        }
        break;
    }
    case Kind::ANNOT_OR:
    case Kind::ANNOT_NOR: {
        t.w(kWire);
        t.line(-30, -10, -15.436, -10);
        t.line(-30, 10, -15.749, 10);
        t.w(kBody);
        svg_path(t, kOrPath);
        if (k == Kind::ANNOT_NOR) {
            t.circle(19.963, -0.121, 3.374);
            t.w(kWire);
            t.line(23.338, 0, 30, 0);
        } else {
            t.w(kWire);
            t.line(15.757, 0, 20, 0);
        }
        break;
    }
    case Kind::ANNOT_XOR:
    case Kind::ANNOT_XNOR: {
        t.w(kWire);
        t.line(-30, -10, -15.769, -10);
        t.line(-30, 10, -15.456, 10);
        t.w(kBody);
        svg_path(t, kXorPath);
        svg_path(t, kXorInputPath);
        if (k == Kind::ANNOT_XNOR) {
            t.circle(26.0, 0.0, 3.4);
            t.w(kWire);
            t.line(29.4, 0, 30, 0);
        } else {
            t.w(kWire);
            t.line(22.288, 0, 30, 0);
        }
        break;
    }
    case Kind::ANNOT_NOT:
        t.w(kWire);
        t.line(-30, 0, -20, 0);
        t.w(kBody);
        svg_path(t, kNotPath);
        t.circle(7.522, 0.010, 3.750);
        t.w(kWire);
        t.line(11.272, 0, 20, 0);
        break;
    case Kind::ANNOT_ADC:
    case Kind::ANNOT_DAC: {
        bool adc = k == Kind::ANNOT_ADC;
        t.w(kWire);
        t.line(adc ? -50 : -40, 0, adc ? -40 : -30, 0);
        t.w(kBody);
        if (adc)
            t.polyline({{30, -20}, {-20, -20}, {-40, 0}, {-20, 20},
                        {30, 20}}, true);
        else
            t.polyline({{-30, -20}, {20, -20}, {40, 0}, {20, 20},
                        {-30, 20}}, true);
        t.w(kWire);
        t.line(adc ? 30 : 40, 0, adc ? 40 : 50, 0);
        t.w(kBody);
        t.text(adc ? "ADC" : "DAC", 0, 0, true);
        break;
    }
    case Kind::ANNOT_SWITCH:
        // SPST: one contact pair and an open blade.
        t.line(-20, 0, -9, 0);
        t.circle(-6.5, 0, 2.5);
        t.line(-4, 0, 11, -9);
        t.circle(13.5, 0, 2.5);
        t.line(16, 0, 20, 0);
        break;
    case Kind::ANNOT_SPDT:
        // Single pole, two throws: the blade points at the upper contact.
        t.w(kWire);
        t.line(-20, 0, -13, 0);
        t.circle(-10, 0, 3);
        t.line(-7, 0, 7, -9);
        t.circle(10, -10, 3);
        t.line(13, -10, 20, -10);
        t.circle(10, 10, 3);
        t.line(13, 10, 20, 10);
        break;
    case Kind::ANNOT_TGATE:
        // Transmission gate drawn in the idiom of the Georgia Tech reference:
        // a pair of opposed pass-device bodies with a diamond channel in the
        // middle. Signal enters/exits left/right; the complementary gates exit
        // top and bottom (the top gate carries the inversion bubble).
        t.w(kWire);
        t.line(-30, 0, -12, 0);
        t.line(12, 0, 30, 0);
        t.line(0, -30, 0, -15);
        t.line(0, 14, 0, 30);
        t.w(kBody);
        t.polyline({{-12, 14}, {-12, -14}, {0, -7}, {12, -14},
                    {12, 14}, {0, 7}}, true);
        t.polyline({{0, 7}, {12, 0}, {0, -7}, {-12, 0}}, true);
        t.circle(0, -12, 3);
        break;
    case Kind::ANNOT_COMPARATOR: {
        // A textbook comparator triangle with the non-inverting (+) input on
        // top and the inverting (-) input on the bottom. The triangle points
        // right, like the analog-canvas reference.
        t.w(kWire);
        t.line(-40, -10, -30, -10);
        t.line(-40, 10, -30, 10);
        t.line(26, 0, 30, 0);
        t.w(kBody);
        t.polyline({{-30, -30}, {-30, 30}, {26, 0}}, true);
        // input marks: + above, - below (screen coordinates are y-down)
        t.line(-24, -12, -18, -12);
        t.line(-21, -15, -21, -9);
        t.line(-24, 12, -18, 12);
        // hysteresis step: low input level first, then the upper trip level
        // (the same direction as the analog-canvas comparator reference)
        t.w(kWire);
        t.polyline({{-16, 7}, {-10, 7}, {-10, -7}, {-4, -7}});
        break;
    }
    case Kind::ANNOT_SUM:
    case Kind::ANNOT_MUL: {
        bool sum = k == Kind::ANNOT_SUM;
        t.w(kWire);
        t.line(-20, 0, -16, 0);
        t.line(16, 0, 20, 0);
        t.line(0, 16, 0, 20);
        t.w(kBody);
        t.circle(0, 0, 16);
        t.w(kWire);
        if (sum) {
            t.line(-6, 0, 6, 0);
            t.line(0, -6, 0, 6);
        } else {
            t.line(-4.243, -4.243, 4.243, 4.243);
            t.line(-4.243, 4.243, 4.243, -4.243);
        }
        break;
    }
    case Kind::ANNOT_CIRCLE:
        t.w(kBody);
        t.circle(0, 0, 18);
        break;
    case Kind::ANNOT_RECT:
        t.w(kBody);
        t.polyline({{-22, -16}, {22, -16}, {22, 16}, {-22, 16}}, true);
        break;
    case Kind::ANNOT_TRIANGLE:
        t.w(kBody);
        t.polyline({{-22, 18}, {22, 18}, {0, -20}}, true);
        break;
    case Kind::ANNOT_DIAMOND:
        t.w(kBody);
        t.polyline({{0, -22}, {22, 0}, {0, 22}, {-22, 0}}, true);
        break;
    case Kind::ANNOT_PIN:
        // The connection point is (0,15), on the 5-unit schematic grid. Keep
        // the round terminal at (0,-5) and make the lead the same weight as a
        // wire so a wire endpoint looks continuous with it.
        t.w(kWire);
        t.circle(0, -5, 5);
        t.line(0, 0, 0, 15);
        break;
    case Kind::ANNOT_TEXT:
        // The content is drawn per component by the label renderer; the
        // palette supplies its own "T" preview swatch.
        break;
    case Kind::ANNOT_DOT: {
        std::vector<Pt> pts;
        for (int i = 0; i <= 16; ++i) {
            double a = 2.0 * M_PI * i / 16;
            pts.push_back({4.5 * std::cos(a), 4.5 * std::sin(a)});
        }
        t.fillpoly(pts);
        break;
    }
    default:
        break;
    }
}

void draw_body(Ctx& t, Kind k) {
    if (syms::is_annotation(k)) {
        draw_annotation(t, k);
        return;
    }
    switch (k) {
    case Kind::R: draw_resistor(t); break;
    case Kind::C: draw_capacitor(t); break;
    case Kind::L: draw_inductor(t); break;
    case Kind::V: draw_vsource(t); break;
    case Kind::I: draw_isource(t); break;
    case Kind::GND: draw_gnd(t); break;
    case Kind::VDD: draw_vdd(t); break;
    case Kind::D: draw_diode(t); break;
    case Kind::E:
    case Kind::G: draw_vcvs(t, k); break;
    case Kind::CCCS:
    case Kind::CCVS: draw_body_ccvs_cccs(t, k); break;
    case Kind::NMOS:
    case Kind::PMOS: draw_mosfet(t, k); break;
    case Kind::NPN:
    case Kind::PNP: draw_bjt(t, k); break;
    case Kind::NULLOR: draw_nullor(t); break;
    case Kind::OPAMP: draw_opamp(t, false); break;
    case Kind::OTA: draw_ota(t); break;
    case Kind::FDOTA: draw_fdota(t); break;
    case Kind::FDOPAMP: draw_opamp(t, true); break;
    case Kind::AMP: draw_amp(t); break;
    case Kind::GM: draw_gm(t); break;
    case Kind::IS: draw_ratio(t, "1/s"); break;
    case Kind::SBLK: draw_ratio(t, "s"); break;
    case Kind::BSUM: draw_block_math(t, Kind::BSUM); break;
    case Kind::BMUL: draw_block_math(t, Kind::BMUL); break;
    case Kind::T: draw_transformer(t); break;
    case Kind::K: draw_coupling(t); break;
    default: break; // annotations are handled above
    }
}

} // namespace

void draw_body_placed(SymbolTarget& target, syms::Kind k, double ox, double oy,
                      int rot, bool flip_h, bool flip_v, Rgb col) {
    target.set_colour(col);
    // Notation follows the browser's clockwise canvas rotation. The generic
    // coordinate transform used by the rest of the desktop is counter-
    // clockwise, so mirror the angle for cosmetic notation only.
    int effective_rot = rot;
    if (syms::is_annotation(k))
        effective_rot = ((360 - ((rot % 360) + 360) % 360) % 360);
    Ctx t{&target, ox, oy, effective_rot, flip_h, flip_v, col};
    draw_body(t, k);
}

void draw_body_kind(SymbolTarget& target, syms::Kind k) {
    draw_body_placed(target, k, 0.0, 0.0, 0, false, false, Rgb{0, 0, 0});
}

} // namespace envlp
