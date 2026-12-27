#pragma once
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace syms {

// ---------------------------------------------------------------------------
// Component kinds and their pin/node conventions
// ---------------------------------------------------------------------------
//   R, C, L : 2 pins  [a, b]
//   V       : 2 pins  [+ , -]        (branch current unknown)
//   I       : 2 pins  [head, tail]   (current exits head, flows through the
//                                     external circuit, re-enters at tail)
//   E (VCVS): 4 pins  [out+, out-, ctrl+, ctrl-]   (branch current unknown)
//   G (VCCS): 4 pins  [out+, out-, ctrl+, ctrl-]
//   NMOS/PMOS: 3 pins [D, G, S]      (no body terminal)
//   NPN/PNP : 3 pins  [C, B, E]      (optional internal node when rb is on)
//   GND     : 1 pin   always node "0"
//   VDD     : 1 pin   always net "VDD" (supply; PSR/PSRR excitation)
//   D       : 2 pins  [A, K]         diode small-signal equivalent
//   T       : 4 pins  [p+, p-, s+, s-]  transformer (two coupled windings)
//   K       : 0 pins  inductor coupling; `links` names the two inductors
//   NULLOR  : 4 pins  [in+, in-, out+, out-]  ideal two-port (nullator input
//             port shunted to a norator output port: infinite gain)
//   OPAMP   : 3 pins  [in+, in-, out]   finite-gain VCVS (value = A)
//   OTA     : 3 pins  [in+, in-, out]   transconductance amplifier (value = gm);
//             the same as the op-amp -- a differential input and a single
//             ended output -- but it converts voltage to current, and its
//             output resistance is a parallel resistance, not a series one
//   FDOTA   : 4 pins  [in+, in-, out+, out-]  fully differential OTA
//   FDOPAMP : 4 pins  [in+, in-, out+, out-]  fully differential op-amp
//   AMP     : 2 pins  [in, out]      gain block, inverting side grounded
//   GM      : 2 pins  [in, out]      transconductance: the same as the
//             amplifier, but it converts voltage to current (value = gm)
//   IS      : 2 pins  [in, out]      ideal 1/s block  (integrator)
//   SBLK    : 2 pins  [in, out]      ideal s block    (differentiator)
//   CCCS(F) : 4 pins  [ctrl+, ctrl-, out+, out-]  current-controlled
//   CCVS(H) : 4 pins  [ctrl+, ctrl-, out+, out-]  current-controlled
//             (input port is a short; the control current is sensed there)
// ---------------------------------------------------------------------------
enum class Kind {
    R, C, L, V, I, E, G, NMOS, PMOS, NPN, PNP, GND,
    VDD, D, T, K, NULLOR, OPAMP, OTA, FDOTA, FDOPAMP, AMP, GM, IS, SBLK, CCCS, CCVS,
    BSUM, BMUL,
    // Cosmetic schematic notation. These are drawing-only parts: they have no
    // pins, take no part in the netlist or the analysis, and exist so a
    // schematic can be annotated the way an application note is.
    ANNOT_PLUS, ANNOT_MINUS, ANNOT_ARROW, ANNOT_AND, ANNOT_OR,
    ANNOT_NOT, ANNOT_NAND, ANNOT_NOR, ANNOT_XOR, ANNOT_XNOR,
    ANNOT_ADC, ANNOT_DAC, ANNOT_SWITCH, ANNOT_SPDT, ANNOT_TGATE,
    ANNOT_COMPARATOR, ANNOT_SUM, ANNOT_MUL,
    ANNOT_CIRCLE, ANNOT_RECT, ANNOT_TRIANGLE, ANNOT_DIAMOND,
    ANNOT_PIN, ANNOT_TEXT, ANNOT_DOT
};

std::string kind_token(Kind k);   // "R", "NMOS", ...
std::string kind_display(Kind k); // "Resistor", "N-MOSFET", ...
std::string ref_prefix(Kind k);   // "R", "C", "M", "Q", "GND", ...
bool kind_from_token(const std::string& t, Kind& out);

int pin_count(Kind k);
std::vector<std::string> pin_names(Kind k);

// Branch-current unknowns (KVL rows). T (one per winding) and CCVS (input
// short + floating output) own two each; every other branching kind owns one.
int branch_count(Kind k);
std::vector<std::string> branch_suffixes(Kind k); // {""}, {"p","n"}, ...
std::string branch_key(const std::string& ref, const std::string& suffix);

inline bool is_device(Kind k) {
    return k == Kind::NMOS || k == Kind::PMOS || k == Kind::NPN ||
           k == Kind::PNP || k == Kind::D;
}
inline bool is_independent_source(Kind k) {
    // VDD is now an ideal voltage source (single-pin, supply rail to
    // ground) and can be the analysis excitation just like a V source.
    return k == Kind::V || k == Kind::I || k == Kind::VDD;
}
inline bool is_ground(Kind k) { return k == Kind::GND; }
inline bool is_supply(Kind k) { return k == Kind::VDD; }
inline bool has_branch_current(Kind k) { return branch_count(k) > 0; }
inline bool is_annotation(Kind k) {
    return k == Kind::ANNOT_PLUS || k == Kind::ANNOT_MINUS ||
           k == Kind::ANNOT_ARROW || k == Kind::ANNOT_AND ||
           k == Kind::ANNOT_OR || k == Kind::ANNOT_NOT ||
           k == Kind::ANNOT_NAND || k == Kind::ANNOT_NOR ||
           k == Kind::ANNOT_XOR || k == Kind::ANNOT_XNOR ||
           k == Kind::ANNOT_ADC || k == Kind::ANNOT_DAC ||
           k == Kind::ANNOT_SWITCH || k == Kind::ANNOT_SPDT ||
           k == Kind::ANNOT_TGATE || k == Kind::ANNOT_COMPARATOR ||
           k == Kind::ANNOT_SUM || k == Kind::ANNOT_MUL ||
           k == Kind::ANNOT_CIRCLE || k == Kind::ANNOT_RECT ||
           k == Kind::ANNOT_TRIANGLE || k == Kind::ANNOT_DIAMOND ||
           k == Kind::ANNOT_PIN || k == Kind::ANNOT_TEXT ||
           k == Kind::ANNOT_DOT;
}

// ---------------------------------------------------------------------------
// Model parameters (transistor parasitics, etc.)
// ---------------------------------------------------------------------------
struct ParamDef {
    std::string name;        // key: "gm", "ro", "Cgs", ...
    std::string default_text; // default order-of-magnitude estimate
    bool parasitic;           // true => can be switched on/off by the user
    bool default_on;
    std::string unit;         // "S", "Ohm", "F" (ASCII, display only)
    std::string desc;
};

const std::vector<ParamDef>& param_defs(Kind k);

enum class UnitClass { Ohm, Farad, Henry, Siemens, Volt, Plain };
UnitClass param_unit_class(Kind k, const std::string& param);
UnitClass value_unit_class(Kind k);

// Does this component kind have a single, meaningful `value_text`? A nullor,
// a transistor, a diode, a transformer or a coupling marker does not: its
// behaviour is set by model parameters (or by its topology), so the editor must
// not offer a generic "Value" field for it. The ideal s / 1/s blocks do use one
// value: it scales their 0 dB crossing. The value editor in both the desktop app
// and the web build is driven by these three helpers, so the two stay identical.
bool has_value(Kind k);
std::string value_label(Kind k);  // "Value", "Gain", "gm"
const char* value_unit(Kind k);   // display unit: "ohm", "F", "H", "S", ""

// ---------------------------------------------------------------------------
// Component
// ---------------------------------------------------------------------------
struct Component {
    std::string ref;                     // "R1", "M2", ...
    Kind kind = Kind::R;
    std::vector<std::string> nodes;      // size == pin_count(kind)
    std::string value_text;              // "10k", "4.7u"; "" => symbolic/unity
    // Cosmetic text notes (ANNOT_TEXT) and port labels (ANNOT_PIN). The
    // content lives in value_text, exactly like a passive's value, so it
    // round-trips through the existing component XML. These style fields are
    // ignored by the electrical model.
    int note_font_size = 14;
    // Text justification for drawing-only objects: two characters, horizontal
    // (l/c/r) then vertical (t/c/b), e.g. "cc" (centre/centre), "ct", "bl".
    std::string note_align = "cc";
    bool note_bold = false;
    bool note_italic = false;
    bool note_underline = false;
    // Presentation for the drawing-only objects. `note_pts` is a local-frame
    // polyline for the multi-segment arrow; the other notation kinds ignore
    // it. Shapes use `note_stroke`/`note_fill`, with `note_filled` deciding
    // whether the fill is painted at all.
    std::vector<std::pair<double, double>> note_pts;
    // Arrow/line annotations: each end can carry an arrowhead independently,
    // so the same object is a line, a one-sided arrow, or a two-sided arrow.
    bool note_arrow_start = false;
    bool note_arrow_end = true;
    std::string note_stroke = "#10141a";
    std::string note_fill = "#ffffff";
    bool note_filled = false;
    double note_w = 44.0;       // drawing-object size (shape kinds)
    double note_h = 32.0;
    int note_opacity = 100;     // 0..100
    std::string note_layer = "foreground"; // "foreground" or "background"
    int note_order = 0;         // within the layer; larger is nearer the viewer
    // Ideal s / 1/s blocks: coefficients c0 + c1*s + ... + cn*s^n, stored
    // constant term first. Empty means the legacy/default first-order form.
    std::vector<std::string> poly_coeffs;
    // Summing junction: subtract input B instead of adding it.
    bool sum_subtract_b = false;
    bool show_ref = true;                 // draw the reference designator
    // Force this component's main value onto the drawing even when the global
    // Values switch is off.
    bool show_value = false;
    int ref_font_size = 16;               // reference designator size (px/pt)
    // User placement nudge for the reference/value block, in schematic units.
    // (0,0) keeps the automatic, symbol-aware position; dragging the label
    // stores the offset without moving the component or its pins.
    double label_dx = 0.0;
    double label_dy = 0.0;
    double value_dx = 0.0;
    double value_dy = 0.0;
    int size_db = 0;                     // order-of-magnitude offset, 10 dB steps
    // Independent V/I sources carry a DC value and an AC value, used by the
    // large-signal DC analysis and the (superposition) AC analysis respectively.
    // Defaults: DC = 0, AC = 1 (so a plain source is a standard AC stimulus and
    // a DC short/open). Ignored for non-source components.
    std::string dc_text = "0";
    std::string ac_text = "1";
    std::map<std::string, bool> param_on;          // parasitic toggles
    std::map<std::string, std::string> param_text; // per-parameter estimate
    std::map<std::string, int> param_db;           // per-parameter 10 dB offset
    // Force this parameter's "name=value" onto the drawing even when the
    // global Values switch is off (e.g. W and L on selected MOSFETs).
    std::map<std::string, bool> param_show;
    std::vector<std::string> links;      // K: the two coupled inductors
    // Device multiplicity / mirroring (MOSFETs and BJTs only):
    //   mirror_ref: the ref of the unit device this one is a copy of ("" = it
    //               is its own unit device). The copy follows the unit's model
    //               parameters, scaled by `mirror_mult`.
    //   mirror_mult: how many copies of the unit device this is (>= 1). A
    //               device with mult = m has gm, Cgs, ... scaled by m.
    std::string mirror_ref;
    // The copy is `mirror_mult / mirror_den` unit devices, so a fractional copy
    // (mirror_mult=1, mirror_den=2 => half a unit) is expressible as well as the
    // usual integer multiples.
    int mirror_mult = 1;
    int mirror_den = 1;
    // Per-parameter numeric overrides materialised when the circuit's mirrors
    // are resolved (a copy's parameters are the unit's, scaled).
    std::map<std::string, double> param_override;

    bool param_enabled(const std::string& p) const;
    double estimate() const;                       // SI value for pruning
    double param_estimate(const std::string& p) const;
    std::string value_symbol() const { return ref; } // main value symbol name

    // Copy multiplicity as an exact rational num/den (1/x for a fractional copy).
    int mirror_num() const {
        return mirror_ref.empty() || mirror_mult < 1 ? 1 : mirror_mult;
    }
    int mirror_dn() const {
        return mirror_ref.empty() || mirror_den < 1 ? 1 : mirror_den;
    }
    int multiplicity() const { return mirror_num(); }
};

// Symbol name for a device parameter: "gm_M1", "Cgd_M2", ...
std::string param_symbol(const Component& c, const std::string& p);
// Human-readable polynomial for the ideal s/1-s blocks (s^2 + 3*s + 1, or
// 1 / (...)). Used by the schematic labels and the web properties panel.
std::string poly_display(const Component& c);

// Whether `copy` may mirror `unit`: both must be the same kind, and both must
// be a mirrorable device (MOSFET or BJT) or a single-value copyable passive /
// gain block (R, C, L, D, op-amp, amp, controlled source).
bool can_mirror(const Component& unit, const Component& copy);

// Whether a component kind's single value can be copied/scaled (a resistor,
// capacitor, inductor, gain block, ...). Devices mirror their model parameters
// instead, so they are excluded here.
bool is_copyable(Kind k);

// Scale a mirrored parameter's estimate for a copy of `ratio` units of the unit
// device (ratio = mult/den, so a half copy is 0.5). Transconductances and
// capacitances scale with the copy count; resistances scale inversely.
double scale_mirror_estimate(UnitClass uc, double unit_value, double ratio);



// ---------------------------------------------------------------------------
// Circuit
// ---------------------------------------------------------------------------
struct Circuit {
    std::vector<Component> comps;

    const Component* find(const std::string& ref) const;

    // Structural validation. Returns false and fills `err` on problems:
    // duplicate refs, wrong pin counts, empty node names, missing ground.
    bool validate(std::string& err) const;
};

// Generate the next free reference for a kind: "R1", "R2", "M1", ...
std::string next_ref(const Circuit& c, Kind k);

// Materialise every mirror copy's parameters from its unit device, scaled by
// the copy count, into `param_override`. Run once after loading a circuit (and
// before analysis) so MNA and the pruner see consistent values. Also propagates
// the unit's parasitic toggles. Throws std::runtime_error on an invalid mirror
// (mismatched kinds) or a missing/cyclic unit.
void resolve_mirrors(Circuit& c);

} // namespace syms
