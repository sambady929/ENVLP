#include "Symbols.h"
#include "SymbolGeom.h"
#include "SymbolTarget.h"
#include "Theme.h"

#include <algorithm>
#include <cmath>
#include <wx/dcmemory.h>

namespace envlp {

using syms::Kind;

#ifdef __WXOSX__
constexpr const char* kSchematicFace = "Helvetica Neue";
#else
constexpr const char* kSchematicFace = "Arial Narrow";
#endif

// ---------------------------------------------------------------------------
// drawing helpers
// ---------------------------------------------------------------------------
namespace {

const wxColour kInk = theme::ink;         // components: black
const wxColour kSel = theme::accent;      // selection highlight
const wxColour kRefInk = theme::ref_ink;  // reference designator
const wxColour kValInk = theme::val_ink;  // value text

// Stroke weights, in px: thin = leads, thick = device bars / plates / bodies.
constexpr double kWire = theme::kStrokeWire;
constexpr double kBody = theme::kStrokeEmphasis;

// The wxWidgets target: draws the same calls onto a DC.
struct WxTarget : SymbolTarget {
    wxDC& dc;
    wxColour col;
    mutable int last_width = -1;
    explicit WxTarget(wxDC& d, wxColour c) : dc(d), col(c) {}
    void set_width(double w) override {
        int px = std::max(1, int(std::lround(w)));
        if (px == last_width) return;
        last_width = px;
        dc.SetPen(wxPen(col, px));
    }
    void set_colour(Rgb c) override {
        col = wxColour(c.r, c.g, c.b);
        last_width = -1;
    }
    void set_emphasis(bool) override {} // draw_coupling sets the DC font itself
    void line(double x0, double y0, double x1, double y1) override {
        dc.DrawLine(int(std::lround(x0)), int(std::lround(y0)),
                    int(std::lround(x1)), int(std::lround(y1)));
    }
    void fill_poly(const std::vector<Pt>& pts) override {
        std::vector<wxPoint> wp;
        wp.reserve(pts.size());
        for (const auto& p : pts)
            wp.push_back(wxPoint(int(std::lround(p.first)),
                                 int(std::lround(p.second))));
        dc.SetBrush(wxBrush(col));
        dc.DrawPolygon(int(wp.size()), wp.data());
        dc.SetBrush(*wxTRANSPARENT_BRUSH);
    }
    void circle(double x, double y, double r) override {
        dc.DrawCircle(wxPoint(int(std::lround(x)), int(std::lround(y))),
                      int(std::lround(r)));
    }
    void text(const std::string& s, double x, double y, bool centered) override {
        wxString t = wxString::FromUTF8(s);
        int px = int(std::lround(x)), py = int(std::lround(y));
        if (centered) {
            wxSize ts = dc.GetTextExtent(t);
            px -= ts.x / 2;
            py -= ts.y / 2;
        }
        dc.DrawText(t, px, py);
    }
};

// Text inside a drawing-only shape (circle/box/triangle/diamond). The shape
// itself is in SymbolDraw; the caption is per component and justified inside
// the current width/height.
void draw_shape_text(wxDC& dc, const syms::Component& c, const Placement& pl,
                     const wxColour& ink) {
    const wxString text = wxString::FromUTF8(c.value_text);
    if (text.empty()) return;
    wxFont base = dc.GetFont();
    wxFont f = base;
    f.SetPointSize(std::max(6, std::min(72, c.note_font_size)));
    f.SetWeight(c.note_bold ? wxFONTWEIGHT_BOLD : wxFONTWEIGHT_NORMAL);
    f.SetStyle(c.note_italic ? wxFONTSTYLE_ITALIC : wxFONTSTYLE_NORMAL);
    f.SetFaceName(kSchematicFace);
    dc.SetFont(f);
    dc.SetTextForeground(ink);
    const wxSize ts = dc.GetTextExtent(text);
    const double w = std::max(6.0, c.note_w);
    const double h = std::max(6.0, c.note_h);
    const std::string a = c.note_align.size() >= 2 ? c.note_align : "cc";
    const char ha = a[0], va = a[1];
    const double pad = 4.0;
    double x = pl.x - ts.x / 2.0;
    double y = pl.y - ts.y / 2.0;
    if (ha == 'l') x = pl.x - w / 2.0 + pad;
    else if (ha == 'r') x = pl.x + w / 2.0 - pad - ts.x;
    if (va == 't') y = pl.y - h / 2.0 + pad;
    else if (va == 'b') y = pl.y + h / 2.0 - pad - ts.y;
    dc.DrawText(text, wxPoint(int(x), int(y)));
    if (c.note_underline) {
        dc.SetPen(wxPen(ink, 1));
        dc.DrawLine(int(x), int(y + ts.y - 1), int(x + ts.x),
                    int(y + ts.y - 1));
    }
    dc.SetFont(base);
}

// Cosmetic text notes and port labels: the content is per component, unlike
// the fixed gate artwork, so it is drawn here rather than in SymbolDraw.
void draw_note_text(wxDC& dc, const syms::Component& c, const Placement& pl,
                    const wxColour& ink) {
    const wxString text = wxString::FromUTF8(c.value_text);
    if (text.empty()) return;
    wxFont base = dc.GetFont();
    wxFont f = base;
    const int size = std::max(6, std::min(72, c.note_font_size));
    f.SetPointSize(size);
    f.SetWeight(c.note_bold ? wxFONTWEIGHT_BOLD : wxFONTWEIGHT_NORMAL);
    f.SetStyle(c.note_italic ? wxFONTSTYLE_ITALIC : wxFONTSTYLE_NORMAL);
    f.SetUnderlined(false);
    dc.SetFont(f);
    dc.SetTextForeground(ink);
    wxSize ts = dc.GetTextExtent(text);
    const int x = int(pl.x - ts.x / 2.0);
    const int y = int(pl.y - ts.y / 2.0);
    dc.DrawText(text, x, y);
    if (c.note_underline) {
        dc.SetPen(wxPen(ink, 1));
        const int uy = y + ts.y - 1;
        dc.DrawLine(x, uy, x + ts.x, uy);
    }
    dc.SetFont(base);
}

void draw_pin_label(wxDC& dc, const syms::Component& c, const Placement& pl,
                    const wxColour& ink) {
    const wxString text = wxString::FromUTF8(c.value_text);
    if (text.empty()) return;
    wxFont base = dc.GetFont();
    wxFont f = base;
    const int size = std::max(6, std::min(72, c.note_font_size));
    f.SetPointSize(size);
    f.SetWeight(c.note_bold ? wxFONTWEIGHT_BOLD : wxFONTWEIGHT_NORMAL);
    f.SetStyle(c.note_italic ? wxFONTSTYLE_ITALIC : wxFONTSTYLE_NORMAL);
    f.SetUnderlined(false);
    dc.SetFont(f);
    dc.SetTextForeground(ink);
    wxSize ts = dc.GetTextExtent(text);
    // The circle is local (0,-7); follow it under rotation/flip, but keep the
    // port name horizontal and lateral to it. Clear the stem when it points
    // towards the label.
    Pt rc = annotation_transform_pt({0.0, -7.0}, pl);
    Pt rs = annotation_transform_pt({0.0, 16.0}, pl);
    const double circle_x = pl.x + rc.first;
    const double circle_y = pl.y + rc.second;
    const double stem_x = pl.x + rs.first;
    const bool right = !(stem_x > circle_x + 0.01);
    const int x = right ? int(circle_x + 9.0)
                        : int(circle_x - 9.0 - ts.x);
    const int y = int(circle_y - ts.y / 2.0);
    dc.DrawText(text, x, y);
    if (c.note_underline) {
        dc.SetPen(wxPen(ink, 1));
        const int uy = y + ts.y - 1;
        dc.DrawLine(x, uy, x + ts.x, uy);
    }
    dc.SetFont(base);
}

} // namespace

// ---------------------------------------------------------------------------
void draw_symbol(wxDC& dc, const syms::Component& c, const Placement& pl,
                 bool selected) {
    wxColour custom;
    if (!selected && !c.note_stroke.empty())
        custom = wxColour(wxString::FromUTF8(c.note_stroke));
    wxColour ink = selected ? kSel : (custom.IsOk() ? custom : kInk);
    dc.SetPen(wxPen(ink, int(kWire)));
    dc.SetBrush(*wxTRANSPARENT_BRUSH);

    WxTarget target(dc, ink);
    Rgb ink_rgb{(unsigned char)ink.Red(), (unsigned char)ink.Green(),
                (unsigned char)ink.Blue()};
    draw_body_placed(target, c.kind, pl.x, pl.y, pl.rot, pl.flip_h, pl.flip_v,
                     ink_rgb);

    // Cosmetic text/port notes have per-component content, not fixed artwork.
    if (c.kind == Kind::ANNOT_TEXT) {
        draw_note_text(dc, c, pl, ink);
        return;
    }
    if (c.kind == Kind::ANNOT_PIN) {
        draw_pin_label(dc, c, pl, ink);
        return;
    }
    if (c.kind == Kind::ANNOT_CIRCLE || c.kind == Kind::ANNOT_RECT ||
        c.kind == Kind::ANNOT_TRIANGLE || c.kind == Kind::ANNOT_DIAMOND) {
        draw_shape_text(dc, c, pl, ink);
        return;
    }
    // Coupling markers and the remaining cosmetic notation carry no
    // reference/value label.
    if (c.kind == Kind::K || syms::is_annotation(c.kind)) return;

    wxFont base = dc.GetFont();

    // Ground is anonymous: show neither a reference nor a value, just the
    // glyph. VDD is special -- it's a supply rail, so it always reads "VDD"
    // with the DC voltage underneath.
    if (c.kind == Kind::GND) return;

    bool three_pin = c.kind == Kind::NMOS || c.kind == Kind::PMOS ||
                     c.kind == Kind::NPN || c.kind == Kind::PNP;

    double bx0, by0, bx1, by1;
    symbol_bbox(c, pl, bx0, by0, bx1, by1, 2.0);
    // A transistor's labels sit beside the *artwork*, not out at the tips of
    // the drain/source leads. The full bbox is dominated by those long pins,
    // which pushed the name well above the device.
    if (three_pin) symbol_body_bbox(c, pl, bx0, by0, bx1, by1, 0.5);
    if (c.kind == Kind::VDD) {
        // A supply rail always reads just "VDD" above the glyph. Its voltage
        // is a DC-analysis setting, not a per-symbol value, so nothing is
        // drawn underneath.
        double fs = std::max(6, std::min(72, c.ref_font_size));
        wxFont f = base;
        f.SetPointSize(int(fs));
        f.SetStyle(wxFONTSTYLE_NORMAL);
        f.SetWeight(wxFONTWEIGHT_NORMAL);
        f.SetFaceName(kSchematicFace);
        dc.SetFont(f);
        const wxString text = "VDD";
        const wxSize ts = dc.GetTextExtent(text);
        double cx = (bx0 + bx1) / 2.0;
        dc.SetTextForeground(kRefInk);
        if (c.show_ref)
            dc.DrawText(text, wxPoint(int(cx - ts.x / 2.0 + c.label_dx),
                                      int(by0 - ts.y + c.label_dy)));
        dc.SetTextForeground(kRefInk);
        dc.SetFont(base);
        return;
    }

    // Text placement. A *horizontal* component (its body runs left-to-right)
    // puts the reference above the body and the value below it, both centred;
    // a *vertical* component stacks the two to the right of the body. The
    // anchor distances come from symbol_bbox, which unions the drawn body, so
    // each kind uses its own size instead of one fixed offset.
    double fs = std::max(6, std::min(72, c.ref_font_size));

    wxFont ref_font = base;
    ref_font.SetPointSize(int(fs));
    ref_font.SetStyle(wxFONTSTYLE_NORMAL);
    ref_font.SetWeight(wxFONTWEIGHT_NORMAL);
    ref_font.SetFaceName(kSchematicFace);
    dc.SetFont(ref_font);
    dc.SetTextForeground(kRefInk);
    wxString ref_text = wxString::FromUTF8(c.ref);
    const wxSize ref_ts = dc.GetTextExtent(ref_text);
    const int ref_w = ref_ts.x;
    const int ref_h = ref_ts.y;
    auto draw_ref = [&](int x, int y) {
        dc.SetFont(ref_font);
        dc.DrawText(ref_text, wxPoint(int(x + c.label_dx),
                                      int(y + c.label_dy)));
    };
    double lh = ref_h;

    // Only the kinds whose value is meaningful show it. A stale value on a
    // nullor / transistor / coupling marker must never leak onto the canvas.
    wxString val_text = (syms::has_value(c.kind) && !c.value_text.empty())
                            ? wxString::FromUTF8(c.value_text)
                            : wxString();
    if (c.kind == Kind::IS || c.kind == Kind::SBLK)
        val_text = wxString::FromUTF8(syms::poly_display(c));

    bool amplifier = c.kind == Kind::OPAMP || c.kind == Kind::OTA ||
                     c.kind == Kind::FDOTA || c.kind == Kind::GM ||
                     c.kind == Kind::AMP || c.kind == Kind::FDOPAMP ||
                     c.kind == Kind::NULLOR;
    // OTA/Gm are tall trapezoids, but their signal path is still left-to-right:
    // give them the same above/below label layout as the other amplifiers.
    // A quarter-turn makes the pins vertical, and then the side branch is right.
    bool horizontal = amplifier ? (pl.rot % 180 == 0)
                                : (bx1 - bx0) >= (by1 - by0);
    double cx = (bx0 + bx1) / 2.0;
    // A tight margin. Horizontal passive/amplifier labels hug the body (the
    // bbox already pads), and the resistor/inductor/op-amp bodies do not need
    // the full bounding box height, so pull them in a little more.
    const bool bjt = c.kind == Kind::NPN || c.kind == Kind::PNP;
    double gap = bjt ? 0.0 : (three_pin ? 0.5 : 1.5);
    double val_gap = amplifier ? 10.0 : 2.0;
    if (horizontal) {
        switch (c.kind) {
            case Kind::R:
            case Kind::L:
            case Kind::AMP:
            case Kind::OPAMP:
            case Kind::FDOPAMP:
            case Kind::OTA:
            case Kind::GM:
                gap = 0.0; // body box is taller than the ink: hug it
                break;
            case Kind::C:
                gap = 4.0; // horizontal capacitor: clear the tall plates
                break;
            case Kind::NULLOR:
            case Kind::E:
            case Kind::G:
            case Kind::CCCS:
            case Kind::CCVS:
            case Kind::IS:
            case Kind::SBLK:
                // The two-port boxes have a flat top edge; lift the reference
                // a little more so it does not sit on the outline.
                gap = 4.0;
                break;
            default:
                gap = 1.5;
                break;
        }
    }
    double marker_x = bx1 + gap, marker_y = by1 + gap;

    // A transistor turned sideways has its body across the label's old
    // above-the-part anchor. Put the reference below the body instead, where
    // the value text already sits for a horizontal part.
    if (three_pin && horizontal) {
        // The gate lead points up or down on a sideways transistor; put the
        // reference on the other vertical side instead of across the lead.
        bool gate_below = false;
        auto offs = pin_offsets(c.kind);
        if (offs.size() > 1) gate_below = transform_pt(offs[1], pl).second > 0.0;
        if (c.show_ref) {
            double ry = gate_below ? (by0 - 4.0 - ref_h) : (by1 + 4.0);
            draw_ref(int(cx - ref_w / 2.0), int(ry));
        }
        dc.SetFont(base);
        return;
    }

    if (horizontal) {
        if (c.show_ref)
            draw_ref(int(cx - ref_w / 2.0), int(by0 - gap - lh));
        if (!val_text.IsEmpty()) {
            wxFont val_font = base;
            val_font.SetPointSize(int(fs));
            val_font.SetStyle(wxFONTSTYLE_ITALIC);
            dc.SetFont(val_font);
            dc.SetTextForeground(kValInk);
            wxSize vs = dc.GetTextExtent(val_text);
            double vy = by1 + val_gap;
            dc.DrawText(val_text, wxPoint(int(cx - vs.x / 2.0 + c.value_dx),
                                          int(vy + c.value_dy)));
            marker_x = cx + vs.x / 2.0 + 2.0;
            marker_y = vy;
            dc.SetTextForeground(kRefInk);
        } else {
            marker_x = cx + ref_w / 2.0 + 2.0;
            marker_y = by0 - gap - lh;
        }
    } else {
        // A three-pin transistor has its gate on one side (left normally, right
        // when mirrored), drain top, source bottom. The label sits on the side
        // OPPOSITE the gate and toward the top, so neither the gate wire nor
        // the drain lead rides over it.
        double tx = bx1 + gap;
        double stack_y = by0 + gap;
        bool left_labels = false;
        if (three_pin) {
            auto offs = pin_offsets(c.kind);
            if (offs.size() > 1) {
                Pt g = transform_pt(offs[1], pl); // gate offset in world frame
                // Gate on the right -> label on the left (and vice versa).
                if (g.first > 0.0) {
                    tx = bx0 - gap - ref_w;
                    left_labels = true;
                }
            }
        }
        if (c.show_ref) draw_ref(int(tx), int(stack_y));
        if (!val_text.IsEmpty()) {
            wxFont val_font = base;
            val_font.SetPointSize(int(fs));
            val_font.SetStyle(wxFONTSTYLE_ITALIC);
            dc.SetFont(val_font);
            dc.SetTextForeground(kValInk);
            wxSize vs = dc.GetTextExtent(val_text);
            const double vx = left_labels ? (bx0 - gap - vs.x) : tx;
            dc.DrawText(val_text,
                        wxPoint(int(vx + c.value_dx),
                                int(stack_y + lh + c.value_dy)));
            dc.SetTextForeground(kRefInk);
        }
        marker_x = tx;
        marker_y = stack_y + (val_text.IsEmpty() ? 0 : lh) + lh;
    }
    dc.SetFont(base);
}

void symbol_bbox(const syms::Component& c, const Placement& pl, double& x0,
                 double& y0, double& x1, double& y1); // in SymbolGeom.cpp

wxBitmap symbol_swatch(syms::Kind k, int w, int h) {
    wxBitmap bmp(w, h);
    wxMemoryDC dc(bmp);
    dc.SetBackground(*wxWHITE_BRUSH);
    dc.Clear();
    // Scale the artwork with the bitmap so a high-DPI (larger) swatch draws a
    // proportionally larger symbol rather than the same glyph in more padding.
    double sc = 0.36 * double(w) / 40.0;
    int pen = std::max(1, int(std::lround(kWire * double(w) / 40.0)));
    dc.SetPen(wxPen(kInk, pen));
    dc.SetBrush(*wxTRANSPARENT_BRUSH);
    dc.SetUserScale(sc, sc);
    WxTarget swatch_target(dc, kInk);
    Rgb swatch_ink{(unsigned char)kInk.Red(), (unsigned char)kInk.Green(),
                    (unsigned char)kInk.Blue()};
    draw_body_placed(swatch_target, k, w / (2 * sc), h / (2 * sc), 0, false,
                     false, swatch_ink);
    dc.SelectObject(wxNullBitmap);
    return bmp;
}

} // namespace envlp
