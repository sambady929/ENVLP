#include "core/MNA.h"
#include "core/Eng.h"
#include "core/Par.h"
#include "core/Solver.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace syms {
// A mirrored device's parameter is not an independent variable: it is the unit
// device's parameter scaled by the copy count (a current mirror leg is `mult`
// parallel unit devices). Returning `mult*gm_M1` (rather than a fresh `gm_M2`)
// lets the solver cancel e.g. gm_M1/gm_M2 -> 1 and factor gm_M4 -> 4*gm_M1,
// which is what makes a mirror's result collapse to a handful of terms. The
// unit device itself registers its own symbol, so nothing is lost.
GiNaC::ex reg_param(ParamTable& pt, const Component& c,
                    const std::string& p) {
    std::string name = param_symbol(c, p);
    GiNaC::ex sym = pt.get(name);
    UnitClass uc = param_unit_class(c.kind, p);
    pt.set(name, c.param_estimate(p), uc);
    if (!c.param_enabled(p)) pt.off.insert(name);
    if (c.mirror_ref.empty()) return sym;
    // Unit symbol name: `<param>_<unit ref>`. The unit is stamped as a normal
    // component and always registers this symbol (with its own estimate).
    GiNaC::ex usym = pt.get(p + "_" + c.mirror_ref);
    int mn = c.mirror_num(), md = c.mirror_dn();
    if (mn == md) return usym;
    switch (uc) {
        // transconductance and capacitance are additive over parallel units
        case UnitClass::Siemens:
        case UnitClass::Farad:
            return GiNaC::ex(mn) * usym / GiNaC::ex(md);
        // a resistance made of `mult` units in parallel is divided
        case UnitClass::Ohm:
            return GiNaC::ex(md) * usym / GiNaC::ex(mn);
        default:
            return usym;
    }
}

namespace {

using GiNaC::ex;
using GiNaC::matrix;

// Ideal controlled-source gains are dimensionless numbers: stamp them
// numerically so H(s) stays in terms of the real design variables. Integral
// values (including "1e5") are stamped as exact integers so downstream
// rational simplification and gcd cancellation stay exact.
// Ideal s/1-s blocks. The coefficient list is c0 + c1*s + ... + cn*s^n; an
// empty list falls back to the legacy K*s / 1/(K*s) behaviour.
ex poly_transfer_ex(const Component& c, bool reciprocal, const ex& s) {
    std::vector<std::string> coeffs = c.poly_coeffs;
    if (coeffs.empty()) {
        double k = c.estimate();
        if (!std::isfinite(k) || k == 0.0) k = 1.0;
        coeffs = {"0", std::to_string(k)};
    }
    ex p = 0;
    ex sp = 1;
    for (const auto& text : coeffs) {
        double v = 0.0;
        if (!eng::parse_value(text, v) || !std::isfinite(v)) v = 0.0;
        p += ex(v) * sp;
        sp *= s;
    }
    if (!reciprocal) return p;
    if (p.is_zero())
        throw std::runtime_error("1/s block denominator is zero");
    return (ex(1) / p).normal();
}

ex gain_ex(const Component& c) {
    const std::string& t = c.value_text;
    bool plain = !t.empty();
    for (char ch : t)
        if (!((ch >= '0' && ch <= '9') || ch == '.' || ch == '+' ||
              ch == '-' || ch == 'e' || ch == 'E'))
            plain = false;
    double v = 0.0;
    if (plain) {
        try {
            v = std::strtod(t.c_str(), nullptr);
        } catch (...) {
            v = c.estimate();
        }
    } else {
        v = c.estimate();
    }
    if (!std::isfinite(v)) v = c.estimate();
    double ri = std::round(v);
    if (std::fabs(v - ri) < 1e-12 * (1.0 + std::fabs(v)) &&
        std::fabs(ri) < 1e15)
        return ex(static_cast<long>(ri));
    return ex(v);
}

// The VCVS gain in the amplifiers' named-symbol family (A_<ref>): a bare
// 1e+06 in an expression is opaque, A_E1 is not. A gain of exactly 1
// collapses to the literal 1 -- unity is both the commonest case and the
// cleanest form, and printing "A_E1" for it would only add noise.
ex vcvS_gain(ParamTable& pt, const Component& c) {
    ex g = gain_ex(c);
    double v = 0.0;
    try {
        v = GiNaC::ex_to<GiNaC::numeric>(g).to_double();
    } catch (...) {
        return g;
    }
    if (std::fabs(v - 1.0) < 1e-12) return ex(1);
    std::string name = "A_" + c.ref;
    ex sym = pt.get(name);
    pt.set(name, v, UnitClass::Plain);
    return sym;
}

// The symbolic value of a component, mirror-aware: a copy of a unit passive
// contributes `mult * value_unit` (Rf = 6*Rin), so a copied R/C/L's own symbol
// never appears and the ratio collapses to a number (Rf/Rin -> 6). The
// `resistance`/unit-class scaling matches resolve_mirrors: a series copy
// multiplies R/L and divides C.
} // namespace

ex value_symbol_scaled(ParamTable& pt, const Circuit& circ, const Component& c) {
    std::string name = c.ref; // the value symbol is the reference (R1, C1...)
    ex sym = pt.get(name);
    pt.set(name, c.estimate(), value_unit_class(c.kind));
    if (c.mirror_ref.empty()) return sym;
    const Component* unit = circ.find(c.mirror_ref);
    if (!unit) return sym;
    ex usym = pt.get(unit->ref);
    pt.set(unit->ref, unit->estimate(), value_unit_class(unit->kind));
    int mn = c.mirror_num(), md = c.mirror_dn();
    if (mn == md) return usym;
    switch (value_unit_class(c.kind)) {
        case UnitClass::Ohm:
        case UnitClass::Henry:
        case UnitClass::Plain:
            return ex(mn) * usym / ex(md);
        case UnitClass::Farad:
            return ex(md) * usym / ex(mn);
        default:
            return usym;
    }
}

namespace {


// Amplifier gain as a *symbolic* design variable A_<ref>, with the user's
// estimate registered so the magnitude pruner can simplify A/(A+1) -> 1 when
// A = 1e9. Used for the amplifier-like blocks (op-amp, fully-differential
// op-amp, generic gain block) so a feedback expression keeps A visible and
// reduces symbolically. A negative value_text (e.g. "-100") makes the symbol
// negative while the registered estimate stays positive, so the magnitude
// pruning keeps working: the returned expression is sign * A_<ref>.
ex amp_gain(ParamTable& pt, const Component& c) {
    std::string name = "A_" + c.ref;
    ex sym = pt.get(name);
    double a = c.estimate();
    double mag = std::fabs(a);
    // An explicit value of zero is meaningful: it is the zero-gain limit used
    // by return-ratio H0 extraction. Only non-finite values fall back to the
    // unity estimate (an empty/unparseable value already estimates to 1).
    if (!std::isfinite(mag)) mag = 1.0;
    pt.set(name, mag, UnitClass::Plain);
    return (a < 0.0) ? -sym : sym;
}

// A transconductance amplifier's gain: the symbol gm_<ref>, with the
// component's own value (e.g. "1m" = 1 mS). A negative value_text makes the
// symbol negative, like the op-amp's gain.
ex amp_gm(ParamTable& pt, const Component& c) {
    std::string name = "gm_" + c.ref;
    ex sym = pt.get(name);
    double g = c.estimate();
    double mag = std::fabs(g);
    // Keep an explicit zero gm: H0 for an OTA/Gm is the network with the
    // controlled output current switched off (its Rout/parasitics remain).
    if (!std::isfinite(mag)) mag = 1e-3;
    pt.set(name, mag, UnitClass::Plain);
    return (g < 0.0) ? -sym : sym;
}

// The op-amp's gain-bandwidth product as a symbol GBW_<ref>, in *rad/s* (the
// user enters Hz, so we convert: the symbol is the unity-gain angular
// frequency). This keeps the symbolic pole A/GBW free of explicit 2*pi terms.
ex amp_gbw(ParamTable& pt, const Component& c) {
    std::string name = param_symbol(c, "GBW");
    ex sym = pt.get(name);
    pt.set(name, 2.0 * M_PI * c.param_estimate("GBW"), UnitClass::Plain);
    return sym;
}

// Add the single dominant pole implied by an op-amp's gain-bandwidth product.
// A first-order op-amp has A(s) = A0/(1 + s/w0) with w0 = GBW/A0, where GBW is
// the unity-gain angular frequency in rad/s. The VCVS KVL row `k` (whose
// output sits at node `out`) gains an extra (s/w0)*v_int term, where v_int is
// the amplifier's internal output voltage *before* its series output
// resistance: v_int = v(out) - Rout*i_k. Substituting that gives
//     s*A/GBW * v(out)  -  s*A/GBW*Rout * i_k
// so the pole multiplies the internal voltage, not the loaded external node.
// (Applying it to v(out) instead would make the output impedance
// Rout/(1+s/w0) and would not match an op-amp macro-model whose Rout is
// outside the gain stage.) GBW is optional: when it is switched off (or
// non-positive) this is a no-op and the amplifier is ideal (infinite
// bandwidth).
void add_gbw_pole(MnaSystem& sys, const Component& c, const ex& gain,
                  const ex& gbw, int k, int out, const ex& s,
                  const ex& rout = ex(0)) {
    if (!c.param_enabled("GBW")) return;
    if (c.param_estimate("GBW") <= 0.0) return;
    if (out >= 0) sys.Y(k, out) += s * gain / gbw;
    if (!rout.is_zero()) sys.Y(k, k) -= s * gain / gbw * rout;
}

// Mutual inductance is kept as one symbol, M_<ref>, rather than expanded to
// k*sqrt(Lp*Ls) in every stamp. The symbol carries the numeric estimate for
// pruning/plotting, while the transfer-function form stays compact.
ex mutual_symbol(MnaSystem& sys, const Component& c, double k,
                 double lp, double ls, const std::string& definition) {
    std::string name = "M_" + c.ref;
    ex sym = sys.params.get(name);
    if (k > 1.0) k = 1.0;
    if (k < -1.0) k = -1.0;
    double m = k * std::sqrt(std::max(0.0, lp * ls));
    sys.params.set(name, m, UnitClass::Henry);
    sys.params.defs[name] = definition;
    return sym;
}

// --- structural series folding (low-entropy by construction) --------------
//
// Two components are in SERIES when they share a node that no other component
// touches. That is the whole test: a clean, degree-2 internal node. Whether the
// pair is then collapsed depends only on whether that intermediate node is
// USED:
//   * if nothing reads it, fold it -- the pair is one branch and becomes one
//     held atom (`R2+R3`), so a parallel partner reads `R1||(R2+R3)`;
//   * if it is used (e.g. it is the analysis output node, or a DC sweep prints
//     every node, or a tapped divider measures through it), it is NOT in series
//     for this analysis, so it is left alone and stays probeable.
//
// A T-coil's two inductors do share a node, but the bridge capacitor also
// touches it, so the node is not degree-2 and they are not in series. A
// tapped voltage divider's midpoint is degree-2 but is used -> not collapsed.
//
// Nodes are folded into chains: joining the elements at a node rebuilds the
// branch, so a three-deep chain R1+R2+R3 folds to one held sum as well.
struct HeldPassive {
    GiNaC::ex value;    // held atom: a symbol, or a ser()/par() combination
    double est = 1.0;   // numeric estimate (ranking / pruning)
    UnitClass cls = UnitClass::Ohm;
};

// Whether any of this component's optional (parasitic) parameters is switched
// on. Such a component is no longer a plain 2-terminal R/C/L for the structural
// series fold, so the fold must leave it alone.
bool has_enabled_parasitic(const Component& c) {
    for (const auto& d : param_defs(c.kind))
        if (d.parasitic && c.param_enabled(d.name)) return true;
    return false;
}

// Fold series pairs of same-class passives into held atoms. `used_nodes` are
// nodes the caller will probe: they are never folded. Every symbol folded away
// is registered in `params` so the magnitude pruner still knows it. Returns
// synthetic-ref -> held value; the synthetic components are appended to
// `circ.comps`.
std::map<std::string, HeldPassive> fold_series_passives(
    Circuit& circ, ParamTable& params, const std::set<std::string>& used_nodes) {
    std::map<std::string, HeldPassive> held;
    auto cls_of = [](Kind k) {
        return k == Kind::R   ? UnitClass::Ohm
               : k == Kind::C ? UnitClass::Farad
                              : UnitClass::Henry;
    };
    auto value_of = [&](const Component& c) -> GiNaC::ex {
        // An already-folded synthetic keeps its held atom. A real passive uses
        // the mirror-aware value: a copy of a unit contributes `mult * unit`
        // (so R2 -> R1, R3 -> R1 here), which lets a parallel partner read
        // R1||(R1+R1) instead of R1||(R2+R3) -- the whole point of "copy of".
        auto it = held.find(c.ref);
        return it != held.end() ? it->second.value
                                : value_symbol_scaled(params, circ, c);
    };
    auto est_of = [&](const Component& c) -> double {
        auto it = held.find(c.ref);
        return it != held.end() ? it->second.est : c.estimate();
    };
    // A node the caller reads: never fold it away.
    auto is_used = [&](const std::string& n) {
        return used_nodes.count(n) != 0;
    };
    // Inductors named by a coupling marker are not independent two-terminal
    // branches: folding one into a synthetic L would discard the mutual term
    // (and leave the marker pointing at a component that no longer exists).
    std::set<std::string> coupled;
    for (const auto& c : circ.comps)
        if (c.kind == Kind::K)
            for (const auto& r : c.links) coupled.insert(r);

    int synth = 0;
    for (bool changed = true; changed;) {
        changed = false;
        // Which R/C/L branches touch each node; and the total degree of each
        // node (every component terminal, so a device pin or a source counts).
        std::map<std::string, std::vector<int>> at;
        std::map<std::string, int> degree;
        for (size_t i = 0; i < circ.comps.size(); ++i) {
            const Component& c = circ.comps[i];
            if (c.kind == Kind::R || c.kind == Kind::C || c.kind == Kind::L) {
                at[c.nodes[0]].push_back(int(i));
                if (c.nodes[1] != c.nodes[0]) at[c.nodes[1]].push_back(int(i));
            }
            for (const auto& n : c.nodes) ++degree[n];
        }
        for (const auto& kv : at) {
            const std::string& m = kv.first;
            if (m == "0" || m == "GND") continue;   // ground is a terminal
            if (is_used(m)) continue;               // probed: keep it real
            if (degree.count(m) && degree[m] != 2) continue; // not a clean node
            const auto& inc = kv.second;
            if (inc.size() != 2) continue;
            int i = inc[0], j = inc[1];
            if (i == j) continue;
            Component a = circ.comps[i];
            Component b = circ.comps[j];
            if (a.kind != b.kind) continue;         // same class only
            if (a.kind == Kind::L &&
                (coupled.count(a.ref) || coupled.count(b.ref)))
                continue;                           // a coupled inductor is no 2-terminal L
            if (has_enabled_parasitic(a) || has_enabled_parasitic(b))
                continue;                           // parasitics break the fold
            std::string oa = (a.nodes[0] == m) ? a.nodes[1] : a.nodes[0];
            std::string ob = (b.nodes[0] == m) ? b.nodes[1] : b.nodes[0];
            if (oa == ob) continue;                 // would be a shunt

            UnitClass cls = cls_of(a.kind);
            GiNaC::ex x = value_of(a), y = value_of(b);
            double ex_ = est_of(a), ey = est_of(b);
            GiNaC::ex hv;
            double hest;
            if (cls == UnitClass::Farad) {
                // capacitors in series combine as a parallel product
                hv = par_ex(x, y);
                hest = (ex_ * ey) / (ex_ + ey);
            } else {
                // resistors / inductors in series add: a held sum
                hv = make_series({x, y});
                hest = ex_ + ey;
            }
            // Register every folded-away original so pruning still sees it.
            params.set(a.ref, ex_, cls_of(a.kind));
            params.set(b.ref, ey, cls_of(b.kind));

            Component s;
            s.kind = a.kind;
            s.ref = "__FOLD" + std::to_string(synth++);
            s.nodes = {oa, ob};
            circ.comps.push_back(s);
            held[s.ref] = HeldPassive{hv, hest, cls};
            circ.comps.erase(circ.comps.begin() + std::max(i, j));
            circ.comps.erase(circ.comps.begin() + std::min(i, j));
            changed = true;
            break; // indices changed: rescan
        }
    }
    return held;
}

} // namespace

MnaSystem build_mna(const Circuit& cin, const std::string& input_ref) {
    return build_mna(cin, input_ref, std::set<std::string>{});
}

MnaSystem build_mna(const Circuit& cin, const std::string& input_ref,
                    const std::set<std::string>& used_nodes) {
    return build_mna(cin, input_ref, used_nodes, nullptr);
}

MnaSystem build_mna(const Circuit& cin, const std::string& input_ref,
                    const std::set<std::string>& used_nodes,
                    const MnaDcSupply* dc_supply) {
    // Resolve mirror copies into concrete scaled parameters first, so the MNA
    // stamp and the pruner both see the materialised device model.
    Circuit circ = cin;
    resolve_mirrors(circ);

    // Summing/multiplier junctions are block-diagram operators: their inputs
    // must come from an s/1-s block output. Outputs may drive anything.
    for (const auto& c : circ.comps) {
        if (c.kind != Kind::BSUM && c.kind != Kind::BMUL) continue;
        for (int pin = 0; pin < 2 && pin < int(c.nodes.size()); ++pin) {
            const std::string& node = c.nodes[pin];
            bool driven = false;
            for (const auto& d : circ.comps) {
                if (&d == &c) continue;
                if (d.kind != Kind::IS && d.kind != Kind::SBLK) continue;
                if (d.nodes.size() > 1 && d.nodes[1] == node) {
                    driven = true;
                    break;
                }
            }
            if (!driven)
                throw std::runtime_error(
                    c.ref + ": " + (pin == 0 ? "A" : "B") +
                    " input must be driven by an s or 1/s block");
        }
    }

    // VDD is a single anonymous supply net: two VDD symbols are electrically
    // one ideal source on the same rail. Collapse extra VDD components so they
    // do not each allocate the same branch unknown (which left a zero MNA row
    // and a spurious "floating / singular" error).
    {
        bool seen_vdd = false;
        for (auto it = circ.comps.begin(); it != circ.comps.end();) {
            if (it->kind == Kind::VDD) {
                if (seen_vdd) { it = circ.comps.erase(it); continue; }
                seen_vdd = true;
            }
            ++it;
        }
    }

    std::string err;
    if (!circ.validate(err)) throw std::runtime_error(err);

    const Component* in = circ.find(input_ref);
    if (!in && !input_ref.empty())
        throw std::runtime_error("input source '" + input_ref + "' not found");
    if (in && !is_independent_source(in->kind))
        throw std::runtime_error("input must be an ideal source (V or I), got " +
                                 in->ref + " (" + kind_display(in->kind) + ")");

    MnaSystem sys;
    ex s = sys.params.get("s");
    const bool dc_mode = dc_supply != nullptr;
    if (dc_mode) {
        // A per-polarity threshold: an NMOS and a PMOS have different Vth.
        // Registered as plain symbols so they appear in the operating point.
        sys.params.set("Vthn", dc_supply->vthn, UnitClass::Volt);
        sys.params.set("Vthp", dc_supply->vthp, UnitClass::Volt);
    }
    // DC source value as a SYMBOL (the source's own name: V1, VDD, I1), so the
    // operating point reads as a design equation. The numeric DC value the user
    // entered is registered as the symbol's estimate, used for pruning and for
    // numeric evaluation. (In AC/TF mode the selected input is a numeric unit
    // drive instead, so this is DC-only.)
    auto dc_source_symbol = [&](const Component& c, const std::string& est_text) {
        // A copy of another source is `mult * <unit>`: the symbol is the unit's
        // own name, so the report reads I2 = 2*I1 (never two uncorrelated
        // symbols).
        const Component* unit =
            c.mirror_ref.empty() ? nullptr : circ.find(c.mirror_ref);
        const std::string& name = unit ? unit->ref : c.ref;
        double est = 0.0;
        if (!eng::parse_value(est_text, est)) est = 0.0;
        if (unit) {
            double ue = 0.0;
            if (eng::parse_value(unit->dc_text, ue)) est = ue;
        }
        sys.params.set(name, est, UnitClass::Volt);
        ex sym = sys.params.get(name);
        if (unit && c.mirror_num() != c.mirror_dn())
            return ex(c.mirror_num()) * sym / ex(c.mirror_dn());
        return sym;
    };

    // Fold genuine series groups of same-class passives into held atoms BEFORE
    // anything is stamped (low-entropy by construction: R2+R3 becomes a held
    // sum, so the parallel deferral below combines R1 with it and prints
    // R1||(R2+R3) without ever expanding the pair). Nodes the caller probes are
    // protected so they stay real, resolvable unknowns.
    std::map<std::string, HeldPassive> held =
        fold_series_passives(circ, sys.params, used_nodes);
    auto held_of = [&](const Component& c) -> const HeldPassive* {
        auto it = held.find(c.ref);
        return it == held.end() ? nullptr : &it->second;
    };

    // --- collect node names (ground = "0"; "GND" is normalized to "0") ---
    std::vector<std::string> nodes;
    std::set<std::string> seen;
    auto add_node = [&](const std::string& raw) {
        std::string nd = (raw == "GND") ? "0" : (raw == "VDD") ? "VDD" : raw;
        if (seen.insert(nd).second) nodes.push_back(nd);
    };
    for (const auto& c : circ.comps) {
        for (const auto& n : c.nodes) add_node(n);
    }
    if (!seen.count("0"))
        throw std::runtime_error(
            "no ground reference (place a Ground symbol or name a node \"0\")");

    // A VDD rail that is not connected to anything else is electrically
    // dangling -- but it is NOT a problem for the solve: the rail is driven
    // by its own ideal source (v(VDD) = VDD, branch current zero) and nothing
    // else touches it, so every analysis stays well-conditioned and unaffected.
    // (An earlier version dropped the node from the system here, which left
    // the source's KVL row as 0 = VDD -- a singular matrix for exactly the
    // circuits that were supposed to keep working.)

    // --- unknown ordering: node voltages, then branch currents ----------
    for (const auto& nd : nodes) {
        if (nd == "0") continue;
        sys.node_idx[nd] = sys.n;
        sys.var_names.push_back("v(" + nd + ")");
        ++sys.n;
    }
    for (const auto& c : circ.comps) {
        if (has_branch_current(c.kind)) {
            std::string base = (c.kind == Kind::L) ? "L:" : "";
            for (const auto& sfx : branch_suffixes(c.kind)) {
                std::string key = branch_key(c.ref, sfx);
                sys.branch_idx[key] = sys.n;
                sys.var_names.push_back("i(" + base + key + ")");
                ++sys.n;
            }
        }
        // Large-signal DC: each MOSFET gets one extra unknown that is fixed by
        // KCL, plus the gate row that ties Vgs to it. The choice of unknown is
        // what makes the report read like a hand analysis:
        //   Mode 2 (square law): the drain current Id, so a mirror leg reports
        //     I(M1) = I1 and Vov is solved afterwards from the square law.
        //   Mode 1 (gm/Id): the saturation voltage Vds = 2*Id/gm, so a device
        //     reports Vds directly and its current is Vds*gm/2 (or, when the
        //     device is driven by *current*, Vds = 2*Id/gm with Id the KCL
        //     value). The gate row is (v(G)-v(S)) - Vds = sgn*Vth, and the
        //     branch current entering D is Vds*gm/2.
        if (dc_mode && (c.kind == Kind::NMOS || c.kind == Kind::PMOS) &&
            !dc_supply->current_sources) {
            if (dc_supply->square_law) {
                sys.branch_idx["Id:" + c.ref] = sys.n;
                sys.var_names.push_back("Id(" + c.ref + ")");
            } else {
                sys.branch_idx["Vdsat:" + c.ref] = sys.n;
                sys.var_names.push_back("Vdsat(" + c.ref + ")");
            }
            ++sys.n;
        }
    }
    if (sys.n == 0) throw std::runtime_error("circuit has no unknowns");

    sys.Y = matrix(sys.n, sys.n);
    sys.b = matrix(sys.n, 1);

    auto idx = [&](const std::string& raw) -> int {
        std::string key = (raw == "GND") ? "0" : (raw == "VDD") ? "VDD" : raw;
        if (key == "0") return -1;
        auto it = sys.node_idx.find(key);
        return it == sys.node_idx.end() ? -1 : it->second;
    };

    // ---- structural parallel-conductance combination (low-entropy) --------
    // Every passive *conductance* between the same pair of nodes is deferred
    // and combined into one held parallel atom before solving, so the MNA
    // result is already in terms of (R1||ro) and never has to recover it from
    // an expanded polynomial afterwards. A conductance 1/R is recognised by
    // the `R` symbol's class, so this covers both standalone resistors and a
    // device's output resistance (ro) / rpi / rd alike.
    // (An earlier revision built an AC-ground canonicalisation set here --
    // rails held at ground by an ideal source folded into node "0" so a
    // resistor to VDD could combine with an output resistance to ground.
    // The set was never consulted: the combining below keys on the raw node
    // ranks. The dead computation is gone; results were always correct.)
    auto node_rank = [&](int i) -> long long {
        // rank an idx: ground (-1) is 0; nodes are 1..n
        return i < 0 ? 0 : (long long)i + 1;
    };
    struct Deferred {
        ex sum;                 // accumulated admittance (held, not expanded)
        std::vector<ex> res_syms; // resistor symbols, if every term is 1/R
        bool all_res = true;    // every contribution so far is a pure 1/R
    };
    std::map<std::pair<long long, long long>, Deferred> def;
    // Try to read `y` as 1/R for an Ohm-class *resistance expression*: a bare
    // Ohm symbol, or a held series sum of Ohm symbols, `1/(R2+R3)`, produced by
    // the structural series fold. On success set `rsym` to that resistance.
    auto ohm_resistance = [&](ex base) -> bool {
        auto is_ohm_sym = [&](const ex& e) {
            if (!GiNaC::is_a<GiNaC::symbol>(e)) return false;
            for (const auto& kv : sys.params.syms)
                if (e.is_equal(kv.second)) {
                    auto c = sys.params.cls.find(kv.first);
                    return c != sys.params.cls.end() &&
                           c->second == UnitClass::Ohm;
                }
            return false;
        };
        if (is_ohm_sym(base)) return true;
        if (is_series(base)) {
            for (const ex& a : series_args(base))
                if (!is_ohm_sym(a)) return false;
            return true;
        }
        return false;
    };
    auto as_conductance_of = [&](const ex& y, ex& rsym) -> bool {
        ex base = y;
        if (GiNaC::is_a<GiNaC::power>(base)) {
            const ex& e = base.op(1);
            if (!(GiNaC::is_a<GiNaC::numeric>(e) &&
                  GiNaC::ex_to<GiNaC::numeric>(e).is_equal(
                      GiNaC::numeric(-1))))
                return false;
            base = base.op(0);
        }
        if (!ohm_resistance(base)) return false;
        rsym = base;
        return true;
    };
    auto defer_adm = [&](int a, int b2, const ex& y) {
        long long ra = node_rank(a), rb = node_rank(b2);
        if (ra == rb) return;              // shunt to the same node: ignore
        auto key = ra < rb ? std::make_pair(ra, rb)
                           : std::make_pair(rb, ra);
        auto& d = def[key];
        d.sum += y;
        ex rsym;
        if (d.all_res && as_conductance_of(y, rsym))
            d.res_syms.push_back(rsym);
        else
            d.all_res = false;
        (void)rsym;
    };

    // --- generic stamps --------------------------------------------------
    // A *pure* admittance (1/R: no explicit s) is deferred so that every
    // resistance between the same node pair is combined into one low-entropy
    // atom; anything with s (a capacitance) is stamped directly.
    auto adm_has_s = [&](const ex& y) { return y.has(s); };
    auto stamp_adm = [&](int a, int bb, const ex& y) {
        if (!adm_has_s(y)) { defer_adm(a, bb, y); return; }
        if (a >= 0) {
            sys.Y(a, a) += y;
            if (bb >= 0) sys.Y(a, bb) -= y;
        }
        if (bb >= 0) {
            sys.Y(bb, bb) += y;
            if (a >= 0) sys.Y(bb, a) -= y;
        }
    };
    auto stamp_cap = [&](int a, int bb, const ex& cap) { stamp_adm(a, bb, s * cap); };
    // current g*(v(cp)-v(cn)) flows internally from op into on
    auto stamp_vccs = [&](int op, int on, int cp, int cn, const ex& g) {
        if (op >= 0) {
            if (cp >= 0) sys.Y(op, cp) += g;
            if (cn >= 0) sys.Y(op, cn) -= g;
        }
        if (on >= 0) {
            if (cp >= 0) sys.Y(on, cp) -= g;
            if (cn >= 0) sys.Y(on, cn) += g;
        }
    };
    // branch k with current i flowing from node a into the branch and out at
    // node bb: stamp the KCL column and the KVL row (op is the branch output).
    auto stamp_branch = [&](int a, int bb, int k) {
        if (a >= 0) sys.Y(a, k) += 1;
        if (bb >= 0) sys.Y(bb, k) -= 1;
        if (a >= 0) sys.Y(k, a) += 1;
        if (bb >= 0) sys.Y(k, bb) -= 1;
    };

    // --- component stamps ------------------------------------------------
    for (const auto& c : circ.comps) {
        const auto& nd = c.nodes;
        switch (c.kind) {
        case Kind::R: {
            const HeldPassive* hp = held_of(c);
            ex r;
            if (hp) {
                // A synthetic fold: stamp its held resistance/admittance.
                sys.params.set(c.ref, hp->est, hp->cls);
                r = hp->value;
            } else {
                r = value_symbol_scaled(sys.params, circ, c);
            }
            int a = idx(nd[0]), bb = idx(nd[1]);
            if (c.param_enabled("Lser")) {
                // Series lead inductance: one branch of admittance
                // 1/(R + s*L) (no internal node needed).
                ex l = reg_param(sys.params, c, "Lser");
                stamp_adm(a, bb, (ex(1) / (r + s * l)).normal());
            } else {
                stamp_adm(a, bb, ex(1) / r);
            }
            if (c.param_enabled("Cpar"))
                stamp_cap(a, bb, reg_param(sys.params, c, "Cpar"));
            break;
        }
        case Kind::C: {
            const HeldPassive* hp = held_of(c);
            ex cap;
            if (hp) {
                // A synthetic series-capacitor fold: held capacitance value.
                sys.params.set(c.ref, hp->est, hp->cls);
                cap = hp->value;
            } else {
                cap = value_symbol_scaled(sys.params, circ, c);
            }
            int a = idx(nd[0]), bb = idx(nd[1]);
            const bool rser = c.param_enabled("Rser");
            const bool lser = c.param_enabled("Lser");
            const bool rpar = c.param_enabled("Rpar");
            if (dc_mode) {
                // At DC a capacitor is an open circuit; only a leakage
                // resistance conducts.
                if (rpar) stamp_adm(a, bb, ex(1) / reg_param(sys.params, c, "Rpar"));
                break;
            }
            if (rser || lser) {
                // Series ESR + ESL with the capacitor: a single branch of
                // admittance 1/(Rser + s*Lser + 1/(s*C)).
                ex z = ex(1) / (s * cap);
                if (rser) z += reg_param(sys.params, c, "Rser");
                if (lser) z += s * reg_param(sys.params, c, "Lser");
                stamp_adm(a, bb, (ex(1) / z).normal());
            } else {
                stamp_cap(a, bb, cap);
            }
            if (rpar) stamp_adm(a, bb, ex(1) / reg_param(sys.params, c, "Rpar"));
            break;
        }
        case Kind::L: {
            const HeldPassive* hp = held_of(c);
            ex l;
            if (hp) {
                sys.params.set(c.ref, hp->est, hp->cls);
                l = hp->value;
            } else {
                l = value_symbol_scaled(sys.params, circ, c);
            }
            int a = idx(nd[0]), bb = idx(nd[1]);
            int k = sys.branch_idx.at(c.ref);
            if (a >= 0) {
                sys.Y(a, k) += 1;
                sys.Y(k, a) += 1;
            }
            if (bb >= 0) {
                sys.Y(bb, k) -= 1;
                sys.Y(k, bb) -= 1;
            }
            // Self terms: v(a)-v(b) = (s*L + Rser)*i. At DC an ideal inductor
            // is a short (s*L -> 0); with a winding resistance it is that
            // resistance.
            if (c.param_enabled("Rser"))
                sys.Y(k, k) -= reg_param(sys.params, c, "Rser");
            if (!dc_mode) sys.Y(k, k) -= s * l;
            if (c.param_enabled("Cpar"))
                stamp_cap(a, bb, reg_param(sys.params, c, "Cpar"));
            if (c.param_enabled("Rpar"))
                stamp_adm(a, bb, ex(1) / reg_param(sys.params, c, "Rpar"));
            break;
        }
        case Kind::V: {
            int a = idx(nd[0]), bb = idx(nd[1]);
            int k = sys.branch_idx.at(c.ref);
            if (a >= 0) {
                sys.Y(a, k) += 1;
                sys.Y(k, a) += 1;
            }
            if (bb >= 0) {
                sys.Y(bb, k) -= 1;
                sys.Y(k, bb) -= 1;
            }
            // DC bias solve: the branch voltage is the source's DC symbol
            // (V1, VDD, ...). Otherwise: the selected input is driven per-unit
            // (transfer function) and every other source is zeroed (AC).
            sys.b(k, 0) = dc_mode ? dc_source_symbol(c, c.dc_text)
                                  : ((c.ref == input_ref) ? ex(1) : ex(0));
            break;
        }
        case Kind::I: {
            ex drive = dc_mode ? dc_source_symbol(c, c.dc_text)
                               : ((c.ref == input_ref) ? ex(1) : ex(0));
            int a = idx(nd[0]), bb = idx(nd[1]);
            // SPICE independent-current-source convention: positive current
            // flows from n+ (pin 0, drawn at the top) through the source to n-
            // (pin 1, the tail). Node a therefore *loses* `drive` and node bb
            // *gains* it.
            if (a >= 0) sys.b(a, 0) -= drive;
            if (bb >= 0) sys.b(bb, 0) += drive;
            break;
        }
        case Kind::E: {
            // voltage-controlled voltage source: v(op)-v(on) = gain*(v(cp)-v(cn))
            ex gain = vcvS_gain(sys.params, c);
            int op = idx(nd[0]), on = idx(nd[1]), cp = idx(nd[2]), cn = idx(nd[3]);
            int k = sys.branch_idx.at(c.ref);
            if (op >= 0) {
                sys.Y(op, k) += 1;
                sys.Y(k, op) += 1;
            }
            if (on >= 0) {
                sys.Y(on, k) -= 1;
                sys.Y(k, on) -= 1;
            }
            if (cp >= 0) sys.Y(k, cp) -= gain;
            if (cn >= 0) sys.Y(k, cn) += gain;
            break;
        }
        case Kind::G: {
            ex g = amp_gm(sys.params, c);
            stamp_vccs(idx(nd[0]), idx(nd[1]), idx(nd[2]), idx(nd[3]), g);
            break;
        }
        case Kind::NMOS:
        case Kind::PMOS: {
            int D = idx(nd[0]), G = idx(nd[1]), S = idx(nd[2]);
            if (dc_mode && dc_supply->current_sources) {
                // Top-down presentation: the device is an ideal current source
                // I(M<ref>) flowing D -> S. The current is a symbol (its value is
                // reported separately), so the node voltages come out as linear,
                // factored combinations of the device currents.
                ex id = sys.params.get("I(" + c.ref + ")");
                if (D >= 0) sys.b(D, 0) -= id;
                if (S >= 0) sys.b(S, 0) += id;
                if (dc_supply->current_sources_ro) {
                    // Norton fallback: give every device an output conductance
                    // 1/ro so a node fed only by device currents is solvable.
                    ex ro = reg_param(sys.params, c, "ro");
                    stamp_adm(D, S, ex(1) / ro);
                }
                break;
            }
            // register every model parameter (enabled or not) so the symbol
            // table always exposes the full model; only enabled ones stamp MNA
            ex gm = reg_param(sys.params, c, "gm");
            ex ro = reg_param(sys.params, c, "ro");
            ex cgs = reg_param(sys.params, c, "Cgs");
            ex cgd = reg_param(sys.params, c, "Cgd");
            ex cds = reg_param(sys.params, c, "Cds");
            // Per-polarity threshold: an NMOS enters +Vthn, a PMOS -Vthp (its
            // threshold is a positive magnitude). Vthn/Vthp are process values
            // shared by every device, so they are NOT per-device parameters.
            ex vth = sys.params.get((c.kind == Kind::NMOS) ? "Vthn" : "Vthp");
            if (dc_mode && dc_supply->square_law) {
                // Mode 2: symbolic square law. The device's overdrive is a
                // *symbolic design variable* Vov_<ref> (not solved), so the
                // saturation drain current
                //     Id = 1/2 * uCox * (W/L) * Vov^2
                // is a known symbolic current source D->S, with W_<ref>/L_<ref>
                // kept symbolic. The gate bias is whatever the circuit drives;
                // saturation is assumed (the caller reports consistency).
                const int sgn = (c.kind == Kind::NMOS) ? +1 : -1;
                // Geometry is symbolic and mirror-aware. A copied device's width
                // is the unit width times the copy count (W_M4 = 4*W_M1); its
                // length is the unit length (M4 is M1 in parallel). Expressed
                // via the unit so the redundant geometry symbols never appear.
                const Component* unit =
                    c.mirror_ref.empty() ? &c : circ.find(c.mirror_ref);
                int mn = c.mirror_num(), md = c.mirror_dn();
                std::string wbase = unit ? unit->ref : c.ref;
                ex w_unit = sys.params.get("W_" + wbase);
                sys.params.set("W_" + wbase,
                               unit ? unit->param_estimate("W")
                                    : c.param_estimate("W"),
                               UnitClass::Plain);
                ex l_unit = sys.params.get("L_" + wbase);
                sys.params.set("L_" + wbase,
                               unit ? unit->param_estimate("L")
                                    : c.param_estimate("L"),
                               UnitClass::Plain);
                ex wsym = c.mirror_ref.empty() ? w_unit : ex(mn) * w_unit / ex(md);
                ex lsym = l_unit;
                std::string ucox_name = (c.kind == Kind::NMOS) ? "unCox" : "upCox";
                sys.params.set(ucox_name,
                               (c.kind == Kind::NMOS) ? dc_supply->uncox
                                                      : dc_supply->upcox,
                               UnitClass::Plain);
                // Register gm as the square-law transconductance symbol. The
                // MNA stamps the *same* linear gate row as Mode 1
                //     (v(G) - v(S)) - 2*Id/gm = sgn*Vth,
                // so KCL fixes Id directly and a mirror leg reports I(M1) = I1.
                // After the solve the caller substitutes gm = sqrt(2*uCox*(W/L)*Id)
                // (so Vov = 2*Id/gm = sqrt(2*Id*L/(uCox*W))) and the copy count
                // cancels through W = mult*W_unit.
                ex gms = reg_param(sys.params, c, "gm");
                int k = sys.branch_idx.at("Id:" + c.ref);
                if (D >= 0) sys.Y(D, k) += 1;
                if (S >= 0) sys.Y(S, k) -= 1;
                if (G >= 0) sys.Y(k, G) += 1;
                if (S >= 0) sys.Y(k, S) -= 1;
                sys.Y(k, k) -= 2 / gms;
                sys.b(k, 0) = sgn * vth;
                (void)wsym; (void)lsym;
                // No ro in the large-signal solve: ro is a *small-signal* output
                // conductance, so the DC operating currents are the pure KCL
                // values (a mirror leg is exactly the reference current).
                // (Channel-length modulation is not stamped here: in the square
                // law, gds = lambda*Id depends on the unknown current, so it is
                // not storable in the linear MNA. See the mode-1 branch.)
            } else if (dc_mode) {
                // Mode 1: the unknown is the overdrive/saturation voltage
                // X = 2*Id/gm -- Vdsat for an NMOS, Vov for a PMOS (signed).
                // The drain branch carries Id = X*gm/2 (into D, out of S; the
                // sign follows from X), and the gate row is the same for both
                // polarities:
                //     (v(G) - v(S)) - X = sgn*|Vth|
                // with sgn = +1 (NMOS) / -1 (PMOS). For a current-driven device
                // KCL fixes X; for a gate-driven one the gate row fixes it, so
                // the report reads Vdsat directly and Id = gm*Vdsat/2.
                const int sgn = (c.kind == Kind::NMOS) ? +1 : -1;
                int k = sys.branch_idx.at("Vdsat:" + c.ref);
                ex id_k = gm / 2; // per-unit-X drain current coefficient
                if (D >= 0) sys.Y(D, k) += id_k;
                if (S >= 0) sys.Y(S, k) -= id_k;
                if (G >= 0) sys.Y(k, G) += 1;
                if (S >= 0) sys.Y(k, S) -= 1;
                sys.Y(k, k) -= 1;
                sys.b(k, 0) = sgn * vth;
                // Channel-length modulation: gds = 1/ro as a D-S conductance.
                if (dc_supply->include_clm) {
                    sys.params.set("lambda", dc_supply->lambda,
                                   UnitClass::Plain);
                    stamp_adm(D, S, ex(1) / ro);
                }
                // No ro otherwise: the idealized gm/Id model
                // reports the pure KCL currents, and a node fed only through
                // ideal current-source drains is genuinely floating for this
                // linearised model.
            } else {
                // no body terminal: the body is tied to the source
                stamp_vccs(D, S, G, S, gm);
                if (c.param_enabled("ro")) stamp_adm(D, S, ex(1) / ro);
                // Device parasitic capacitances are open at DC (they are
                // stamped only in the small-signal/AC model).
                if (!dc_mode) {
                    if (c.param_enabled("Cgs")) stamp_cap(G, S, cgs);
                    if (c.param_enabled("Cgd")) stamp_cap(G, D, cgd);
                    if (c.param_enabled("Cds")) stamp_cap(D, S, cds);
                }
            }
            break;
        }
        case Kind::NPN:
        case Kind::PNP: {
            int C = idx(nd[0]), B = idx(nd[1]), E = idx(nd[2]);
            // Hybrid-pi: gm (C<-E), rpi (B-E), ro (C-E), Cpi (B-E), Cmu (B-C).
            ex gm = reg_param(sys.params, c, "gm");
            ex rpi = reg_param(sys.params, c, "rpi");
            ex ro = reg_param(sys.params, c, "ro");
            ex cpi = reg_param(sys.params, c, "Cpi");
            ex cmu = reg_param(sys.params, c, "Cmu");
            stamp_vccs(C, E, B, E, gm);
            if (c.param_enabled("rpi")) stamp_adm(B, E, ex(1) / rpi);
            if (c.param_enabled("ro")) stamp_adm(C, E, ex(1) / ro);
            // BJT junction capacitances are open at DC.
            if (!dc_mode) {
                if (c.param_enabled("Cpi")) stamp_cap(B, E, cpi);
                if (c.param_enabled("Cmu")) stamp_cap(B, C, cmu);
            }
            break;
        }
        case Kind::GND:
            break;
        case Kind::VDD: {
            // VDD is an ideal DC voltage source from the supply rail to
            // ground: the symbol's single pin is the + terminal, the implicit
            // - terminal is node 0. Like Kind::V, this stamps as an
            // independent voltage source with no series impedance.
            int a = idx(nd[0]);
            int bb = idx("0");          // - terminal: always ground
            int k = sys.branch_idx.at(c.ref);
            if (a >= 0) {
                sys.Y(a, k) += 1;
                sys.Y(k, a) += 1;
            }
            if (bb >= 0) {
                sys.Y(bb, k) -= 1;
                sys.Y(k, bb) -= 1;
            }
            // Register the supply value as a parameter so reports can name it.
            // In the large-signal DC solve the rail is driven at the analysis
            // supply voltage (a DC setting, not a per-symbol value); otherwise
            // it is a per-unit AC excitation only when it is the selected
            // input, and zero otherwise.
            if (dc_mode) {
                // A single anonymous rail: name the symbol "VDD" so the
                // operating point reads as a design equation whatever the
                // individual symbol's reference is.
                sys.params.set("VDD", dc_supply->vdd, UnitClass::Volt);
                sys.b(k, 0) = sys.params.get("VDD");
            } else {
                sys.params.set(c.ref, c.estimate(), UnitClass::Volt);
                sys.b(k, 0) = (c.ref == input_ref) ? ex(1) : ex(0);
            }
            break;
        }
        case Kind::D: {
            // small-signal diode as an AC resistance rd (A-K), optional Cd.
            // gm is the differential conductance 1/rd, so the two are the same
            // parameter; expose only rd.
            int A = idx(nd[0]), Kk = idx(nd[1]);
            ex rd = reg_param(sys.params, c, "rd");
            ex cd = reg_param(sys.params, c, "Cd");
            if (c.param_enabled("rd")) stamp_adm(A, Kk, ex(1) / rd);
            if (!dc_mode && c.param_enabled("Cd")) stamp_cap(A, Kk, cd);
            break;
        }
        case Kind::CCCS: {
            // current-controlled current source: sensing branch k at the
            // shorted input port, output current = gain * i_ctrl
            ex gain = gain_ex(c);
            int cp = idx(nd[0]), cn = idx(nd[1]);
            int op = idx(nd[2]), on = idx(nd[3]);
            int k = sys.branch_idx.at(c.ref);
            // input port is a short: v(ctrl+) - v(ctrl-) = 0
            if (cp >= 0) sys.Y(k, cp) += 1;
            if (cn >= 0) sys.Y(k, cn) -= 1;
            // i_ctrl flows in at ctrl+, out at ctrl-
            if (cp >= 0) sys.Y(cp, k) += 1;
            if (cn >= 0) sys.Y(cn, k) -= 1;
            // output current gain * i_ctrl flows in at out+, out at out-
            if (op >= 0) sys.Y(op, k) += gain;
            if (on >= 0) sys.Y(on, k) -= gain;
            break;
        }
        case Kind::CCVS: {
            // current-controlled voltage source: v(out+) - v(out-) = gain*i_ctrl.
            // Two branches: the input port is a SHORT carrying the control
            // current (branch "s"), and the output is a floating dependent
            // source driven by it (branch "o"). One shared branch cannot
            // carry both currents -- the old stamp mixed the input short and
            // the output constraint into a single row, which neither shorted
            // the input nor put the gain on the output voltage.
            ex gain = gain_ex(c);
            int cp = idx(nd[0]), cn = idx(nd[1]);
            int op = idx(nd[2]), on = idx(nd[3]);
            int ks = sys.branch_idx.at(branch_key(c.ref, "s"));
            int ko = sys.branch_idx.at(branch_key(c.ref, "o"));
            // input port: v(cp) - v(cn) = 0, carrying i_ctrl (s) cp -> cn.
            stamp_branch(cp, cn, ks);
            // output: floating dependent source, i_o flows op -> on.
            stamp_branch(op, on, ko);
            // row ko: v(op) - v(on) - gain*i_s = 0.
            if (ks >= 0) sys.Y(ko, ks) -= gain;
            break;
        }
        case Kind::IS:
        case Kind::SBLK: {
            if (!c.poly_coeffs.empty()) {
                // Polynomial signal block: v(out) = H(s) * v(in), referenced
                // to ground like the rest of the schematic. H is the
                // polynomial for an s block, or its reciprocal for a 1/s
                // block. Chaining blocks output -> input multiplies them.
                int a = idx(nd[0]), o = idx(nd[1]);
                int br = sys.branch_idx.at(c.ref);
                ex h = poly_transfer_ex(c, c.kind == Kind::IS, s);
                if (o >= 0) {
                    sys.Y(o, br) += 1;
                    sys.Y(br, o) += 1;
                }
                if (a >= 0) sys.Y(br, a) -= h;
                break;
            }
            // Legacy series element (old files / internal macro models): the
            // value K scales the ideal s / 1/s impedance.
            if (c.kind == Kind::IS) {
                int a = idx(nd[0]), bb = idx(nd[1]);
                int br = sys.branch_idx.at(c.ref);
                stamp_branch(a, bb, br);
                sys.Y(br, br) -= gain_ex(c) * s;
            } else {
                int a = idx(nd[0]), bb = idx(nd[1]);
                int br = sys.branch_idx.at(c.ref);
                if (a >= 0) sys.Y(a, br) += 1;
                if (bb >= 0) sys.Y(bb, br) -= 1;
                sys.Y(br, br) += 1;
                ex k = gain_ex(c);
                if (a >= 0) sys.Y(br, a) -= k * s;
                if (bb >= 0) sys.Y(br, bb) += k * s;
            }
            break;
        }
        case Kind::BSUM: {
            // v(Y) = v(A) + v(B), or v(A) - v(B) when the subtract checkbox
            // is on. The output is a voltage source to the implicit ground.
            int a = idx(nd[0]), b = idx(nd[1]), o = idx(nd[2]);
            int br = sys.branch_idx.at(c.ref);
            if (o >= 0) {
                sys.Y(o, br) += 1;
                sys.Y(br, o) += 1;
            }
            if (a >= 0) sys.Y(br, a) -= 1;
            if (b >= 0) sys.Y(br, b) += c.sum_subtract_b ? 1 : -1;
            break;
        }
        case Kind::BMUL: {
            // A true voltage product is nonlinear. Stamp a source with the
            // symbolic auxiliary P_<ref>; Solver::solve substitutes the product
            // of the two input node voltages once the linear network around it
            // has been solved. This is exact for acyclic block diagrams (the
            // expected use: s/1-s blocks feeding a multiplier).
            int o = idx(nd[2]);
            int br = sys.branch_idx.at(c.ref);
            ex p = sys.params.get("P_" + c.ref);
            if (o >= 0) {
                sys.Y(o, br) += 1;
                sys.Y(br, o) += 1;
            }
            sys.b(br, 0) = p;
            break;
        }
        case Kind::AMP: {
            // single-ended voltage-gain block: v(out) = A*v(in), A symbolic and
            // signed (so the value can be +100 or -100). The GBW pole adds
            // (s*A/GBW)*v(out), giving A(s) = A/(1 + s*A/GBW).
            ex gain = amp_gain(sys.params, c);
            ex gbw = amp_gbw(sys.params, c);
            int a = idx(nd[0]), o = idx(nd[1]);
            int k = sys.branch_idx.at(c.ref);
            stamp_branch(o, -1, k);
            if (a >= 0) sys.Y(k, a) -= gain;
            ex rout;
            if (c.param_enabled("Rout"))
                rout = reg_param(sys.params, c, "Rout");
            add_gbw_pole(sys, c, gain, gbw, k, o, s, rout);
            // The block's own parasitics (off by default): the input
            // impedance and capacitance to ground, and the output impedance
            // in series with the output branch (v(out) = A*v(in) + Rout*i).
            if (c.param_enabled("Rin") && a >= 0)
                stamp_adm(a, -1, ex(1) / reg_param(sys.params, c, "Rin"));
            if (!dc_mode && c.param_enabled("Cin") && a >= 0)
                stamp_cap(a, -1, reg_param(sys.params, c, "Cin"));
            if (!rout.is_zero()) sys.Y(k, k) -= rout;
            if (!dc_mode && c.param_enabled("Cout") && o >= 0)
                stamp_cap(o, -1, reg_param(sys.params, c, "Cout"));
            break;
        }
        case Kind::OPAMP: {
            // finite-gain op-amp: v(out) = A*(v(in+) - v(in-)); A symbolic.
            ex gain = amp_gain(sys.params, c);
            ex gbw = amp_gbw(sys.params, c);
            int ip = idx(nd[0]), im = idx(nd[1]), o = idx(nd[2]);
            int k = sys.branch_idx.at(c.ref);
            stamp_branch(o, -1, k);
            if (im >= 0) sys.Y(k, im) += gain;
            if (ip >= 0) sys.Y(k, ip) -= gain;
            ex rout;
            if (c.param_enabled("Rout"))
                rout = reg_param(sys.params, c, "Rout");
            add_gbw_pole(sys, c, gain, gbw, k, o, s, rout);
            // The amplifier's own parasitics (off by default): the
            // differential input impedance and capacitance, and the output
            // impedance in series with the output.
            if (c.param_enabled("Rin") && ip >= 0 && im >= 0)
                stamp_adm(ip, im, ex(1) / reg_param(sys.params, c, "Rin"));
            if (!dc_mode && c.param_enabled("Cin") && ip >= 0 && im >= 0)
                stamp_cap(ip, im, reg_param(sys.params, c, "Cin"));
            if (!rout.is_zero()) sys.Y(k, k) -= rout;
            if (!dc_mode && c.param_enabled("Cout") && o >= 0)
                stamp_cap(o, -1, reg_param(sys.params, c, "Cout"));
            break;
        }
        case Kind::NULLOR: {
            // Ideal nullor as a two-port: a nullator across the INPUT port
            // (zero voltage, zero current) and a norator across the OUTPUT port
            // (its current is whatever the circuit demands). One extra unknown,
            // the norator current k (into out+, out of out-), and one
            // constraint row v(in+) - v(in-) = 0.
            int ip = idx(nd[0]), im = idx(nd[1]);
            int op = idx(nd[2]), on = idx(nd[3]);
            int k = sys.branch_idx.at(c.ref);
            if (op >= 0) sys.Y(op, k) += 1;
            if (on >= 0) sys.Y(on, k) -= 1;
            if (ip >= 0) sys.Y(k, ip) += 1;
            if (im >= 0) sys.Y(k, im) -= 1;
            break;
        }
        case Kind::OTA: {
            // A transconductance amplifier: the output current is
            // gm*(v(in+) - v(in-)), delivered to the output node. Unlike the
            // op-amp (a Thevenin source with its output resistance in
            // series), the output resistance is a *parallel* resistance.
            ex gm = amp_gm(sys.params, c);
            ex gbw = amp_gbw(sys.params, c);
            int ip = idx(nd[0]), im = idx(nd[1]), o = idx(nd[2]);
            int k = sys.branch_idx.at(c.ref);
            // The branch current i_k leaves the output node; the row says
            // i_k + gm*(v(ip) - v(im)) = 0, so the amplifier *delivers*
            // gm*(v(ip) - v(im)) into the load.
            if (o >= 0) sys.Y(o, k) += 1;
            sys.Y(k, k) += 1;
            if (ip >= 0) sys.Y(k, ip) += gm;
            if (im >= 0) sys.Y(k, im) -= gm;
            // The dominant pole sits in the transconductance itself:
            // i_k*(1 + s*gm/GBW) = -gm*(v(ip) - v(im)).
            if (c.param_enabled("GBW") && c.param_estimate("GBW") > 0.0)
                sys.Y(k, k) += s * gm / gbw;
            // The output resistance, in parallel with the output.
            if (c.param_enabled("Rout") && o >= 0)
                stamp_adm(o, -1, ex(1) / reg_param(sys.params, c, "Rout"));
            break;
        }
        case Kind::FDOTA: {
            // Fully differential transconductance: one branch current carries
            // the differential output current, while the inputs control it.
            ex gm = amp_gm(sys.params, c);
            ex gbw = amp_gbw(sys.params, c);
            int ip = idx(nd[0]), im = idx(nd[1]);
            int op = idx(nd[2]), on = idx(nd[3]);
            int k = sys.branch_idx.at(c.ref);
            if (op >= 0) sys.Y(op, k) += 1;
            if (on >= 0) sys.Y(on, k) -= 1;
            sys.Y(k, k) += 1;
            if (ip >= 0) sys.Y(k, ip) += gm;
            if (im >= 0) sys.Y(k, im) -= gm;
            if (c.param_enabled("GBW") && c.param_estimate("GBW") > 0.0)
                sys.Y(k, k) += s * gm / gbw;
            // Differential input and output loading.
            if (c.param_enabled("Rin") && ip >= 0 && im >= 0)
                stamp_adm(ip, im, ex(1) / reg_param(sys.params, c, "Rin"));
            if (!dc_mode && c.param_enabled("Cin") && ip >= 0 && im >= 0)
                stamp_cap(ip, im, reg_param(sys.params, c, "Cin"));
            if (c.param_enabled("Rout") && op >= 0 && on >= 0)
                stamp_adm(op, on, ex(1) / reg_param(sys.params, c, "Rout"));
            if (!dc_mode && c.param_enabled("Cout") && op >= 0 && on >= 0)
                stamp_cap(op, on, reg_param(sys.params, c, "Cout"));
            break;
        }
        case Kind::GM: {
            // A transconductance: the same as the amplifier, but it converts
            // the input voltage into an output current.
            ex gm = amp_gm(sys.params, c);
            ex gbw = amp_gbw(sys.params, c);
            int a = idx(nd[0]), o = idx(nd[1]);
            int k = sys.branch_idx.at(c.ref);
            if (o >= 0) sys.Y(o, k) += 1;
            sys.Y(k, k) += 1;
            if (a >= 0) sys.Y(k, a) += gm;
            if (c.param_enabled("GBW") && c.param_estimate("GBW") > 0.0)
                sys.Y(k, k) += s * gm / gbw;
            if (c.param_enabled("Rout") && o >= 0)
                stamp_adm(o, -1, ex(1) / reg_param(sys.params, c, "Rout"));
            break;
        }
        case Kind::FDOPAMP: {
            // Fully differential op-amp: v(out+) = +A/2*(v(in+)-v(in-)),
            // v(out-) = -A/2*(v(in+)-v(in-)), A symbolic. Each output is a
            // grounded dependent source at half the differential swing --
            // what the Vcm/CMFB pin of a real part does (the outputs centre
            // on ground). An earlier single floating VCVS left the output
            // common mode undefined: every such circuit was singular
            // (det = 0), which surfaced as a divide by zero in the
            // differential analysis and arbitrary single-ended answers in
            // the transfer function. Loads between the outputs still see
            // the full differential swing; each load to ground sees its own
            // half, drawn from that output's source.
            ex gain = amp_gain(sys.params, c);
            ex gbw = amp_gbw(sys.params, c);
            int ip = idx(nd[0]), im = idx(nd[1]);
            int op = idx(nd[2]), on = idx(nd[3]);
            // Each output is a grounded dependent source at +/-A/2*v(id):
            // row "op": v(op) = +gain/2*(v(ip)-v(im)); row "on" mirrors it.
            // (An earlier single floating VCVS left the output common mode
            // undefined; adding a second constraint between the same node
            // pair only moved the singularity -- the two outputs share their
            // branch-current null space. Grounded half-swing sources are what
            // the Vcm/CMFB pin does in a real part, and they make every such
            // circuit well posed.)
            int kp = sys.branch_idx.at(branch_key(c.ref, "op"));
            if (op >= 0) {
                sys.Y(op, kp) += 1;
                sys.Y(kp, op) += 1;
            }
            if (ip >= 0) sys.Y(kp, ip) -= gain / 2;
            if (im >= 0) sys.Y(kp, im) += gain / 2;
            int kn = sys.branch_idx.at(branch_key(c.ref, "on"));
            if (on >= 0) {
                sys.Y(on, kn) += 1;
                sys.Y(kn, on) += 1;
            }
            if (ip >= 0) sys.Y(kn, ip) += gain / 2;
            if (im >= 0) sys.Y(kn, im) -= gain / 2;
            // The amplifier's own parasitics (off by default): the
            // differential input impedance and capacitance, and the
            // differential output impedance and capacitance (between the two
            // outputs, which is where a fully differential amplifier's output
            // impedance lives).
            if (c.param_enabled("Rin") && ip >= 0 && im >= 0)
                stamp_adm(ip, im, ex(1) / reg_param(sys.params, c, "Rin"));
            if (!dc_mode && c.param_enabled("Cin") && ip >= 0 && im >= 0)
                stamp_cap(ip, im, reg_param(sys.params, c, "Cin"));
            if (c.param_enabled("Rout") && op >= 0 && on >= 0)
                stamp_adm(op, on, ex(1) / reg_param(sys.params, c, "Rout"));
            if (!dc_mode && c.param_enabled("Cout") && op >= 0 && on >= 0)
                stamp_cap(op, on, reg_param(sys.params, c, "Cout"));
            // GBW: each source carries the same dominant pole, so
            // (1 + s*A/GBW)*v(out+) = +A/2*vid and its mirror -- the loop
            // gain A(s)*beta comes out unchanged. `gbw` is already the
            // *angular* gain-bandwidth (rad/s) -- amp_gbw registers
            // 2*pi*GBW_Hz -- so the extra 2*pi here double-counted it and
            // folded 1/(2*pi) into the printed coefficient.
            if (c.param_enabled("GBW") && c.param_estimate("GBW") > 0.0) {
                if (op >= 0) sys.Y(kp, op) += s * gain / gbw;
                if (on >= 0) sys.Y(kn, on) += s * gain / gbw;
            }
            break;
        }
        case Kind::T: {
            ex lp = reg_param(sys.params, c, "Lp");
            ex ls = reg_param(sys.params, c, "Ls");
            ex kk = reg_param(sys.params, c, "k");
            {
                // The coupling coefficient is a plain number in [-1, +1]; a
                // hand-typed value outside the range is snapped to the nearer
                // end so it cannot produce a nonsense mutual inductance.
                double kv = c.param_estimate("k");
                if (kv > 1.0 || kv < -1.0) {
                    kv = (kv > 1.0) ? 1.0 : -1.0;
                    sys.params.set(param_symbol(c, "k"), kv, UnitClass::Plain);
                    kk = ex(kv);
                }
            }
            int pp = idx(nd[0]), pn = idx(nd[1]);
            int sp = idx(nd[2]), sn = idx(nd[3]);
            int kp = sys.branch_idx.at(branch_key(c.ref, "p"));
            int kn = sys.branch_idx.at(branch_key(c.ref, "n"));
            // KCL columns: ip flows into p+ and out of p-, is into s+ and out
            // of s- (both currents enter the dotted terminals).
            if (pp >= 0) sys.Y(pp, kp) += 1;
            if (pn >= 0) sys.Y(pn, kp) -= 1;
            if (sp >= 0) sys.Y(sp, kn) += 1;
            if (sn >= 0) sys.Y(sn, kn) -= 1;
            // KVL rows: v(p+) - v(p-) for the primary, v(s+) - v(s-) for the
            // secondary.
            if (pp >= 0) sys.Y(kp, pp) += 1;
            if (pn >= 0) sys.Y(kp, pn) -= 1;
            if (sp >= 0) sys.Y(kn, sp) += 1;
            if (sn >= 0) sys.Y(kn, sn) -= 1;
            ex m = mutual_symbol(
                sys, c, c.param_estimate("k"), c.param_estimate("Lp"),
                c.param_estimate("Ls"),
                "M_" + c.ref + " = " + param_symbol(c, "k") + "*sqrt(" +
                    param_symbol(c, "Lp") + "*" + param_symbol(c, "Ls") +
                    ")");
            // Coupled windings: v_p = s*Lp*ip + s*M*is and
            // v_s = s*M*ip + s*Ls*is. At DC an ideal winding is a short, so
            // the s terms are absent (as for an inductor).
            if (!dc_mode) {
                sys.Y(kp, kp) -= s * lp;
                sys.Y(kn, kn) -= s * ls;
                sys.Y(kp, kn) -= s * m;
                sys.Y(kn, kp) -= s * m;
            }
            // Parasitics (off by default): the winding resistances add to the
            // series (s*L) self terms; the inter-winding capacitance bridges
            // the two positive terminals.
            if (c.param_enabled("Rp"))
                sys.Y(kp, kp) -= reg_param(sys.params, c, "Rp");
            if (c.param_enabled("Rs"))
                sys.Y(kn, kn) -= reg_param(sys.params, c, "Rs");
            if (!dc_mode && c.param_enabled("Cps"))
                stamp_cap(pp, sp, reg_param(sys.params, c, "Cps"));
            break;
        }
        case Kind::K: {
            const Component* la = circ.find(c.links[0]);
            const Component* lb = circ.find(c.links[1]);
            if (la && lb && la->kind == Kind::L && lb->kind == Kind::L &&
                c.links[0] != c.links[1]) {
                // Coupling coefficient k (plain symbol) times the geometric
                // mean of the two inductances gives the mutual inductance.
                // k is a plain number between -1 and +1: a value outside
                // that range is snapped to the nearer end, so a hand-typed
                // 5 or -3 cannot produce a nonsense coupling.
                ex k_val = reg_param(sys.params, c, "K");
                {
                    double kv = c.param_estimate("K");
                    if (kv > 1.0 || kv < -1.0) {
                        kv = (kv > 1.0) ? 1.0 : -1.0;
                        sys.params.set(param_symbol(c, "K"), kv,
                                       UnitClass::Plain);
                    }
                }
                // Use each inductor's own value symbol (the L case may not have
                // run yet: component order is arbitrary).
                ex l1 = value_symbol_scaled(sys.params, circ, *la);
                ex l2 = value_symbol_scaled(sys.params, circ, *lb);
                (void)l1;
                (void)l2;
                sys.params.set(c.ref, c.estimate(), UnitClass::Plain);
                ex m = mutual_symbol(
                    sys, c, c.param_estimate("K"), la->estimate(),
                    lb->estimate(),
                    "M_" + c.ref + " = " + param_symbol(c, "K") + "*sqrt(" +
                        la->ref + "*" + lb->ref + ")");
                // Mutual EMF: the voltage of each winding also depends on the
                // current through the other one --
                //   v_a = s*La*i_a + s*M*i_b,  v_b = s*M*i_a + s*Lb*i_b
                // so the term belongs in the KVL *rows*, on the other winding's
                // current column. At DC inductors are shorts and the coupling
                // is irrelevant.
                int ka = sys.branch_idx.at(la->ref);
                int kb = sys.branch_idx.at(lb->ref);
                if (!dc_mode) {
                    sys.Y(ka, kb) -= s * m;
                    sys.Y(kb, ka) -= s * m;
                }
            }
            break;
        }
        default:
            // Drawing-only annotations (and any future non-electrical kind)
            // have no MNA stamp.
            break;
        }
    }

    // Flush the deferred passive admittances. A group whose every contribution
    // is a pure 1/R becomes a single held parallel atom: with one resistor it
    // is just 1/R; with several it is 1/(R_i||R_j||...). Otherwise (a mix with
    // non-resistor admittances) fall back to stamping the accumulated sum.
    for (const auto& kv : def) {
        long long ra = kv.first.first, rb = kv.first.second;
        int a = ra == 0 ? -1 : int(ra - 1);
        int b2 = rb == 0 ? -1 : int(rb - 1);
        const Deferred& d = kv.second;
        ex y;
        if (d.all_res && d.res_syms.size() >= 2) {
            ex rpar = d.res_syms[0];
            for (size_t i = 1; i < d.res_syms.size(); ++i)
                rpar = par_ex(rpar, d.res_syms[i]);
            y = ex(1) / rpar;
        } else {
            y = d.sum;
        }
        if (a >= 0) {
            sys.Y(a, a) += y;
            if (b2 >= 0) sys.Y(a, b2) -= y;
        }
        if (b2 >= 0) {
            sys.Y(b2, b2) += y;
            if (a >= 0) sys.Y(b2, a) -= y;
        }
    }
    return sys;
}

std::vector<TimeConstant> open_circuit_time_constants(
    const Circuit& cin, ParamTable& params,
    const std::set<std::string>& used_nodes) {
    Circuit c = cin;
    resolve_mirrors(c);
    std::vector<TimeConstant> out;

    // The structural series fold must be IDENTICAL here to the one the main
    // solve performs, or the time constant will not symbolically divide the
    // denominator. The main fold only collapses a node that is degree-2 in the
    // full circuit; OCTC *removes* elements (every capacitor), which can drop a
    // higher-degree node to degree 2 and create a fold that the full circuit
    // never had. Protect every node whose full-circuit degree is not exactly 2
    // (plus the caller's used nodes), so a fold only happens at a node that is
    // degree-2 in both views.
    std::map<std::string, int> full_degree;
    for (const auto& cc : c.comps) {
        for (const auto& n : cc.nodes) ++full_degree[n];
    }
    std::set<std::string> protect = used_nodes;
    for (const auto& kv : full_degree)
        if (kv.first != "0" && kv.first != "GND" && kv.second != 2)
            protect.insert(kv.first);

    // Map a device's parasitic capacitance to the two nodes it bridges. Kept
    // here (not duplicated) so the shared OCTC network protects every port it
    // will query.
    auto cap_node_pair = [](const Component& cc,
                            const std::string& pname)
        -> std::pair<std::string, std::string> {
        const std::string& n0 = cc.nodes.size() > 0 ? cc.nodes[0] : "0";
        const std::string& n1 = cc.nodes.size() > 1 ? cc.nodes[1] : "0";
        const std::string& n2 = cc.nodes.size() > 2 ? cc.nodes[2] : "0";
        if (pname == "Cgs" || pname == "Cpi") return {n1, n2};
        if (pname == "Cgd" || pname == "Cmu") return {n1, n0};
        if (pname == "Cds") return {n0, n2};
        if (pname == "Cd") return {n0, n1};
        if (pname == "Cps") return {n0, n2};
        return {n0, n1};
    };

    // Zero-value reactances: every capacitor is opened; every inductor is
    // shorted (except the one under test, which is removed when is_cap is
    // false). With every independent source zeroed, inject 1 A across the
    // element's terminals and read V(a)-V(b): that is the resistance it sees.
    auto zeroed_circuit = [&](const std::string& test_inductor) {
        Circuit ct;
        for (const auto& cc : c.comps) {
            if (cc.kind == Kind::C) continue; // all caps open
            if (cc.kind == Kind::L) {
                if (!test_inductor.empty() && cc.ref == test_inductor)
                    continue; // remove the test L
                Component sh = cc; // short the rest
                sh.kind = Kind::V;
                sh.value_text = "0";
                sh.ref = "__SHORT_" + cc.ref;
                ct.comps.push_back(sh);
                continue;
            }
            Component m = cc;
            if (is_independent_source(cc.kind)) m.value_text = "0";
            for (const auto& pd : param_defs(cc.kind))
                if (param_unit_class(cc.kind, pd.name) == UnitClass::Farad)
                    m.param_on[pd.name] = false;
            ct.comps.push_back(m);
        }
        return ct;
    };

    auto port_R_from = [&](const MnaSystem& sys, const ex& det,
                           const std::string& na,
                           const std::string& nb) -> ex {
        if (det.is_zero()) return ex(0);
        auto node_of = [&](const std::string& raw) -> int {
            std::string key = (raw == "GND") ? "0" : raw;
            if (key == "0") return -1;
            auto it = sys.node_idx.find(key);
            return it == sys.node_idx.end() ? -2 : it->second;
        };
        int ia = node_of(na), ib = node_of(nb);
        if (ia == -2 || ib == -2) return ex(0);
        matrix rhs(sys.n, 1);
        // 1 A into `na`, out of `nb`: the port resistance is (Va - Vb) per
        // ampere. (This test-current injection is deliberately NOT the
        // SPICE current-source stamp -- that one drives the circuit, this
        // one measures it.)
        if (ia >= 0) rhs(ia, 0) += 1;
        if (ib >= 0) rhs(ib, 0) -= 1;
        ex va = ia >= 0 ? (mna_column(sys, rhs, ia) / det).normal() : ex(0);
        ex vb = ib >= 0 ? (mna_column(sys, rhs, ib) / det).normal() : ex(0);
        return (va - vb).normal();
    };

    // Every capacitor (explicit or a device parasitic) sees the same network
    // with all reactances at zero. Build and factor it once instead of paying
    // for a fresh determinant at every port.
    std::set<std::string> cap_protect = protect;
    for (const auto& cc : c.comps) {
        if (cc.kind == Kind::C && cc.nodes.size() >= 2) {
            cap_protect.insert(cc.nodes[0]);
            cap_protect.insert(cc.nodes[1]);
        }
        for (const auto& pd : param_defs(cc.kind)) {
            if (param_unit_class(cc.kind, pd.name) != UnitClass::Farad)
                continue;
            if (!cc.param_enabled(pd.name)) continue;
            auto pr = cap_node_pair(cc, pd.name);
            if (pr.first != pr.second) {
                cap_protect.insert(pr.first);
                cap_protect.insert(pr.second);
            }
        }
    }
    bool cap_ok = true;
    MnaSystem cap_sys;
    ex cap_det;
    try {
        cap_sys = build_mna(zeroed_circuit(""), "", cap_protect);
        cap_det = mna_determinant(cap_sys);
    } catch (const std::exception&) {
        cap_ok = false;
    }

    auto port_R = [&](const std::string& test_sym, const std::string& na,
                      const std::string& nb, bool is_cap) -> ex {
        try {
            if (is_cap) {
                if (!cap_ok) return ex(0);
                return port_R_from(cap_sys, cap_det, na, nb);
            }
            std::set<std::string> p = protect;
            p.insert(na);
            p.insert(nb);
            MnaSystem sys = build_mna(zeroed_circuit(test_sym), "", p);
            ex det = mna_determinant(sys);
            return port_R_from(sys, det, na, nb);
        } catch (const std::exception&) {
            return ex(0);
        }
    };

    auto add_tc = [&](const std::string& label, const std::string& na,
                      const std::string& nb, bool is_cap, const ex& sym) {
        ex R = port_R(label, na, nb, is_cap);
        if (R.is_zero()) return;
        R = to_parallel(R);
        ex tau = is_cap ? (R * sym).normal() : (sym / R).normal();
        TimeConstant tc;
        tc.label = label;
        tc.tau = tau;
        ex tv = params.eval_real(tau);
        if (GiNaC::is_a<GiNaC::numeric>(tv))
            tc.tau_value =
                std::fabs(GiNaC::ex_to<GiNaC::numeric>(tv).to_double());
        out.push_back(tc);
    };

    for (const auto& cc : c.comps) {
        if (cc.kind == Kind::C || cc.kind == Kind::L) {
            add_tc(cc.ref, cc.nodes[0], cc.nodes[1], cc.kind == Kind::C,
                   params.get(cc.ref));
            continue;
        }
        // Device parasitic capacitances are reactive elements too: give each
        // enabled one its own time constant, with the port being the two nodes
        // it bridges in the small-signal model.
        const std::string& n0 = cc.nodes.size() > 0 ? cc.nodes[0] : "0";
        const std::string& n1 = cc.nodes.size() > 1 ? cc.nodes[1] : "0";
        const std::string& n2 = cc.nodes.size() > 2 ? cc.nodes[2] : "0";
        for (const auto& pd : param_defs(cc.kind)) {
            if (param_unit_class(cc.kind, pd.name) != UnitClass::Farad) continue;
            if (!cc.param_enabled(pd.name)) continue;
            std::string a, b;
            // Map the parasitic to its node pair (matches the MNA stamps).
            if (pd.name == "Cgs") { a = n1; b = n2; }        // G-S
            else if (pd.name == "Cgd") { a = n1; b = n0; }   // G-D
            else if (pd.name == "Cds") { a = n0; b = n2; }   // D-S
            else if (pd.name == "Cpi") { a = n1; b = n2; }   // B-E
            else if (pd.name == "Cmu") { a = n1; b = n0; }   // B-C
            else if (pd.name == "Cd") { a = n0; b = n1; }    // A-K
            else if (pd.name == "Cps") { a = n0; b = n2; }   // T: p+ to s+
            else { a = n0; b = n1; }
            if (a == b) continue;
            std::string ENVLP_name = param_symbol(cc, pd.name);
            // reg_param returns mult*Cgs_unit for a mirrored device, so the
            // octc sum keeps the copy's capacitance expressed via the unit.
            ex sym = reg_param(params, cc, pd.name);
            add_tc(ENVLP_name, a, b, true, sym);
        }
    }
    // Report the dominant (largest-tau) time constants first, matching the
    // hand method of starting from the dominant element. (Dominant = the
    // slowest pole = the biggest tau; an earlier comment called it the
    // "smallest" while the sort correctly put it first.)
    std::sort(out.begin(), out.end(),
              [](const TimeConstant& a, const TimeConstant& b) {
                  return a.tau_value > b.tau_value;
              });
    return out;
}

} // namespace syms
