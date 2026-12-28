#include "core/Analysis.h"
#include "core/DcNumeric.h"
#include "core/Eng.h"
#include "core/LowEntropy.h"
#include "core/MNA.h"
#include "core/Par.h"
#include "core/Print.h"
#include "core/SpiceModel.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <functional>
#include <iomanip>
#include <map>
#include <queue>
#include <set>
#include <sstream>
#include <stdexcept>

namespace syms {

using GiNaC::ex;
using GiNaC::is_a;

namespace {

// An underscore starts a subscript in LaTeX, so a name that carries one
// (a branch like I(__SHORT__)) has to be escaped before it goes into the
// typeset report -- otherwise MathJax reports "Missing open brace for
// subscript".
std::string latex_escape_underscores(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        if (c == '_') out += "\\_";
        else out += c;
    }
    return out;
}

PruneOptions opts_of(const AnalysisSpec& s) {
    PruneOptions o;
    o.f0_hz = s.f0_hz;
    o.component_threshold_ratio = s.component_threshold_ratio;
    o.pole_zero_threshold_ratio = s.pole_zero_threshold_ratio;
    o.threshold_db = s.threshold_db;
    o.pole_zero_threshold_db = s.pole_zero_threshold_db;
    o.pole_ref = (s.pole_ref == AnalysisSpec::PoleRef::UgBw)
                     ? PruneOptions::PoleRef::UgBw
                     : PruneOptions::PoleRef::Dominant;
    o.global_ref = s.global_ref;
    o.prune = s.prune;
    // Parallelizing terms (R1||R2) is hardcoded on for now (#6).
    o.use_parallel = true;
    o.approx_factor = s.approx_factor;
    // Rank terms by their worst case across the sweep band.
    o.band_lo_hz = s.sweep.f_start_hz;
    o.band_hi_hz = s.sweep.f_stop_hz;
    // Normalize the denominator's DC term to 1 for every analysis. This is
    // what yields (1 + s*tau) factors AND what lets a parallel combination
    // collapse: an output impedance R1*ro/(R1+ro+s*R1*ro*C1) normalizes to
    // (R1||ro)/(1 + s*(R1||ro)*C1). Impedance analyses previously disabled
    // this, which is exactly why their results came out fully expanded and
    // high-entropy.
    o.normalize = true;
    return o;
}

AnalysisRequest req_of(const AnalysisSpec& s, const std::string& in,
                       const std::string& out) {
    AnalysisRequest r;
    r.input_ref = in;
    r.output = out;
    r.f0_hz = s.f0_hz;
    r.component_threshold_ratio = s.component_threshold_ratio;
    r.pole_zero_threshold_ratio = s.pole_zero_threshold_ratio;
    r.threshold_db = s.threshold_db;
    r.pole_zero_threshold_db = s.pole_zero_threshold_db;
    r.pole_ref = (s.pole_ref == AnalysisSpec::PoleRef::UgBw)
                     ? AnalysisRequest::PoleRef::UgBw
                     : AnalysisRequest::PoleRef::Dominant;
    r.global_ref = s.global_ref;
    r.prune = s.prune;
    r.use_parallel = s.use_parallel;
    r.approx_factor = s.approx_factor;
    r.normalize = s.normalize;
    r.sweep = s.sweep;
    return r;
}

// ---------------------------------------------------------------------------
// Graph/EET transfer-function extraction
//
// The MNA solve produces a raw rational function by expanding a determinant.
// For a network whose reactive elements are explicit C/L branches, the same
// function can be built as a product of EET factors instead:
//
//   H = H_ref * (1 + Z/Zn) / (1 + Z/Zd)
//
// where Zn and Zd are the open-port driving-point impedances with the output
// nulled and with the input zeroed. We obtain them from three EET solves:
// the element shorted, open, and replaced by a 1-ohm resistor. The recursion
// peels one element at a time; the reference transfer for the next step is the
// same network with the peeled element at its reference value. The result is
// verified symbolically against the ordinary MNA solve before it is accepted,
// so an unsupported topology falls back to the exact MNA path.
// ---------------------------------------------------------------------------
struct EetTF {
    bool ok = false;
    ex num, den;
    ParamTable params;
    std::string out_desc;
};

// One peelable reactive element: an explicit C/L, or an enabled device
// capacitance such as Cds_M1. `param` is empty for an explicit component.
struct EetElem {
    std::string key;                 // C1, Cds_M1, ...
    std::string comp;                // owning component ref
    std::string param;               // empty for explicit C/L
    bool cap = true;
    std::vector<std::string> nodes;  // the two terminals
};

// EET's linear-fractional fit needs the held R1||R2 / (R2+R3) groups to behave
// as algebraic atoms, but we must not expand them: that destroys exactly the
// low-entropy grouping the solver is trying to preserve. Give each distinct
// held group a temporary symbol for the derivation, then restore the group in
// the final expression.
struct EetGroups {
    std::map<ex, ex> to_sym;
    std::map<ex, ex> from_sym;
    int next = 0;

    ex atomize(const ex& e) {
        GiNaC::exmap m;
        std::function<void(const ex&)> collect = [&](const ex& x) {
            if (is_parallel(x) || is_series(x)) {
                auto it = to_sym.find(x);
                if (it == to_sym.end()) {
                    std::string name = "__EET_GROUP_" + std::to_string(next++);
                    ex sym = GiNaC::symbol(name);
                    to_sym[x] = sym;
                    from_sym[sym] = x;
                    it = to_sym.find(x);
                }
                m[x] = it->second;
                return;
            }
            for (size_t i = 0; i < x.nops(); ++i) collect(x.op(i));
        };
        collect(e);
        return m.empty() ? e : e.subs(m);
    }

    ex restore(const ex& e) const {
        GiNaC::exmap m;
        for (const auto& kv : from_sym) m[kv.first] = kv.second;
        return m.empty() ? e : e.subs(m).normal();
    }
};

// Numeric verification of an EET candidate against the exact MNA result.
// Symbolically normalizing the expanded candidate is very expensive on large
// device models; evaluating a few frequencies is much cheaper and still
// rejects an incorrect EET fit before it is presented.
bool eet_matches_exact(const ex& candidate, const ex& exact,
                       const ParamTable& params) {
    const double freqs[] = {1.0, 1e3, 1e6, 1e9};
    for (double w : freqs) {
        std::complex<double> a = eval_complex(candidate, params, w);
        std::complex<double> b = eval_complex(exact, params, w);
        if (!std::isfinite(a.real()) || !std::isfinite(a.imag()) ||
            !std::isfinite(b.real()) || !std::isfinite(b.imag()))
            return false;
        double scale = std::max(std::abs(b), 1e-30);
        if (std::abs(a - b) / scale > 1e-4) return false;
    }
    return true;
}

// Verification-only expansion. The final result keeps the held groups, but
// two algebraically equal expressions can use different par()/ser() nodes;
// expand both sides just for the equality check.
ex eet_expand_groups(const ex& e) {
    GiNaC::exmap m;
    std::function<void(const ex&)> collect = [&](const ex& x) {
        if (is_parallel(x)) {
            auto a = parallel_args(x);
            if (a.size() == 2) {
                ex av = eet_expand_groups(a[0]);
                ex bv = eet_expand_groups(a[1]);
                m[x] = (av * bv / (av + bv)).normal();
                return;
            }
        }
        if (is_series(x)) {
            auto a = series_args(x);
            if (a.size() == 2) {
                m[x] = (eet_expand_groups(a[0]) +
                        eet_expand_groups(a[1])).normal();
                return;
            }
        }
        for (size_t i = 0; i < x.nops(); ++i) collect(x.op(i));
    };
    collect(e);
    return m.empty() ? e : e.subs(m).normal();
}

bool eet_solve_h(const Circuit& c, const std::string& input,
                 const std::string& output,
                 const std::set<std::string>& used, ex& H,
                 ParamTable& params, std::string* out_desc = nullptr) {
    try {
        AnalysisRequest r;
        r.input_ref = input;
        r.output = output;
        r.used_nodes = used;
        Solved s = solve(c, r);
        H = (s.num / s.den).normal();
        params = std::move(s.params);
        if (out_desc) *out_desc = s.output_desc;
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

bool eet_eligible(const Circuit& c, std::vector<EetElem>& elems) {
    elems.clear();
    for (const auto& cc : c.comps) {
        if (cc.kind == Kind::K || cc.kind == Kind::T) return false;
        if (cc.kind == Kind::C || cc.kind == Kind::L) {
            if (!cc.mirror_ref.empty()) return false;
            if (cc.nodes.size() < 2) return false;
            elems.push_back({cc.ref, cc.ref, "", cc.kind == Kind::C,
                             {cc.nodes[0], cc.nodes[1]}});
            // Passive parasitics change the topology inside the component;
            // leave those to the MNA fallback.
            for (const auto& pd : param_defs(cc.kind))
                if (cc.param_enabled(pd.name)) return false;
        }
        if (cc.param_enabled("GBW") && cc.param_estimate("GBW") > 0.0)
            return false;

        // Device capacitances are two-terminal branches in the small-signal
        // model. Cgs, Cgd and Cds are enough for the common transistor stages;
        // Cpi/Cmu are also visible two-terminal branches.
        auto add_cap = [&](const char* name, const std::string& a,
                           const std::string& b) {
            if (!cc.param_enabled(name)) return;
            if (cc.nodes.size() < 3) return;
            elems.push_back({param_symbol(cc, name), cc.ref, name, true,
                             {a, b}});
        };
        switch (cc.kind) {
            case Kind::NMOS:
            case Kind::PMOS:
                add_cap("Cgs", cc.nodes[1], cc.nodes[2]);
                add_cap("Cgd", cc.nodes[1], cc.nodes[0]);
                add_cap("Cds", cc.nodes[0], cc.nodes[2]);
                break;
            case Kind::NPN:
            case Kind::PNP:
                add_cap("Cpi", cc.nodes[1], cc.nodes[2]);
                add_cap("Cmu", cc.nodes[1], cc.nodes[0]);
                break;
            case Kind::D:
                add_cap("Cd", cc.nodes[0], cc.nodes[1]);
                break;
            default:
                break;
        }
    }
    // EET is most useful for a single reactive element. With several device
    // capacitances the recursive EET variants cost far more than the direct
    // MNA solve they are meant to avoid, so let those take the direct path.
    return !elems.empty() && elems.size() <= 1;
}

Circuit eet_variant(const Circuit& c, const EetElem& elem, int mode) {
    Circuit out = c;
    if (elem.param.empty()) {
        for (size_t i = 0; i < out.comps.size(); ++i) {
            if (out.comps[i].ref != elem.comp) continue;
            if (mode == 0) {
                out.comps.erase(out.comps.begin() + i);
            } else {
                Component replacement = out.comps[i];
                replacement.ref = (mode == 1) ? "__EET_SHORT__"
                                  : (mode == 2) ? "__EET_ONE__"
                                                : "__EET_SMALL__";
                replacement.kind = (mode == 1) ? Kind::V : Kind::R;
                replacement.value_text = (mode == 1) ? "0"
                                        : (mode == 2) ? "1"
                                                      : "0.001";
                replacement.dc_text = (mode == 1) ? "0" : "";
                replacement.ac_text = (mode == 1) ? "0" : "";
                out.comps[i] = replacement;
            }
            break;
        }
        return out;
    }

    for (auto& cc : out.comps) {
        if (cc.ref != elem.comp) continue;
        cc.param_on[elem.param] = false;
        break;
    }
    if (mode != 0) {
        Component replacement;
        replacement.ref = (mode == 1) ? "__EET_SHORT__"
                          : (mode == 2) ? "__EET_ONE__"
                                        : "__EET_SMALL__";
        replacement.kind = (mode == 1) ? Kind::V : Kind::R;
        replacement.nodes = elem.nodes;
        replacement.value_text = (mode == 1) ? "0"
                                : (mode == 2) ? "1"
                                              : "0.001";
        replacement.dc_text = (mode == 1) ? "0" : "";
        replacement.ac_text = (mode == 1) ? "0" : "";
        out.comps.push_back(replacement);
    }
    return out;
}

bool eet_rec(const Circuit& c, std::vector<EetElem> elems,
             const std::string& input, const std::string& output,
             const std::set<std::string>& used, EetGroups& groups,
             ex& H, ParamTable& params, std::string& out_desc, int depth) {
    if (depth > 8) return false;
    if (elems.empty()) {
        if (!eet_solve_h(c, input, output, used, H, params, &out_desc))
            return false;
        H = groups.atomize(H);
        return true;
    }

    for (size_t pick = 0; pick < elems.size(); ++pick) {
        const EetElem elem = elems[pick];
        if (!c.find(elem.comp)) continue;
        const bool is_cap = elem.cap;

        Circuit c_open = eet_variant(c, elem, 0);
        Circuit c_short = eet_variant(c, elem, 1);
        Circuit c_one = eet_variant(c, elem, 2);
        Circuit c_small = eet_variant(c, elem, 3);
        ex H0, Hinf, H1, H2;
        ParamTable p0, pinf, p1, p2;
        bool haveinf = eet_solve_h(c_open, input, output, used, Hinf, pinf);
        bool have0 = false;
        // For a shunt element the open-circuit reference is already non-zero;
        // the shorted solve is unnecessary (and can be singular).
        if (!haveinf || Hinf.is_zero())
            have0 = eet_solve_h(c_short, input, output, used, H0, p0);
        if (!eet_solve_h(c_one, input, output, used, H1, p1)) continue;
        if (!eet_solve_h(c_small, input, output, used, H2, p2)) continue;
        // The replacement resistors are stamped under their reference names;
        // substitute their numeric values before fitting the EET coefficients.
        {
            GiNaC::exmap sub;
            sub[p1.get("__EET_ONE__")] = ex(1);
            H1 = H1.subs(sub).normal();
            GiNaC::exmap sub2;
            sub2[p2.get("__EET_SMALL__")] = ex(1) / ex(1000);
            H2 = H2.subs(sub2).normal();
        }
        H0 = groups.atomize(H0);
        Hinf = groups.atomize(Hinf);
        H1 = groups.atomize(H1);
        H2 = groups.atomize(H2);
        // Prefer the open-circuit reference whenever it exists: the
        // short-circuit fit has a different algebraic form. The shorted form
        // is only needed for a zero open-circuit transfer (a series element),
        // which is handled by the special case below.
        const bool use_open = haveinf && !Hinf.is_zero();
        const bool use_short = !use_open && have0 && !H0.is_zero();
        if (!use_short && !use_open) continue;
        ex Href = use_open ? Hinf : H0;
        Circuit cref = use_open ? c_open : c_short;

        // For H(Z) = Href * (1 + Z/Zn)/(1 + Z/Zd) (short reference) or
        // Href * (1 + Zn/Z)/(1 + Zd/Z) (open reference), two finite probes
        // Z1 = 1 ohm and Z2 = 0.001 ohm solve the linear fractional fit:
        //   A = Zn, D = Zd,
        //   A = (r_i - 1) Zi + r_i D,   r_i = H(Zi)/Href.
        const ex Z1 = ex(1), Z2 = ex(1) / ex(1000);
        ex Zn, Zd;
        bool zn_inf = false, zd_inf = false;
        if (use_short && Hinf.is_zero()) {
            // H = H0 * (1 + Z/Zn)/(1 + Z/Zd); a zero open-circuit transfer
            // means Zn is infinite and only Zd is needed.
            ex r = (H1 / Href).normal();
            if ((r - 1).is_zero()) continue;
            zn_inf = true;
            Zd = (Z1 / (1 / r - 1)).normal();
        } else if (!use_short && H0.is_zero()) {
            // H = Hinf * (1 + Zn/Z)/(1 + Zd/Z); a zero short-circuit
            // transfer means Zn = 0 and only Zd is needed.
            ex r = (H1 / Href).normal();
            if ((r - 1).is_zero()) continue;
            Zn = ex(0);
            Zd = (Z1 * (1 / r - 1)).normal();
        } else {
            ex r1 = (H1 / Href).normal();
            ex r2 = (H2 / Href).normal();
            ex den = (r1 - r2).normal();
            if (den.is_zero()) continue;
            ex D = (((r2 - 1) * Z2 - (r1 - 1) * Z1) / den).normal();
            ex A = ((r1 - 1) * Z1 + r1 * D).normal();
            Zn = A;
            Zd = D;
        }

        ex zsym = p1.get(elem.key);
        ex Z = is_cap ? (ex(1) / (p1.get("s") * zsym)).normal()
                      : (p1.get("s") * zsym).normal();
        ex F;
        if (use_short) {
            ex n = zn_inf ? ex(1) : (ex(1) + Z / Zn).normal();
            ex d = zd_inf ? ex(1) : (Zd.is_zero() ? ex(1)
                                                  : (ex(1) + Z / Zd).normal());
            F = (n / d).normal();
        } else {
            ex n = zn_inf ? ex(1) : (Zn.is_zero() ? ex(1)
                                                  : (ex(1) + Zn / Z).normal());
            ex d = zd_inf ? ex(1) : (Zd.is_zero() ? ex(1)
                                                  : (ex(1) + Zd / Z).normal());
            F = (n / d).normal();
        }

        std::vector<EetElem> rest;
        for (size_t i = 0; i < elems.size(); ++i)
            if (i != pick) rest.push_back(elems[i]);
        ex Href_f;
        ParamTable pref;
        if (rest.empty()) {
            Href_f = Href;
        } else if (!eet_rec(cref, rest, input, output, used, groups, Href_f,
                            pref, out_desc, depth + 1)) {
            continue;
        }
        ex candidate = (Href_f * F).normal();
        // Verify against the ordinary exact solve (after restoring the held
        // groups for the comparison). If the fit is not exact, MNA/LowEntropy
        // remains the safe fallback.
        ex exact;
        ParamTable pexact;
        std::string od;
        if (!eet_solve_h(c, input, output, used, exact, pexact, &od)) continue;
        if (!eet_matches_exact(groups.restore(candidate), exact, pexact))
            continue;
        H = candidate;
        params = pexact;
        out_desc = od;
        return true;
    }
    return false;
}

bool eet_transfer(const Circuit& c, const std::string& input,
                  const std::string& output,
                  const std::set<std::string>& used, EetTF& out) {
    std::vector<EetElem> elems;
    if (!eet_eligible(c, elems)) return false;
    ex H;
    ParamTable params;
    std::string desc;
    EetGroups groups;
    if (!eet_rec(c, elems, input, output, used, groups, H, params, desc, 0))
        return false;
    H = groups.restore(H);
    out.ok = true;
    out.num = H.numer();
    out.den = H.denom();
    out.params = std::move(params);
    out.out_desc = desc;
    return true;
}

// H(s) = num/den of V(node) per V(source), returned raw (unpruned).
struct RawTF {
    ex num, den;
    ParamTable params;
    std::string out_desc;
    // Zero-value time constants of the network (TTC ordering); computed here so
    // every analysis that prunes a transfer function gets the physical
    // element-to-pole attribution.
    std::vector<TimeConstant> octc;
};

namespace {
// Polynomial transfer function of one ideal s/1-s block.
bool block_poly(const Component& c, bool reciprocal, const ex& s, ex& out) {
    if (c.poly_coeffs.empty()) return false;
    ex p = 0, sp = 1;
    for (const auto& text : c.poly_coeffs) {
        double v = 0.0;
        if (!eng::parse_value(text, v) || !std::isfinite(v)) v = 0.0;
        p += ex(v) * sp;
        sp *= s;
    }
    if (reciprocal) {
        if (p.is_zero()) return false;
        p = (ex(1) / p).normal();
    }
    out = p;
    return true;
}

// Fast, exact path for acyclic pure block diagrams (one voltage source,
// ground, s/1-s blocks and symbolic sum/mult junctions). The full MNA solve
// remains the fallback for feedback and mixed electrical circuits; this path
// avoids the determinant explosion that made long s-block chains freeze.
bool block_diagram_tf(const Circuit& c, const std::string& input_ref,
                      const std::string& output, RawTF& t) {
    const Component* src = nullptr;
    int vcount = 0;
    for (const auto& cc : c.comps) {
        switch (cc.kind) {
            case Kind::GND: break;
            case Kind::V:
                ++vcount;
                src = &cc;
                break;
            case Kind::SBLK:
            case Kind::IS:
            case Kind::BSUM:
            case Kind::BMUL:
                break;
            default:
                return false;
        }
    }
    if (vcount != 1 || !src || src->ref != input_ref) return false;
    if (output.size() < 4 || output[0] != 'V' || output[1] != '(' ||
        output.back() != ')')
        return false;
    const std::string out_node = output.substr(2, output.size() - 3);

    ParamTable pt;
    ex s = pt.get("s");
    std::map<std::string, ex> node;
    auto key = [](const std::string& n) {
        return (n == "GND") ? std::string("0") : n;
    };
    auto set_node = [&](const std::string& raw, const ex& value) {
        const std::string n = key(raw);
        auto it = node.find(n);
        if (it != node.end()) return it->second.is_equal(value);
        node[n] = value;
        return true;
    };
    node["0"] = ex(0);
    for (const auto& cc : c.comps)
        if (cc.kind == Kind::GND && !cc.nodes.empty() &&
            !set_node(cc.nodes[0], ex(0)))
            return false;
    if (!src->nodes.empty() && !set_node(src->nodes[0], ex(1)))
        return false;
    if (src->nodes.size() > 1 && !set_node(src->nodes[1], ex(0)))
        return false;

    std::vector<const Component*> blocks;
    std::set<std::string> s_outputs;
    for (const auto& cc : c.comps) {
        if (cc.kind == Kind::SBLK || cc.kind == Kind::IS ||
            cc.kind == Kind::BSUM || cc.kind == Kind::BMUL)
            blocks.push_back(&cc);
        if ((cc.kind == Kind::SBLK || cc.kind == Kind::IS) &&
            cc.nodes.size() > 1)
            s_outputs.insert(key(cc.nodes[1]));
    }
    for (const Component* cc : blocks) {
        if (cc->kind != Kind::BSUM && cc->kind != Kind::BMUL) continue;
        if (cc->nodes.size() < 2 ||
            !s_outputs.count(key(cc->nodes[0])) ||
            !s_outputs.count(key(cc->nodes[1])))
            return false; // let the MNA validation report the useful message
    }
    for (int pass = 0; pass < int(blocks.size()) + 1; ++pass) {
        bool changed = false;
        for (const Component* cc : blocks) {
            if (cc->nodes.empty()) continue;
            if (cc->kind == Kind::SBLK || cc->kind == Kind::IS) {
                if (cc->nodes.size() < 2) continue;
                auto in = node.find(key(cc->nodes[0]));
                if (in == node.end()) continue;
                ex h;
                if (!block_poly(*cc, cc->kind == Kind::IS, s, h))
                    return false;
                if (!set_node(cc->nodes[1], (h * in->second).normal()))
                    return false;
                changed = true;
            } else {
                if (cc->nodes.size() < 3) continue;
                auto a = node.find(key(cc->nodes[0]));
                auto b = node.find(key(cc->nodes[1]));
                if (a == node.end() || b == node.end()) continue;
                ex y = cc->kind == Kind::BSUM
                           ? (a->second + (cc->sum_subtract_b ? -1 : 1) *
                                              b->second).normal()
                           : (a->second * b->second).normal();
                if (!set_node(cc->nodes[2], y)) return false;
                changed = true;
            }
        }
        if (!changed) break;
    }
    auto oit = node.find(key(out_node));
    if (oit == node.end()) return false;
    t.num = oit->second.numer().expand();
    t.den = oit->second.denom().expand();
    if (t.den.is_zero()) return false;
    t.params = std::move(pt);
    t.out_desc = output;
    return true;
}
} // namespace


RawTF raw_tf(const Circuit& c, const std::string& input_ref,
             const std::string& output,
             const std::set<std::string>& used_nodes = {},
             bool allow_eet = true) {
    RawTF t;
    if (block_diagram_tf(c, input_ref, output, t)) return t;
    // Build a factored expression with EET first, and verify it against the
    // exact MNA solve. MNA remains the verifier and the fallback for
    // unsupported topologies; it is not the preferred producer of the result.
    EetTF eet;
    if (allow_eet && eet_transfer(c, input_ref, output, used_nodes, eet)) {
        t.num = std::move(eet.num);
        t.den = std::move(eet.den);
        t.params = std::move(eet.params);
        t.out_desc = eet.out_desc.empty() ? output : eet.out_desc;
    } else {
        AnalysisRequest r;
        r.input_ref = input_ref;
        r.output = output;
        r.used_nodes = used_nodes;
        Solved sv = solve(c, r);
        t.num = sv.num;
        t.den = sv.den;
        t.params = std::move(sv.params);
        t.out_desc = sv.output_desc;
    }
    // OCTC must fold exactly as the main solve did: pass the same used-node set
    // (the caller's extras plus the output node).
    std::set<std::string> octc_used = used_nodes;
    if (output.size() > 3 && output.front() == 'V' && output.back() == ')')
        octc_used.insert(output.substr(2, output.size() - 3));
    t.octc = open_circuit_time_constants(c, t.params, octc_used);
    return t;
}

CardResult make_transfer(const RawTF& t, const AnalysisSpec& s,
                         const std::string& title) {
    CardResult cr;
    cr.kind = s.kind;
    cr.title = title;
    cr.has_transfer = true;
    PruneOptions o = opts_of(s); // use_parallel is hardcoded on inside
    o.octc = t.octc;

    // Rebuild an AnalysisResult so the GUI (Bode etc.) can use it directly.
    AnalysisResult res;
    res.input_desc = "source";
    res.output_desc = t.out_desc;
    res.num_raw = t.num;
    res.den_raw = t.den;
    res.params = t.params;
    res.opts = o;
    res.sweep = s.sweep;
    res.octc = t.octc;
    res.pruned = prune_low_entropy(t.num, t.den, res.params, o);
    res.report = format_report(res);

    cr.transfer = res;
    cr.text = res.pruned.text;
    cr.latex = res.pruned.latex;
    cr.summary = res.output_desc + " -- " + res.pruned.text;
    cr.report = res.report;
    cr.latex_report = format_report_latex(res);
    return cr;
}

} // namespace

// The right-hand side of a low-entropy LaTeX string that already carries an
// "H(s) = " prefix (Pruned stores the prefixed form).
std::string latex_rhs(const std::string& full) {
    const std::string pfx = "H(s) = ";
    if (full.rfind(pfx, 0) == 0) return full.substr(pfx.size());
    return full;
}

// The same string presented under a different left-hand side: a low-entropy
// result is a polynomial ratio, not necessarily a transfer function, so the
// card names the quantity it actually measured (V(out), Zin(s), Isc(out), ...).
std::string relabel_latex(const std::string& latex, const std::string& label) {
    const std::string pfx = "H(s) = ";
    if (latex.rfind(pfx, 0) == 0) return label + " = " + latex.substr(pfx.size());
    return latex;
}

// Drop the leading "H(s) = ..." line from a report, keeping the rest (used
// when the caller already printed the expression above).
std::string strip_first_line(const std::string& report) {
    const std::string pfx = "H(s) = ";
    if (report.rfind(pfx, 0) != 0) return report;
    size_t nl = report.find('\n');
    return nl == std::string::npos ? std::string() : report.substr(nl + 1);
}

// ---------------------------------------------------------------------------
// s-domain transfer function
// ---------------------------------------------------------------------------
CardResult analyze_tf(const Circuit& c, const AnalysisSpec& s) {
    RawTF t = raw_tf(c, s.input_ref, s.output);
    CardResult cr = make_transfer(t, s, "Transfer function");
    return cr;
}

// ---------------------------------------------------------------------------
// AC: small-signal response to the AC values of every independent source,
// superposed. There is no single "input": each source contributes its own
// transfer to the chosen output scaled by its AC value, so the result reads
//   V(out) = V1*H_1(s) + V2*H_2(s) + ...
// with the source symbols kept in the answer. The output is a node voltage or
// a branch current, not a ratio.
// ---------------------------------------------------------------------------
CardResult analyze_ac(const Circuit& c, const AnalysisSpec& s) {
    CardResult cr;
    cr.kind = AnalysisKind::AC;
    cr.title = "AC (small-signal)";

    // Collect every independent voltage/current source and its AC value. VDD
    // is a supply rail, not a signal source: it is AC ground and never
    // contributes to the AC superposition.
    struct Src {
        const Component* comp;
        std::string ref;
        double ac;
    };
    std::vector<Src> srcs;
    for (const auto& cc : c.comps) {
        if (cc.kind != Kind::V && cc.kind != Kind::I) continue;
        double ac = 1.0;
        if (!eng::parse_value(cc.ac_text, ac)) ac = 1.0;
        srcs.push_back({&cc, cc.ref, ac});
    }
    if (srcs.empty()) {
        cr.summary = "AC: no independent sources to excite";
        cr.report = cr.summary + "\n";
        return cr;
    }

    // H_i(s) = output per unit of source i. The physical response is the
    // source's own symbolic value (V1, I1, ...) times its AC value, so the
    // result reads V(out) = V1*H_1(s) + V2*H_2(s) + ... -- the sources are
    // part of the answer, not silently divided out.
    ex num = 0;
    ex le_num = 0;
    bool all_low_entropy = true;
    ParamTable params;
    std::string out_desc;
    double w0 = 2.0 * M_PI * s.f0_hz;
    std::vector<std::pair<std::string, std::string>> contrib; // ref -> dB / off
    std::vector<std::string> term_text; // per-source symbolic term
    for (const auto& src : srcs) {
        AnalysisRequest r;
        r.input_ref = src.ref;
        r.output = s.output;
        if (s.output.size() > 3 && s.output.front() == 'V' &&
            s.output.back() == ')')
            r.used_nodes.insert(s.output.substr(2, s.output.size() - 3));
        ex h;
        ex h_le = 0;
        bool have_le = false;
        ParamTable src_params;
        std::string src_desc;
        RawTF rr = raw_tf(c, src.ref, s.output, r.used_nodes);
        h = (rr.num / rr.den).normal();
        src_params = rr.params;
        src_desc = rr.out_desc;
        h_le = 0;
        have_le = false;
        if (params.syms.empty()) params = src_params;
        out_desc = src_desc;
        ex term = 0;
        ex le_term = 0;
        if (src.ac != 0.0) {
            // The source's value symbol. Its numeric estimate is the AC
            // amplitude (what actually drives the node), not the DC value.
            ex vsym = value_symbol_scaled(params, c, *src.comp);
            params.set(src.ref, std::abs(src.ac),
                       value_unit_class(src.comp->kind));
            term = (ex(src.ac) * vsym * h).normal();
            if (have_le) {
                le_term = (ex(src.ac) * vsym * h_le).normal();
            } else {
                all_low_entropy = false;
            }
        }
        num = (num + term).normal();
        le_num = (le_num + le_term).normal();
        // A source with a zero AC value is off, not -inf dB.
        char b2[64];
        if (src.ac == 0.0)
            std::snprintf(b2, sizeof(b2), "off");
        else
            std::snprintf(b2, sizeof(b2), "%.3g dB",
                          eval_mag_db(h, src_params, w0) +
                              20.0 * std::log10(std::abs(src.ac)));
        contrib.push_back({src.ref, b2});
        // Print the term in the same s-ordering as the main result. Use the
        // factored return-ratio form when available.
        ex shown = have_le ? le_term : term;
        term_text.push_back(
            pretty_ratio(shown.numer(), shown.denom(), params.get("s")));
    }

    // Low-entropy prune of the combined response. Normalize the denominator so
    // the result factors as gain * (1 + s*tau)...; for a response the scale is
    // simply folded into the reported gain K.
    PruneOptions o = opts_of(s);
    Pruned p;
    if (all_low_entropy && !le_num.is_zero())
        p = prune_low_entropy(le_num.numer(), le_num.denom(), params, o);
    else
        p = prune_low_entropy(num.numer(), num.denom(), params, o);

    // The measured quantity is the output itself, not a ratio: name it so.
    const std::string label = out_desc;
    cr.has_transfer = true;
    {
        AnalysisResult res;
        res.label = label;
        res.input_desc = "AC";
        res.output_desc = out_desc;
        res.num_raw = num.numer();
        res.den_raw = num.denom();
        res.params = params;
        res.opts = o;
        res.sweep = s.sweep;
        res.pruned = p;
        res.report = format_report(res);
        cr.transfer = res;
    }
    cr.text = label + " = " + p.text;
    cr.latex = relabel_latex(p.latex, label);
    // `num` is already a reduced ratio of polynomials, so it is evaluated as
    // it stands (there is no separate denominator).
    double mag = eval_mag_db(num, params, w0);
    double ph = eval_phase_deg(num, params, w0);
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%.3g dB @ %.4g Hz, phase %.3g deg", mag,
                  s.f0_hz, ph);
    cr.values.push_back({"at f0", buf});
    for (const auto& cc : contrib) cr.values.push_back({cc.first, cc.second});

    std::string rep =
        "AC (small-signal) -- superposition of the sources' AC values\n";
    rep += "output: " + out_desc + "\n";
    rep += "----------------------------------------\n";
    rep += "  " + label + " = " + p.text + "\n";
    rep += "  at f0: " + std::string(buf) + "\n";
    rep += "Per-source terms:\n";
    for (size_t i = 0; i < srcs.size(); ++i) {
        if (srcs[i].ref.rfind("__", 0) == 0) continue; // internal test source
        char b[96];
        std::snprintf(b, sizeof(b), "  %s (AC %g): ", srcs[i].ref.c_str(),
                      srcs[i].ac);
        rep += std::string(b) +
               (srcs[i].ac == 0.0 ? std::string("off") : term_text[i]) + "\n";
    }
    rep += "Per-source contributions at f0:\n";
    for (size_t i = 0; i < contrib.size(); ++i) {
        if (contrib[i].first.rfind("__", 0) == 0) continue;
        rep += "  " + contrib[i].first + ": " + contrib[i].second + "\n";
    }
    cr.report = rep;
    cr.summary = cr.text + "   (" + buf + ")";
    {
        std::ostringstream lr;
        lr << "AC (superposition of the sources' AC values):\n";
        // The output description can carry a branch name with underscores
        // (I(__SHORT__)); in LaTeX an underscore starts a subscript, so it
        // has to be escaped or MathJax reports "Missing open brace for
        // subscript".
        lr << latex_escape_underscores(label) << " = " << latex_rhs(p.latex)
           << "\n";
        cr.latex_report = lr.str();
    }
    return cr;
}

// ---------------------------------------------------------------------------
// DC Mode 3: turn a numeric operating point into a report, and (optionally)
// override each device's small-signal parameters from it. The override is the
// point of the mode: e.g. a real bias may make a device's Cds far smaller than
// the user's guess, so a following symbolic analysis prunes it by the normal
// threshold rule.
// ---------------------------------------------------------------------------
CardResult dc_numeric_report(const Circuit& c, const AnalysisSpec& s,
                             const NumericDcResult& nr) {
    CardResult cr;
    cr.kind = AnalysisKind::DC;
    cr.title = "DC operating point (numeric)";

    cr.report = "DC analysis -- numeric operating point (square law: uCox with "
                "symbolic W/L)\n";
    cr.report += "----------------------------------------\n";

    // Node voltages, sorted.
    std::vector<std::string> names;
    for (const auto& kv : nr.node_v) names.push_back(kv.first);
    std::sort(names.begin(), names.end());
    for (const auto& nd : names) {
        char b[64];
        std::snprintf(b, sizeof(b), "%.6g V", nr.node_v.at(nd));
        cr.values.push_back({"V(" + nd + ")", b});
        cr.report += "  V(" + nd + ") = " + b + "\n";
    }
    if (!nr.mos.empty()) {
        cr.report += "\nDevice operating points:\n";
        for (const auto& op : nr.mos) {
            const char* mark = op.region == MosRegion::Triode
                                   ? "  [TRIODE]"
                                   : op.region == MosRegion::Subthreshold
                                         ? "  [SUBTHRESHOLD]"
                                         : "";
            char b[320];
            std::snprintf(b, sizeof(b),
                          "  %s: Vgs=%.4g Vds=%.4g Vdsat=%.4g Id=%.4g A "
                          "gm=%.4g S gds=%.4g S region=%s%s\n",
                          op.ref.c_str(), op.vgs, op.vds, op.vov, op.id, op.gm,
                          op.gds, mos_region_name(op.region), mark);
            cr.report += b;
            char ib[32];
            std::snprintf(ib, sizeof(ib), "%.6g A", op.id);
            cr.values.push_back({"I(" + op.ref + ")", ib});
        }
    }

    cr.summary = cr.report.substr(cr.report.find('\n') + 1);
    cr.latex_report = "DC operating point (numeric):\n";
    for (const auto& kv : cr.values)
        cr.latex_report += "\\mathrm{" + kv.first + "} = \\mathrm{" +
                           kv.second + "}\n";
    cr.latex.clear();
    return cr;
}

// A number in LaTeX scientific form: 2.436e-06 becomes 2.436\times10^{-6}.
// A raw "e-06" inside a math expression typesets with MathJax's operator
// spacing ("2.436e − 06"); the power-of-ten form reads as it does on paper.
// Ordinary magnitudes stay decimal.
static std::string sci_latex(double v) {
    if (!std::isfinite(v) || v == 0.0) return "0";
    const double av = std::fabs(v);
    char b[48];
    if (av >= 1e4 || av < 1e-3) {
        const int k = (int)std::floor(std::log10(av));
        const double m = av / std::pow(10.0, k);
        std::snprintf(b, sizeof(b), "%.4g", m);
        return std::string(v < 0.0 ? "-" : "") + b + "\\times10^{" +
               std::to_string(k) + "}";
    }
    std::snprintf(b, sizeof(b), "%.6g", av);
    return std::string(v < 0.0 ? "-" : "") + b;
}

// The one-line device equations a designer writes before touching the MNA
// system. The selected DC model decides whether they read in gm/Id or square-law
// terms; the solved operating point still follows below.
struct SimpleEqs {
    std::string text, latex;
};

SimpleEqs dc_simple_device_equations(const Circuit& c,
                                     const AnalysisSpec& s,
                                     const std::map<std::string, MosRegion>*
                                         regions = nullptr) {
    SimpleEqs out;
    const bool square = s.tech.dc_mode == DcMode::SquareLaw;
    bool any = false;
    std::ostringstream t, l;
    t << "Simple design equations ("
      << (square ? "square law" : "gm/Id") << "):\n";
    l << "\\text{Simple design equations ("
      << (square ? "square law" : "gm/Id") << ")}\n";
    for (const auto& cc : c.comps) {
        if (cc.kind != Kind::NMOS && cc.kind != Kind::PMOS) continue;
        any = true;
        const bool n = cc.kind == Kind::NMOS;
        const std::string th = n ? "Vthn" : "Vthp";
        const std::string uc = n ? "unCox" : "upCox";
        const std::string r = cc.ref;
        // A device below threshold has no strong-inversion equation: the
        // square law would square a negative overdrive into a positive
        // current, and gm/Id presupposes Vgs > Vth by construction. Whatever
        // the DC mode, such a device gets the weak-inversion relation with
        // its prefactor evaluated at this bias -- in both the text report and
        // the Math tab's LaTeX.
        if (regions) {
            auto it = regions->find(r);
            if (it != regions->end() && it->second == MosRegion::Subthreshold) {
                const double kp = n ? s.tech.uncox : s.tech.upcox;
                const double w = cc.param_estimate("W");
                const double le = cc.param_estimate("L");
                const double wl = le > 0.0 ? w / le : 1.0;
                // n ~ 1.35, kT/q ~ 25.85 mV at 300 K (eval_mos's constants).
                const double nvt = 1.35 * 0.025852;
                const double i0 = kp * wl * nvt * nvt;
                const std::string mn = n ? "n" : "p";
                t << "  " << r << ": ID = I0*exp((VGS_" << r << " - " << th
                  << ")/(n*Vt))*(1 - exp(-VDS_" << r << "/Vt)), I0 = " << uc
                  << "*(W/L)_" << r << "*(n*Vt)^2 = "
                  << eng::format_si(i0, 4) << " A   [SUBTHRESHOLD]\n";
                // No control-space (\ ) constructs anywhere in this stream:
                // the page's MathJax config renders them as literal text
                // instead of typesetting. Plain spaces inside \text are safe.
                l << "\\text{" << r << " [subthreshold]}\n"
                  << "ID_{\\mathrm{" << r << "}}=I_0\\,"
                  << "e^{(V_{GS,\\mathrm{" << r << "}}-" << th
                  << ")/(nV_t)}\\left(1-e^{-V_{DS,\\mathrm{" << r
                  << "}}/V_t}\\right)\n"
                  << "I_0=\\mu_" << mn << " C_{ox}\\left(\\frac{W}{L}\\right)_"
                  << "\\mathrm{" << r << "}(nV_t)^2="
                  << sci_latex(i0) << "\n";
                continue;
            }
        }
        if (square) {
            t << "  " << r << ": ID = 1/2*" << uc << "*(W/L)_" << r
              << "*(VGS_" << r << " - " << th << ")^2\n";
            t << "      VGS_" << r << " = " << th << " + sqrt(2*ID_"
              << r << "/(" << uc << "*(W/L)_" << r << "))\n";
            l << "ID_{\\mathrm{" << r << "}}=\\frac{1}{2}\\mu_"
              << (n ? "n" : "p") << " C_{ox}\\left(\\frac{W}{L}\\right)_{"
              << "\\mathrm{" << r << "}}\\left(V_{GS,\\mathrm{" << r
              << "}}-" << th << "\\right)^2\n";
            l << "V_{GS,\\mathrm{" << r << "}}=" << th
              << "+\\sqrt{\\frac{2ID_{\\mathrm{" << r << "}}}{\\mu_"
              << (n ? "n" : "p") << " C_{ox}\\left(\\frac{W}{L}\\right)_{"
              << "\\mathrm{" << r << "}}}}\n";
        } else {
            t << "  " << r << ": ID = gm_" << r << "/2*(VGS_" << r
              << " - " << th << ")\n";
            t << "      VGS_" << r << " = " << th << " + 2*ID_" << r
              << "/gm_" << r << "\n";
            l << "ID_{\\mathrm{" << r << "}}=\\frac{g_{m,\\mathrm{" << r
              << "}}}{2}\\left(V_{GS,\\mathrm{" << r << "}}-" << th
              << "\\right)\n";
            l << "V_{GS,\\mathrm{" << r << "}}=" << th
              << "+\\frac{2ID_{\\mathrm{" << r << "}}}{g_{m,\\mathrm{"
              << r << "}}}\n";
        }
    }
    if (!any) return {};
    out.text = t.str();
    out.latex = l.str();
    return out;
}

// ---------------------------------------------------------------------------
// DC Modes 1 & 2: symbolic operating point. Every source is stamped with its DC
// value. Mode 1 (gm/Id): each MOSFET's Id is an unknown and Vgs = 2*Id/gm + Vth.
// Mode 2 (square law): Vov is a symbolic design variable and
// Id = 1/2*uCox*(W/L)*Vov^2. Both check saturation: a device pushed into triode
// aborts the analysis and is named.
// Present a DC value's sum with the simple terms first, so a KVL equation reads
// as it is written by hand: "VDD - R1*I1" instead of "-R1*I1 + VDD". Only the
// top-level +/- of the string are reordered; anything inside parentheses (a
// product, a ratio, sqrt(...)) is left alone.
static std::string dc_order(const std::string& s) {
    std::vector<std::string> terms;
    int depth = 0;
    std::string cur;
    for (size_t i = 0; i < s.size(); ++i) {
        char ch = s[i];
        if (ch == '(') ++depth;
        else if (ch == ')') --depth;
        if ((ch == '+' || ch == '-') && depth == 0 && !cur.empty()) {
            terms.push_back(cur);
            cur = std::string(1, ch);
        } else {
            cur += ch;
        }
    }
    if (!cur.empty()) terms.push_back(cur);
    if (terms.size() < 2) return s;
    auto trim = [](std::string t) {
        while (!t.empty() && (t.front() == ' ' || t.front() == '\t'))
            t.erase(t.begin());
        while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) t.pop_back();
        return t;
    };
    for (auto& t : terms) t = trim(t);
    auto simple = [](const std::string& t) {
        std::string b = t;
        if (!b.empty() && (b[0] == '+' || b[0] == '-')) b = b.substr(1);
        return b.find('*') == std::string::npos &&
               b.find('/') == std::string::npos &&
               b.find('^') == std::string::npos;
    };
    std::vector<std::string> out;
    for (const auto& t : terms)
        if (simple(t)) out.push_back(t);
    for (const auto& t : terms)
        if (!simple(t)) out.push_back(t);
    std::string r;
    for (size_t i = 0; i < out.size(); ++i) {
        const std::string& t = out[i];
        std::string body = (!t.empty() && (t[0] == '+' || t[0] == '-')) ? t.substr(1)
                                                                        : t;
        if (i == 0) {
            // Keep the leading term's sign: the pretty-printer may order a
            // negative term first ("-R1*I1 - R2*I2"), and dropping its '-'
            // would flip the whole expression.
            r += (!t.empty() && t[0] == '-') ? "-" + body : body;
        } else if (!t.empty() && t[0] == '-') {
            r += " - " + body;
        } else {
            r += " + " + body;
        }
    }
    return r;
}

// ---------------------------------------------------------------------------
// Hand-analysis DC report for the canonical current mirror / cascode mirror.
//
// The full symbolic MNA answer is exact but reads like a determinant. A
// designer starts at the rails instead: the reference leg sets VGS, the mirror
// copies that VGS, and the output branch follows from KCL. This section is
// deliberately small and only appears when that topology is recognised.
// ---------------------------------------------------------------------------
namespace {

std::string hd_node_eq(const std::string& n) { return "V(" + n + ")"; }

const Component* hd_res_between(const Circuit& c, const std::string& a,
                                const std::string& b) {
    for (const auto& x : c.comps) {
        if (x.kind != Kind::R) continue;
        if ((x.nodes[0] == a && x.nodes[1] == b) ||
            (x.nodes[0] == b && x.nodes[1] == a))
            return &x;
    }
    return nullptr;
}

const Component* hd_isrc_between(const Circuit& c, const std::string& a,
                                 const std::string& b) {
    for (const auto& x : c.comps) {
        if (x.kind != Kind::I) continue;
        if ((x.nodes[0] == a && x.nodes[1] == b) ||
            (x.nodes[0] == b && x.nodes[1] == a))
            return &x;
    }
    return nullptr;
}

std::string hd_wl(const Component& d) {
    return "(" + d.ref + ": W/L)";
}

struct HandMirror {
    bool cascode = false;
    std::string supply, ground, nref, nout, nmid;
    const Component* ref = nullptr;
    const Component* out = nullptr;
    const Component* ref_cas = nullptr;
    const Component* out_cas = nullptr;
    const Component* ref_src = nullptr;
    const Component* load = nullptr;
};

bool hd_detect_mirror(const Circuit& c, HandMirror& m) {
    m.ground = "0";
    for (const auto& x : c.comps) {
        if (x.kind == Kind::VDD && !x.nodes.empty()) {
            m.supply = x.nodes[0];
            break;
        }
    }
    if (m.supply.empty()) {
        for (const auto& x : c.comps)
            for (const auto& n : x.nodes)
                if (n == "VDD" || n == "vdd") m.supply = n;
    }
    if (m.supply.empty()) return false;

    auto is_nmos = [](const Component& x) { return x.kind == Kind::NMOS; };
    auto find_ref = [&](const std::string& node) -> const Component* {
        const Component* r = hd_res_between(c, m.supply, node);
        return r ? r : hd_isrc_between(c, m.supply, node);
    };

    // Cascode first: a diode-connected bottom device, a diode-connected
    // cascode above it, and a matching output stack.
    for (const auto& a : c.comps) {
        if (!is_nmos(a) || a.nodes[0] != a.nodes[1] ||
            a.nodes[2] != m.ground) continue;
        for (const auto& t : c.comps) {
            if (!is_nmos(t) || t.nodes[0] != t.nodes[1] ||
                t.nodes[2] != a.nodes[0]) continue;
            const Component* rs = find_ref(t.nodes[0]);
            if (!rs) continue;
            for (const auto& b : c.comps) {
                if (!is_nmos(b) || b.nodes[1] != a.nodes[0] ||
                    b.nodes[2] != m.ground || b.nodes[0] == a.nodes[0])
                    continue;
                for (const auto& u : c.comps) {
                    if (!is_nmos(u) || u.nodes[1] != t.nodes[0] ||
                        u.nodes[2] != b.nodes[0] ||
                        u.nodes[0] == t.nodes[0])
                        continue;
                    const Component* rl =
                        hd_res_between(c, m.supply, u.nodes[0]);
                    if (!rl) continue;
                    m.cascode = true;
                    m.nref = a.nodes[0];
                    m.nout = u.nodes[0];
                    m.nmid = b.nodes[0];
                    m.ref = &a;
                    m.ref_cas = &t;
                    m.out = &b;
                    m.out_cas = &u;
                    m.ref_src = rs;
                    m.load = rl;
                    return true;
                }
            }
        }
    }

    // Simple mirror: diode-connected reference, same gate/source output, and
    // a load on the output drain.
    for (const auto& a : c.comps) {
        if (!is_nmos(a) || a.nodes[0] != a.nodes[1] ||
            a.nodes[2] != m.ground) continue;
        const Component* rs = find_ref(a.nodes[0]);
        if (!rs) continue;
        for (const auto& b : c.comps) {
            if (!is_nmos(b) || b.ref == a.ref ||
                b.nodes[1] != a.nodes[0] || b.nodes[2] != m.ground)
                continue;
            const Component* rl = hd_res_between(c, m.supply, b.nodes[0]);
            if (!rl) continue;
            m.nref = a.nodes[0];
            m.nout = b.nodes[0];
            m.ref = &a;
            m.out = &b;
            m.ref_src = rs;
            m.load = rl;
            return true;
        }
    }
    return false;
}

std::string hd_ref_current(const HandMirror& m) {
    const std::string top = m.cascode && m.ref_cas
                                ? m.ref_cas->nodes[0]
                                : m.nref;
    if (m.ref_src->kind == Kind::R)
        return "(" + hd_node_eq(m.supply) + " - " + hd_node_eq(top) +
               ")/" + m.ref_src->ref;
    return "I(" + m.ref_src->ref + ")";
}

std::string hd_hand_dc_report(const Circuit& c) {
    HandMirror m;
    if (!hd_detect_mirror(c, m)) return {};

    std::ostringstream o;
    o << "Hand DC analysis ("
      << (m.cascode ? "cascode current mirror" : "current mirror")
      << ", from the rails inward):\n";
    o << "  IREF = " << hd_ref_current(m) << "\n\n";

    if (!m.cascode) {
        o << "Reference leg:\n";
        // Resolve the gate node first, so the device line below reads
        // against a net that already carries its expression.
        if (m.ref_src->kind == Kind::R)
            o << "  " << hd_node_eq(m.nref) << " = VDD - IREF*"
              << m.ref_src->ref << "\n";
        o << "  VGS(" << m.ref->ref << ") = " << hd_node_eq(m.nref) << "\n";
        o << "  IREF = 1/2*unCox*" << hd_wl(*m.ref) << "*(VGS("
          << m.ref->ref << ") - Vthn)^2\n";
        o << "  => VGS(" << m.ref->ref
          << ") = Vthn + sqrt(2*IREF/(unCox*" << hd_wl(*m.ref) << "))\n\n";
        o << "Mirror:\n";
        o << "  VGS(" << m.out->ref << ") = VGS(" << m.ref->ref << ")\n";
        o << "  IOUT = 1/2*unCox*" << hd_wl(*m.out) << "*(VGS("
          << m.ref->ref << ") - Vthn)^2\n";
        o << "  IOUT/IREF = " << hd_wl(*m.out) << "/" << hd_wl(*m.ref)
          << "\n";
        if (m.ref_src->kind == Kind::I) {
            o << "  I(" << m.ref->ref << ") = " << m.ref_src->ref << "\n";
            if (m.out->mirror_ref == m.ref->ref) {
                const int mult = m.out->mirror_num();
                if (mult > 1)
                    o << "  I(" << m.out->ref << ") = " << mult << "*"
                      << m.ref_src->ref << "\n";
            }
        }
        o << "\nOutput branch:\n";
        o << "  V(" << m.nout << ") = VDD - IOUT*" << m.load->ref << "\n\n";
        o << "Region assumptions (DC):\n";
        o << "  " << m.ref->ref << ": VDS = VGS(" << m.ref->ref
          << ") >= VGS(" << m.ref->ref << ") - Vthn  (saturation)\n";
        o << "  " << m.out->ref << ": VDS = V(" << m.nout
          << ") >= VGS(" << m.ref->ref << ") - Vthn  (saturation)\n";
    } else {
        o << "Reference stack:\n";
        o << "  VGS(" << m.ref->ref << ") = "
          << hd_node_eq(m.ref->nodes[0]) << "\n";
        o << "  VGS(" << m.ref_cas->ref << ") = "
          << hd_node_eq(m.ref_cas->nodes[0]) << " - "
          << hd_node_eq(m.ref_cas->nodes[2]) << "\n";
        o << "  IREF = 1/2*unCox*" << hd_wl(*m.ref) << "*(VGS("
          << m.ref->ref << ") - Vthn)^2\n";
        o << "  IREF = 1/2*unCox*" << hd_wl(*m.ref_cas) << "*(VGS("
          << m.ref_cas->ref << ") - Vthn)^2\n";
        o << "  => V(" << m.ref->nodes[0]
          << ") = Vthn + sqrt(2*IREF/(unCox*" << hd_wl(*m.ref)
          << "))\n";
        o << "  => V(" << m.ref_cas->nodes[0]
          << ") = V(" << m.ref->nodes[0]
          << ") + Vthn + sqrt(2*IREF/(unCox*" << hd_wl(*m.ref_cas)
          << "))\n\n";
        o << "Output stack:\n";
        o << "  VGS(" << m.out->ref << ") = VGS(" << m.ref->ref << ")\n";
        o << "  VGS(" << m.out_cas->ref << ") = VGS(" << m.ref_cas->ref
          << ")\n";
        o << "  IOUT = IREF*" << hd_wl(*m.out) << "/" << hd_wl(*m.ref)
          << "\n";
        o << "  IOUT = IREF*" << hd_wl(*m.out_cas) << "/"
          << hd_wl(*m.ref_cas) << "\n";
        o << "  V(" << m.nout << ") = VDD - IOUT*" << m.load->ref << "\n\n";
        o << "Region / headroom:\n";
        o << "  " << m.out->ref << ": VDS = V(" << m.nmid
          << ") >= VGS(" << m.ref->ref << ") - Vthn\n";
        o << "  " << m.out_cas->ref << ": VDS = V(" << m.nout << ") - V("
          << m.nmid << ") >= VGS(" << m.ref_cas->ref << ") - Vthn\n";
        o << "  output headroom: V(" << m.nout
          << ") >= Vov(" << m.out->ref << ") + Vov(" << m.out_cas->ref
          << ")\n";
        o << "  Rout ~= gm(" << m.out_cas->ref << ")*ro("
          << m.out_cas->ref << ")*ro(" << m.out->ref << ")\n";
    }
    o << "\nAssumptions: all devices are in saturation. These are the\n"
         "back-of-the-envelope design equations.\n";
    return o.str();
}

// LaTeX twin of the hand report, for the Math tab. The report tab carries the
// derivation in prose/ASCII; the Math tab must not be a single "see the report"
// placeholder when the whole point is to read the bias equations.
std::string hd_hand_dc_latex(const Circuit& c) {
    HandMirror m;
    if (!hd_detect_mirror(c, m)) return {};

    auto nm = [](const std::string& s) { return "\\mathrm{" + s + "}"; };
    auto vn = [&](const std::string& s) { return "V_{" + nm(s) + "}"; };
    auto wl = [&](const Component& d) {
        return "\\left(\\frac{W}{L}\\right)_{" + nm(d.ref) + "}";
    };
    auto ref_latex = [&]() {
        const std::string top = m.cascode && m.ref_cas
                                    ? m.ref_cas->nodes[0]
                                    : m.nref;
        if (m.ref_src->kind == Kind::R)
            return "\\frac{" + vn(m.supply) + "-" + vn(top) + "}{" +
                   nm(m.ref_src->ref) + "}";
        return "I_{" + nm(m.ref_src->ref) + "}";
    };

    std::ostringstream o;
    o << "\\text{Hand DC analysis (from the rails inward)}\n";
    o << "I_{REF}=" << ref_latex() << "\n";

    if (!m.cascode) {
        o << "\\text{Reference leg}\n";
        if (m.ref_src->kind == Kind::R)
            o << vn(m.nref) << "=V_{DD}-I_{REF}" << nm(m.ref_src->ref) << "\n";
        o << "V_{GS," << nm(m.ref->ref) << "}=" << vn(m.nref) << "\n";
        o << "I_{REF}=\\frac{1}{2}\\mu_n C_{ox}" << wl(*m.ref)
          << "\\left(V_{GS," << nm(m.ref->ref) << "}-V_{thn}\\right)^2\n";
        o << "V_{GS," << nm(m.ref->ref) << "}=V_{thn}+\\sqrt{\\frac{2I_{REF}}"
          << "{\\mu_n C_{ox}" << wl(*m.ref) << "}}\n";
        o << "\\text{Mirror}\n";
        o << "V_{GS," << nm(m.out->ref) << "}=V_{GS,"
          << nm(m.ref->ref) << "}\n";
        o << "\\frac{I_{OUT}}{I_{REF}}=\\frac{" << wl(*m.out) << "}{"
          << wl(*m.ref) << "}\n";
        o << "\\text{Output branch}\n";
        o << vn(m.nout) << "=V_{DD}-I_{OUT}" << nm(m.load->ref) << "\n";
        o << "\\text{Saturation checks}\n";
        o << "V_{DS," << nm(m.ref->ref) << "}=" << vn(m.nref)
          << "\\ge V_{GS," << nm(m.ref->ref) << "}-V_{thn}\n";
        o << "V_{DS," << nm(m.out->ref) << "}=" << vn(m.nout)
          << "\\ge V_{GS," << nm(m.ref->ref) << "}-V_{thn}\n";
    } else {
        o << "\\text{Reference stack}\n";
        o << "V_{GS," << nm(m.ref->ref) << "}="
          << vn(m.ref->nodes[0]) << "\n";
        o << "V_{GS," << nm(m.ref_cas->ref) << "}="
          << vn(m.ref_cas->nodes[0]) << "-" << vn(m.ref_cas->nodes[2])
          << "\n";
        o << "I_{REF}=\\frac{1}{2}\\mu_n C_{ox}" << wl(*m.ref)
          << "\\left(V_{GS," << nm(m.ref->ref) << "}-V_{thn}\\right)^2\n";
        o << "I_{REF}=\\frac{1}{2}\\mu_n C_{ox}" << wl(*m.ref_cas)
          << "\\left(V_{GS," << nm(m.ref_cas->ref)
          << "}-V_{thn}\\right)^2\n";
        o << vn(m.ref->nodes[0]) << "=V_{thn}+\\sqrt{\\frac{2I_{REF}}"
          << "{\\mu_n C_{ox}" << wl(*m.ref) << "}}\n";
        o << vn(m.ref_cas->nodes[0]) << "=" << vn(m.ref->nodes[0])
          << "+V_{thn}+\\sqrt{\\frac{2I_{REF}}{\\mu_n C_{ox}"
          << wl(*m.ref_cas) << "}}\n";
        o << "\\text{Output stack}\n";
        o << "\\frac{I_{OUT}}{I_{REF}}=\\frac{" << wl(*m.out) << "}{"
          << wl(*m.ref) << "}=\\frac{" << wl(*m.out_cas) << "}{"
          << wl(*m.ref_cas) << "}\n";
        o << vn(m.nout) << "=V_{DD}-I_{OUT}" << nm(m.load->ref) << "\n";
        o << "\\text{Headroom}\n";
        o << vn(m.nout) << "\\ge V_{ov," << nm(m.out->ref)
          << "}+V_{ov," << nm(m.out_cas->ref) << "}\n";
        o << "R_{out}\\approx g_{m," << nm(m.out_cas->ref) << "}r_{o,"
          << nm(m.out_cas->ref) << "}r_{o," << nm(m.out->ref) << "}\n";
    }
    o << "\\text{All devices assumed in saturation.}\n";
    return o.str();
}

} // namespace

// ---------------------------------------------------------------------------
CardResult analyze_dc(const Circuit& c, const AnalysisSpec& s) {
    CardResult cr;
    cr.kind = AnalysisKind::DC;

    // ---- Modes 1 and 2: symbolic operating point ----
    cr.title = "DC operating point (large-signal)";

    // Circuits with BJTs get the numerical rails-inward report below instead
    // of the symbolic determinant (see the comment there).
    std::vector<const Component*> bjt_comps;
    for (const auto& cc : c.comps)
        if (cc.kind == Kind::NPN || cc.kind == Kind::PNP)
            bjt_comps.push_back(&cc);

    // A recognised current mirror has a short hand derivation. Return it before
    // the symbolic MNA solve: the exact determinant is both unreadable and, for
    // a four-device cascode, can take far too long in the browser. (A circuit
    // with BJTs goes to the numerical rails-inward report instead -- the hand
    // derivation knows nothing about them.)
    if (bjt_comps.empty()) {
        const std::string hand = hd_hand_dc_report(c);
        if (!hand.empty()) {
            cr.report = hand;
            // The hand equations answer "how does it bias?", but a DC card also
            // owes the designer the actual operating point. A numeric solve is
            // cheap for a mirror and gives V(out), the branch currents and the
            // final regions without the expanded symbolic determinant.
            MosModel nm, pm;
            nm.level = 1;
            nm.vto = s.tech.vthn;
            nm.kp = s.tech.uncox;
            pm.level = 1;
            pm.pmos = true;
            pm.vto = s.tech.vthp;
            pm.kp = s.tech.upcox;
            NumericDcResult nr = solve_dc_numeric(c, nm, pm, s.tech.vdd, &s.bjt);
            if (nr.ok) {
                cr.report += "\nNumerical operating point:\n";
                for (const auto& nv : nr.node_v) {
                    if (nv.first == "0") continue;
                    cr.report += "  V(" + nv.first + ") = " +
                                 eng::format_si(nv.second, 6) + " V\n";
                    cr.values.push_back({"V(" + nv.first + ")",
                                         eng::format_si(nv.second, 6) + " V"});
                }
                for (const auto& op : nr.mos) {
                    char b[224];
                    std::snprintf(b, sizeof(b),
                                  "  %s: Vgs=%.5g Vds=%.5g Id=%.5g A "
                                  "region=%s\n",
                                  op.ref.c_str(), op.vgs, op.vds, op.id,
                                  mos_region_name(op.region));
                    cr.report += b;
                    cr.values.push_back({"I(" + op.ref + ")",
                                         eng::format_si(op.id, 6) + " A"});
                    cr.values.push_back({"region(" + op.ref + ")",
                                         mos_region_name(op.region)});
                }
            } else {
                cr.report += "\nNumerical operating point unavailable (" +
                             nr.error + ").\n";
            }
            cr.text = "Hand DC current mirror";
            cr.summary = cr.text;
            cr.latex.clear();
            std::string lr = hd_hand_dc_latex(c);
            if (nr.ok) {
                lr += "\\text{Numerical operating point}\n";
                for (const auto& nv : nr.node_v) {
                    if (nv.first == "0") continue;
                    char b[160];
                    std::snprintf(b, sizeof(b),
                                  "V_{\\mathrm{%s}}=%.6g\\,\\mathrm{V}\n",
                                  nv.first.c_str(), nv.second);
                    lr += b;
                }
                for (const auto& op : nr.mos) {
                    char b[224];
                    std::snprintf(b, sizeof(b),
                                  "I_{\\mathrm{%s}}=%.6g\\,\\mathrm{A},\\quad "
                                  "\\text{region}=\\text{%s}\n",
                                  op.ref.c_str(), op.id,
                                  mos_region_name(op.region));
                    lr += b;
                }
            }
            cr.latex_report = lr.empty()
                ? "\\text{Hand DC equations are shown in the Report tab.}\n"
                : lr;
            return cr;
        }
    }

    // ---- BJT bias circuits: the numerical operating point, rails inward ----
    // A bias circuit's symbolic MNA solve is a linearized hybrid-pi around an
    // operating point nobody has set yet, so its node expressions are both
    // unreadable and meaningless for biasing. The designer's answer is the
    // large-signal numerical solve walked inward from the rails: the junction
    // drops and resistor drops, node by node. Both DC models get it; the
    // model switch only changes the MOSFET relations around it.
    if (!bjt_comps.empty()) {
        MosModel nm, pm;
        nm.level = 1;
        nm.vto = s.tech.vthn;
        nm.kp = s.tech.uncox;
        pm.level = 1;
        pm.pmos = true;
        pm.vto = s.tech.vthp;
        pm.kp = s.tech.upcox;
        NumericDcResult nr = solve_dc_numeric(c, nm, pm, s.tech.vdd, &s.bjt);
        if (!nr.ok) {
            cr.summary = "DC solve failed: " + nr.error;
            cr.report = cr.summary + "\n";
            return cr;
        }
        // Rail inward: VDD-side nodes first, ground last.
        std::vector<std::pair<std::string, double>> nodes;
        for (const auto& nv : nr.node_v)
            if (nv.first != "0") nodes.push_back(nv);
        std::sort(nodes.begin(), nodes.end(),
                  [](const auto& a, const auto& b) {
                      return a.second > b.second;
                  });
        std::ostringstream t, x;
        t << "DC operating point (large-signal BJT, "
          << (s.tech.dc_mode == DcMode::SquareLaw ? "square-law MOS models"
                                                 : "gm/Id MOS models")
          << ", rails inward)\n";
        t << "----------------------------------------\n";
        x << "\\mathrm{DC}\\ \\mathrm{op\\ point}\\ (\\mathrm{BJT}\\ "
             "\\mathrm{large\\text{-}signal,}\\ \\mathrm{rails}\\ "
             "\\mathrm{inward})\n";
        for (const auto& op : nr.bjt) {
            char b[224];
            std::snprintf(b, sizeof(b),
                          "  %s: Vbe=%.5g V  Vce=%.5g V  Ic=%.5g A  Ib=%.4g A"
                          "  %s\n",
                          op.ref.c_str(), op.vbe, op.vce, op.ic, op.ib,
                          op.saturated ? "SATURATED" : "active");
            t << b;
            cr.values.push_back({"I(" + op.ref + ")",
                                 eng::format_si(op.ic, 6) + " A"});
            cr.values.push_back({"Vbe(" + op.ref + ")",
                                 eng::format_si(op.vbe, 6) + " V"});
        }
        for (const auto& nv : nodes) {
            char b[160];
            std::snprintf(b, sizeof(b), "  V(%s) = %.6g V\n", nv.first.c_str(),
                          nv.second);
            t << b;
            cr.values.push_back({"V(" + nv.first + ")",
                                 eng::format_si(nv.second, 6) + " V"});
            char xb[160];
            std::snprintf(xb, sizeof(xb),
                          "V_{\\mathrm{%s}}=%.6g\\,\\mathrm{V}\n",
                          nv.first.c_str(), nv.second);
            x << xb;
        }
        cr.report = t.str();
        cr.text = "DC operating point (BJT large-signal)";
        cr.summary = cr.text;
        cr.latex_report = x.str();
        return cr;
    }

    // Mode 2 (and mode 1 with the region check on): unless "assume all in
    // saturation" is set, a numerical pre-solve decides each device's
    // operating region. The output itself stays SYMBOLIC -- the region only
    // selects which device relation is reported (the square law, the triode
    // Id = uCox*(W/L)*(Vdsat*Vds - Vds^2/2), or, for a device below
    // threshold, the numeric weak-inversion point). The gm/Id relations are
    // strong-inversion by construction (Vgs = 2*Id/gm + Vth), so a device
    // the check finds in subthreshold must be reported numerically there
    // too -- never through a negative-Vov square law.
    std::map<std::string, bool> region_sat; // ref -> saturated?
    std::map<std::string, MosRegion> region_of; // ref -> explicit region
    NumericDcResult region_nr;                  // numeric bias/region check
    bool have_region = false;      // triode/saturation marking available
    bool have_region_nr = false;   // the "Numeric region check" section prints
    std::string region_note;
    // The pre-solve answers two different questions, and only one of them is
    // a preference: the triode-or-saturation marking obeys the "assume all in
    // saturation" switch, but a device BELOW THRESHOLD makes every
    // strong-inversion relation invalid outright -- squaring a negative
    // overdrive would report a positive square-law current where the real
    // one is nanoamps. That validity guard runs unconditionally, so a
    // subthreshold device is reported from the numeric weak-inversion point
    // whichever way the switch is set.
    {
        MosModel nm, pm;
        nm.level = 1;
        nm.vto = s.tech.vthn;
        nm.kp = s.tech.uncox;
        pm.level = 1;
        pm.pmos = true;
        pm.vto = s.tech.vthp;
        pm.kp = s.tech.upcox;
        NumericDcResult nr = solve_dc_numeric(c, nm, pm, s.tech.vdd, &s.bjt);
        if (nr.ok) {
            region_nr = nr;
            have_region = !s.tech.assume_saturation;
            have_region_nr = !s.tech.assume_saturation;
            for (const auto& op : nr.mos) {
                region_of[op.ref] = op.region;
                if (!s.tech.assume_saturation) region_sat[op.ref] = op.saturated;
            }
        } else if (!s.tech.assume_saturation) {
            // Say so rather than silently treating every device as saturated:
            // with the checkbox off the user is asking for the region check,
            // and a silent fallback makes the option look inert.
            region_note = "region check unavailable (" + nr.error +
                          "): every device is reported as saturated.\n";
        }
    }

    // ---- Subthreshold present: the numeric operating point IS the answer.
    // The symbolic solve linearises every device around strong inversion, so
    // with a transistor below threshold its node expressions are invalid --
    // presenting them (even with a caveat) buries the truth under math that
    // does not apply and reads as clutter. Lead with the solved numbers
    // instead, in the same rails-inward walk the BJT report uses, and omit
    // the symbolic block entirely.
    bool any_sub = false;
    for (const auto& kv : region_of)
        if (kv.second == MosRegion::Subthreshold) { any_sub = true; break; }
    if (any_sub && region_nr.ok) {
        std::vector<std::pair<std::string, double>> nodes;
        for (const auto& nv : region_nr.node_v)
            if (nv.first != "0") nodes.push_back(nv);
        std::sort(nodes.begin(), nodes.end(),
                  [](const auto& a, const auto& b) {
                      return a.second > b.second;
                  });
        std::ostringstream t, x;
        // Back-of-the-envelope style: no section labels, no annotations on
        // the equations -- the layout (symbolic first, evaluated numbers
        // after, detail last) carries the structure, blank lines do the
        // separating. A whiteboard does not write "[network relation]"
        // next to its own KCL.
        t << "DC operating point\n";
        t << "----------------------------------------\n";
        x << "\\text{DC operating point}\n";

        // The presentation solve: every MOSFET stamped as an ideal current
        // source I(<ref>), so each node voltage comes out linear in the
        // device currents -- the KCL skeleton that turns V(out) into
        // VDD - I(M1)*RD instead of a collapsed fraction.
        bool have_net = false;
        DcSolution net;
        try {
            net = solve_dc(c, s.tech);
        } catch (const std::exception&) {
            // singular or unsolvable: fall back to the numeric point alone
        }
        have_net = net.have_td;

        // The card's output node, when the selection names one ("V(name)").
        std::string out_node;
        {
            const std::string& o = s.output;
            if (o.size() > 3 && o[0] == 'V' && o[1] == '(' && o.back() == ')'
                && o.find('-') == std::string::npos)
                out_node = o.substr(2, o.size() - 3);
        }

        // --- the equations: this is a symbolic analyzer -------------------
        // --- symbolic: node voltages, then the device laws ----------------
        // Every node whose voltage the network actually determines (a
        // relation reading V(n) = <one source symbol> states nothing and is
        // left out), expressed linearly in the device currents; then each
        // subthreshold device's law with I0 STILL A SYMBOL. Numbers belong
        // after the regions, never mixed into the derivation.
        t << "\n";
        if (have_net) {
            for (const auto& kv : net.node_v_td) {
                if (GiNaC::is_a<GiNaC::symbol>(kv.second)) continue;
                t << "  V(" << kv.first << ") = " << pretty(kv.second)
                  << "\n";
                x << "V_{\\mathrm{" << kv.first << "}}="
                  << to_latex(kv.second) << "\n";
            }
        } else {
            t << "  (network relations unavailable: the presentation solve "
                 "is singular for this topology)\n";
            x << "\\text{(network relations unavailable: singular "
                 "presentation solve)}\n";
        }
        for (const auto& op : region_nr.mos) {
            if (op.region != MosRegion::Subthreshold) continue;
            const Component* mc = c.find(op.ref);
            const bool pmos = mc && mc->kind == Kind::PMOS;
            const std::string th = pmos ? "Vthp" : "Vthn";
            t << "  " << op.ref << ": I(" << op.ref
              << ") = I0*exp((Vgs - " << th
              << ")/(n*Vt))*(1 - exp(-Vds/Vt))\n"
              << "      I0 = uCox*(W/L)*(" << op.ref << ")*(n*Vt)^2\n";
            x << "\\text{" << op.ref << ": }I(" << op.ref
              << ")=I_0\\,e^{(V_{GS}-" << th
              << ")/(nV_t)}\\left(1-e^{-V_{DS}/V_t}\\right)"
              << ",\\quad I_0=\\mu C_{ox}(W/L)_{\\mathrm{" << op.ref
              << "}}(nV_t)^2\n";
        }

        // --- regions of operation ------------------------------------------
        t << "\n";
        for (const auto& op : region_nr.mos) {
            t << "  " << op.ref << ": " << mos_region_name(op.region)
              << "\n";
            x << "\\text{" << op.ref << ": }\\text{"
              << mos_region_name(op.region) << "}\n";
        }
        for (const auto& op : region_nr.bjt) {
            t << "  " << op.ref << ": "
              << (op.saturated ? "saturated" : "active") << "\n";
            x << "\\text{" << op.ref << ": }\\text{"
              << (op.saturated ? "saturated" : "active") << "}\n";
        }

        // --- numeric: I0 evaluated first, then every quantity --------------
        t << "\n";
        for (const auto& op : region_nr.mos) {
            if (op.region != MosRegion::Subthreshold) continue;
            const Component* mc = c.find(op.ref);
            const bool pmos = mc && mc->kind == Kind::PMOS;
            double wl = 1.0;
            if (mc) {
                const double w = mc->param_estimate("W");
                const double l = mc->param_estimate("L");
                if (l > 0.0) wl = w / l;
            }
            const double kp = pmos ? s.tech.upcox : s.tech.uncox;
            const double nvt = 1.35 * 0.025852; // n ~ 1.35, kT/q ~ 25.85 mV
            const double i0 = kp * wl * nvt * nvt;
            char ib[96];
            std::snprintf(ib, sizeof(ib), "  I0(%s) = %.5g A\n",
                          op.ref.c_str(), i0);
            t << ib;
            cr.values.push_back({"I0(" + op.ref + ")",
                                 eng::format_si(i0, 6) + " A"});
            x << "I_0(\\mathrm{" << op.ref << "})=" << sci_latex(i0)
              << "\\;\\mathrm{A}\n";
        }
        for (const auto& op : region_nr.mos) {
            char b[128];
            std::snprintf(b, sizeof(b), "  I(%s) = %.5g A\n",
                          op.ref.c_str(), op.id);
            t << b;
            cr.values.push_back({"I(" + op.ref + ")",
                                 eng::format_si(op.id, 6) + " A"});
            x << "I_{\\mathrm{" << op.ref << "}}=" << sci_latex(op.id)
              << "\\;\\mathrm{A}\n";
        }
        for (const auto& op : region_nr.bjt) {
            char b[128];
            std::snprintf(b, sizeof(b), "  I(%s) = %.5g A\n",
                          op.ref.c_str(), op.ic);
            t << b;
            cr.values.push_back({"I(" + op.ref + ")",
                                 eng::format_si(op.ic, 6) + " A"});
            x << "I_{\\mathrm{" << op.ref << "}}=" << sci_latex(op.ic)
              << "\\;\\mathrm{A}\\;(I_C)\n";
        }
        double out_v = 0.0;
        bool have_out_v = false;
        for (const auto& nv : nodes)
            if (nv.first == out_node) { out_v = nv.second; have_out_v = true; }
        if (have_out_v) {
            char b[128];
            std::snprintf(b, sizeof(b), "  V(%s) = %.5g V\n",
                          out_node.c_str(), out_v);
            t << b;
            cr.values.push_back({"V(" + out_node + ")",
                                 eng::format_si(out_v, 6) + " V"});
            x << "V_{\\mathrm{" << out_node << "}}=" << sci_latex(out_v)
              << "\\;\\mathrm{V}\n";
        }

        // --- the full numeric operating point ------------------------------
        // The closure table: every node rails-inward and every device. This
        // is detail, not the headline; it comes last, unlabelled.
        t << "\n";
        for (const auto& nv : nodes) {
            t << "  V(" << nv.first << ") = " << eng::format_si(nv.second, 6)
              << " V\n";
            if (nv.first == out_node) continue; // already in the headline
            cr.values.push_back({"V(" + nv.first + ")",
                                 eng::format_si(nv.second, 6) + " V"});
            x << "V_{\\mathrm{" << nv.first << "}}=" << sci_latex(nv.second)
              << "\\;\\mathrm{V}\n";
        }
        if (!region_nr.mos.empty() || !region_nr.bjt.empty()) {
            t << "\n";
        }
        for (const auto& op : region_nr.mos) {
            char b[256];
            std::snprintf(b, sizeof(b),
                          "  %s: Vgs=%.5g Vds=%.5g Id=%.5g A region=%s\n",
                          op.ref.c_str(), op.vgs, op.vds, op.id,
                          mos_region_name(op.region));
            t << b;
            x << "\\text{" << op.ref << ": }V_{GS}=" << sci_latex(op.vgs)
              << ",\\ V_{DS}=" << sci_latex(op.vds)
              << ",\\ I_D=" << sci_latex(op.id)
              << "\\;\\mathrm{A},\\;\\text{region}=\\text{"
              << mos_region_name(op.region) << "}\n";
        }
        for (const auto& op : region_nr.bjt) {
            char b[256];
            std::snprintf(b, sizeof(b),
                          "  %s: Vbe=%.5g V  Vce=%.5g V  Ic=%.5g A  "
                          "Ib=%.4g A  %s\n",
                          op.ref.c_str(), op.vbe, op.vce, op.ic, op.ib,
                          op.saturated ? "SATURATED" : "active");
            t << b;
            x << "\\text{" << op.ref << ": }V_{BE}=" << sci_latex(op.vbe)
              << ",\\ V_{CE}=" << sci_latex(op.vce)
              << ",\\ I_C=" << sci_latex(op.ic)
              << "\\;\\mathrm{A},\\;\\text{"
              << (op.saturated ? "saturated" : "active") << "}\n";
        }

        std::string summary;
        for (const auto& kv : cr.values) {
            if (!summary.empty()) summary += ",   ";
            summary += kv.first + " = " + kv.second;
        }
        cr.summary = summary.empty() ? "(no nodes)" : summary;
        cr.report = t.str();
        cr.text = cr.summary;
        cr.latex.clear();
        cr.latex_report = x.str();
        return cr;
    }

    DcSolution dc;
    try {
        dc = solve_dc(c, s.tech);
    } catch (const std::exception& e) {
        cr.summary = std::string("DC solve failed: ") + e.what();
        cr.report = cr.summary + "\n";
        return cr;
    }

    ParamTable& pt = dc.params;

    // If the numeric region solve did not converge, judge the region from the
    // *symbolic* operating point instead: Vds against Vov at the parameter
    // estimates. This is the same post-hoc rule mode 1 already uses, and it is
    // all the numeric solve was ever needed for -- a device with Vds = 0 and a
    // large Vgs is in triode whatever the exact numbers, so an unconverged
    // numeric solve must not make "assume all in saturation" inert.
    if (s.tech.dc_mode == DcMode::SquareLaw && !s.tech.assume_saturation &&
        !have_region) {
        for (const auto& ref : dc.mosfets) {
            const Component* mc = c.find(ref);
            const bool pmos = mc && mc->kind == Kind::PMOS;
            double vds_n = eval_complex(dc.vds[ref], pt, 0.0).real();
            double vov_n = eval_complex(dc.vov[ref], pt, 0.0).real();
            if (!std::isfinite(vds_n) || !std::isfinite(vov_n)) continue;
            const bool subthreshold =
                pmos ? (vov_n >= 0.0) : (vov_n <= 0.0);
            region_sat[ref] = !subthreshold &&
                              (pmos ? (vds_n <= vov_n) : (vds_n >= vov_n));
            region_of[ref] = subthreshold
                                 ? MosRegion::Subthreshold
                                 : region_sat[ref] ? MosRegion::Saturation
                                                   : MosRegion::Triode;
            have_region = true;
        }
        if (have_region)
            region_note = "region check: numeric solve unavailable, regions "
                          "judged from the symbolic operating point.\n";
    }
    // A subthreshold device makes the strong-inversion symbolic expressions
    // meaningless for it; say so once, near the top of the report. Scanned
    // unconditionally: the validity guard runs even with "assume all in
    // saturation" set.
    for (const auto& kv : region_of)
        if (kv.second == MosRegion::Subthreshold) {
            region_note +=
                "subthreshold device(s): symbolic node expressions assume "
                "strong inversion; those devices are reported from the "
                "numeric operating point below.\n";
            break;
        }

    // Mode 2 with a region check: a device the check found in triode keeps its
    // KCL branch current -- the current through a cascode/mirror leg is the
    // reference current even when the device law is the triode one. Only the
    // presented *relation* and the [TRIODE] flag change (handled downstream).

    // Named device overdrives: each device's overdrive expression (e.g.
    // V1 - Vthn) mapped to a symbol Vdsat_<ref>, so the operating point reads
    // Vdsat_M1 instead of the raw difference. Only the gm/Id mode names it; the
    // square-law mode keeps (Vgs - Vth)^2 visible.
    std::vector<std::pair<ex, ex>> od_subs;
    if (s.tech.dc_mode == DcMode::GmOverId) {
        for (const auto& ref : dc.mosfets) {
            ex od = dc.vov[ref];
            if (od.is_zero()) continue;
            od_subs.push_back({od, pt.get("Vdsat_" + ref)});
        }
    }

    // Factor the additive terms of a sum without combining them back into an
    // expanded polynomial: -V1*gm*R1 + Vth*gm*R1 -> -gm*R1*(V1 - Vth). GiNaC's
    // factor() throws on a non-polynomial (a sqrt/radical): fall back then.
    auto factor_terms = [](const ex& x) -> ex {
        if (GiNaC::is_a<GiNaC::add>(x)) {
            ex sum = 0;
            for (size_t i = 0; i < x.nops(); ++i)
                try {
                    sum += GiNaC::factor(x.op(i));
                } catch (const std::exception&) {
                    sum += x.op(i);
                }
            return sum;
        }
        try {
            return GiNaC::factor(x);
        } catch (const std::exception&) {
            return x;
        }
    };

    // True when an expression contains a factored square, pow(add(...), k>=2),
    // e.g. (Vgs - Vth)^2: the low-entropy form we want to prefer over an
    // expanded polynomial.
    std::function<bool(const ex&)> factored_square = [&](const ex& e) -> bool {
        if (GiNaC::is_a<GiNaC::power>(e)) {
            const ex& b = e.op(0);
            const ex& p = e.op(1);
            if (GiNaC::is_a<GiNaC::add>(b) && GiNaC::is_a<GiNaC::numeric>(p) &&
                GiNaC::ex_to<GiNaC::numeric>(p).is_integer() &&
                GiNaC::ex_to<GiNaC::numeric>(p).to_double() >= 2.0)
                return true;
        }
        for (size_t i = 0; i < e.nops(); ++i)
            if (factored_square(e.op(i))) return true;
        return false;
    };

    // Put one operating-point value into a design-readable form:
    //   1. combine over a common denominator (exact rationals, so 1/2 stays
    //      1/2, not 0.5);
    //   2. keep a *factored* structure: collect a device coefficient (gm_M1,
    //      unCox, ...) and factor each additive term, so a node voltage reads
    //      VDD - 1/2*R1*gm_M1*Vdsat_M1 rather than the expanded polynomial;
    //   3. name each device overdrive (Vdsat_<ref>);
    //   4. recover parallel structure: R1*R2/(R1+R2) -> R1||R2.
    auto dc_value = [&](ex v, bool name_od = true) -> ex {
        if (!s.prune) return v.normal();
        // Expand first: an operating-point value is usually a single fraction
        // (mul), in which case the overdrive 2*Id/gm is not a subexpression at
        // all and can never be named. Expanding splits it into a sum whose
        // terms do contain the overdrive.
        ex out = v.expand();
        // Name each device overdrive (Vdsat_<ref>) before any factoring, so
        // every use of it reads as the named symbol. Substituting only inside
        // the per-coefficient candidates left a node voltage in the raw
        // 2*Id/gm form whenever that candidate did not win on length.
        if (name_od) {
            for (const auto& sub : od_subs) {
                if (out.has(sub.first))
                    out = out.subs(sub.first == sub.second);
                else if (out.has(-sub.first))
                    out = out.subs((-sub.first) == (-sub.second));
            }
        }
        out = out.normal();
        ex num = out.numer().expand();
        ex den = out.denom().expand();
        // GiNaC's factor()/collect() can explode on a large multivariate
        // polynomial (e.g. once channel-length modulation adds the ro terms), so
        // only run the factoring pass when both parts are small.
        const bool small = num.nops() <= 20 && den.nops() <= 20;
        if (small) {
            try {
                if (!is_a<GiNaC::numeric>(num)) num = GiNaC::factor(num);
                if (!is_a<GiNaC::numeric>(den)) den = GiNaC::factor(den);
            } catch (const std::exception&) {
                // Non-polynomial (a radical): keep the expanded form.
            }
        }
        ex best = (num / den).normal();
        // Prefer a factored presentation when it prints shorter: collect by
        // each device coefficient and factor the additive terms (so a node
        // voltage reads VDD - 1/2*R1*gm_M1*Vdsat_M1 or ...*(Vgs - Vth)^2 rather
        // than the expanded polynomial).
        for (const auto& kv : pt.syms) {
            if (!small) break;
            const ex& sym = kv.second;
            if (!num.has(sym)) continue;
            ex ratio2;
            try {
                ex cand = factor_terms(num.collect(sym));
                ratio2 = cand / den;
            } catch (const std::exception&) {
                continue;
            }
            std::string rs = pretty(ratio2), bs = pretty(best);
            bool better = rs.size() < bs.size() ||
                          (factored_square(ratio2) && !factored_square(best));
            if (better) best = ratio2;
        }
        // Recover R1||R2 only when it makes the expression shorter (to_parallel
        // re-expands, which would otherwise undo the factored form above).
        ex parred = to_parallel(best);
        if (!parred.is_equal(best) && pretty(parred).size() <= pretty(best).size())
            return parred;
        return best;
    };

    // ---- saturation check (Mode 1) ---------------------------------------
    // Mode 1 solves Vgs = 2*Id/gm + Vth, so a device can land in triode. Rather
    // than aborting (which hid the whole operating point), flag each triode
    // device in the report so V(n1), Vdsat, ... stay visible.
    std::map<std::string, bool> triode1;
    if (s.tech.dc_mode == DcMode::GmOverId) {
        for (const auto& ref : dc.mosfets) {
            const Component* mc = c.find(ref);
            const bool pmos = mc && mc->kind == Kind::PMOS;
            double vds_n = eval_complex(dc.vds[ref], pt, 0.0).real();
            double vov_n = eval_complex(dc.vov[ref], pt, 0.0).real();
            if (!std::isfinite(vds_n) || !std::isfinite(vov_n)) continue;
            bool saturated = pmos ? (vds_n <= vov_n) : (vds_n >= vov_n);
            triode1[ref] = !saturated;
        }
    }

    // ---- report every node voltage, plus each device's operating point ------
    std::vector<ex> latex_vals;
    std::vector<std::string> latex_names;

    std::vector<std::string> node_names;
    // The device-parameter solve: node voltages in terms of the device
    // overdrives (Vdsat_M<ref>), the sources and the component values.
    const std::map<std::string, ex>& node_v = dc.node_v;
    for (const auto& kv : node_v) node_names.push_back(kv.first);
    std::sort(node_names.begin(), node_names.end());
    for (const auto& nd : node_names) {
        ex vp = dc_value(node_v.at(nd));
        cr.values.push_back({"V(" + nd + ")", dc_order(pretty(vp))});
        latex_vals.push_back(vp);
        latex_names.push_back("V(" + nd + ")");
    }
    for (const auto& ref : dc.mosfets) {
        ex id = dc_value(dc.id[ref]);
        // A device below threshold has no strong-inversion current: the
        // symbolic (Vgs - Vth)^2 / gm*Vov forms are meaningless there (the
        // square law even goes positive when squared), so the values list
        // carries the numeric weak-inversion current from the region check.
        auto rsit = region_of.find(ref);
        if (rsit != region_of.end() && rsit->second == MosRegion::Subthreshold) {
            for (const auto& nop : region_nr.mos)
                if (nop.ref == ref) { id = ex(nop.id); break; }
        }
        cr.values.push_back({"I(" + ref + ")", dc_order(pretty(id))});
        latex_vals.push_back(id);
        latex_names.push_back("I(" + ref + ")");
    }

    std::string summary;
    for (const auto& kv : cr.values) {
        if (!summary.empty()) summary += ",   ";
        summary += kv.first + " = " + kv.second;
    }
    cr.summary = summary.empty() ? "(no nodes)" : summary;

    // The Math tab shows `latex_report` (one line per value, mirroring the
    // text). There is no single "headline" expression for a multi-value
    // operating point, so leave `latex` empty rather than emit an aligned
    // block the renderer cannot lay out cleanly.
    cr.latex.clear();

    // The Math tab is a SECOND RENDERING OF THIS SAME OUTPUT, not a second
    // analysis: every section below appends its text form to `rep` and its
    // LaTeX form to `lr` together, so the two tabs cannot tell different
    // stories. Descriptive prose (the mode header) lives in the Report only;
    // every quantitative claim -- values, device points, regions, relations,
    // caveats -- lives in both.
    std::string rep = "DC analysis -- large-signal operating point\n";
    std::ostringstream lr;
    if (s.tech.dc_mode == DcMode::SquareLaw) {
        rep += "square-law mode: Id = 1/2*uCox*(W/L)*(Vgs - Vth)^2, saturation "
               "assumed\n";
        rep += "Vth is Vthn for an NMOS, Vthp for a PMOS; W/L are symbolic "
               "(mirror-aware)\n";
    } else {
        rep += "gm/Id mode: Vgs = 2*Id/gm + Vth, saturation assumed\n";
        rep += "Vth is Vthn for an NMOS, Vthp for a PMOS; Vdsat = 2*Id/gm\n";
    }
    rep += "pruning threshold = " + std::to_string(int(s.threshold_db)) + " dB\n";
    if (!region_note.empty()) {
        rep += region_note;
        std::string flat = region_note;
        while (!flat.empty() && (flat.back() == '\n' || flat.back() == ' '))
            flat.pop_back();
        lr << "\\text{" << flat << "}\n";
    }
    SimpleEqs simple = dc_simple_device_equations(c, s, &region_of);
    if (!simple.text.empty()) {
        rep += "\n" + simple.text;
        lr << simple.latex;
    }
    rep += "----------------------------------------\n";
    lr << "\\text{DC operating point (large-signal)}\n";
    // One loop feeds both tabs from the same pair of lists (built in lockstep
    // above, including the numeric substitution for subthreshold currents).
    for (size_t i = 0; i < cr.values.size() && i < latex_vals.size(); ++i) {
        rep += "  " + cr.values[i].first + " = " + cr.values[i].second + "\n";
        lr << "\\mathrm{" << latex_names[i] << "} = "
           << to_latex(latex_vals[i]) << "\n";
    }
    if (!dc.mosfets.empty()) {
        rep += "\nDevice operating points:\n";
        lr << "\\text{Device operating points}\n";
        for (const auto& ref : dc.mosfets) {
            const Component* mc = c.find(ref);
            const char* th = (mc && mc->kind == Kind::PMOS) ? "Vthp" : "Vthn";
            // Region: prefer the numeric region check (mode 2); otherwise fall
            // back to evaluating the symbolic operating point.
            bool in_triode = false;
            bool have_dev_region = false;
            MosRegion region = MosRegion::Saturation;
            if (s.tech.dc_mode == DcMode::GmOverId) {
                auto it = triode1.find(ref);
                if (it != triode1.end()) {
                    in_triode = it->second;
                    region = in_triode ? MosRegion::Triode
                                       : MosRegion::Saturation;
                    have_dev_region = true;
                }
            }
            if (have_region || !region_of.empty()) {
                auto it = region_of.find(ref);
                if (it != region_of.end()) {
                    if (it->second == MosRegion::Subthreshold) {
                        // Validity guard: below threshold the strong-inversion
                        // relation is invalid whatever the assume-sat switch
                        // says; the device line and its current come from the
                        // numeric weak-inversion point instead.
                        region = MosRegion::Subthreshold;
                        have_dev_region = true;
                    } else if (have_region) {
                        region = it->second;
                        in_triode = region == MosRegion::Triode;
                        have_dev_region = true;
                    }
                }
            }
            const char* region_mark = !have_dev_region
                                          ? ""
                                          : region == MosRegion::Triode
                                                ? "   [TRIODE]"
                                                : region == MosRegion::Subthreshold
                                                      ? "   [SUBTHRESHOLD]"
                                                      : "";
            const bool sq = (s.tech.dc_mode == DcMode::SquareLaw);
            // A subthreshold device is reported from the numeric operating
            // point: below threshold the strong-inversion symbolic lines are
            // meaningless (a negative Vov squared still reads as a positive
            // square-law current), so the device row and its relation come
            // from the weak-inversion solution instead.
            const MosOpPoint* subop = nullptr;
            if (region == MosRegion::Subthreshold) {
                for (const auto& nop : region_nr.mos)
                    if (nop.ref == ref) { subop = &nop; break; }
            }
            if (subop) {
                char b[256];
                std::snprintf(b, sizeof(b),
                              "  %s: Vgs=%.5g Vds=%.5g Id=%.5g A "
                              "region=subthreshold   [SUBTHRESHOLD] "
                              "(numeric operating point)\n",
                              ref.c_str(), subop->vgs, subop->vds, subop->id);
                rep += b;
                lr << "\\text{" << ref << ": }V_{GS}=" << subop->vgs
                   << ",\\ V_{DS}=" << subop->vds
                   << ",\\ I_D=" << subop->id
                   << "\\;\\mathrm{A},\\;\\text{region=subthreshold}"
                      "\\;\\text{[numeric operating point]}\n";
                double wl = 1.0;
                if (mc) {
                    const double w = mc->param_estimate("W");
                    const double l = mc->param_estimate("L");
                    if (l > 0.0) wl = w / l;
                }
                const double kp = (mc && mc->kind == Kind::PMOS) ? s.tech.upcox
                                                                 : s.tech.uncox;
                // n ~ 1.35, kT/q ~ 25.85 mV at 300 K (the same constants the
                // numeric weak-inversion branch of eval_mos uses).
                const double nvt = 1.35 * 0.025852;
                const double i0 = kp * wl * nvt * nvt;
                rep += "      relation: Id = I0*exp((Vgs - " + std::string(th) +
                       ")/(n*Vt))*(1 - exp(-Vds/Vt)), I0 = uCox*(W/L)*(n*Vt)^2 = " +
                       eng::format_si(i0, 3) + " A\n";
                lr << "\\text{relation: }I_D=I_0\\,e^{(V_{GS}-" << th
                   << ")/(nV_t)}\\left(1-e^{-V_{DS}/V_t}\\right)"
                   << ",\\ I_0=\\mu C_{ox}(W/L)(nV_t)^2=" << sci_latex(i0)
                   << "\\;\\mathrm{A}\\;\\text{[weak inversion]}\n";
            } else {
                rep += "  " + ref + ": Vgs = " + pretty(dc_value(dc.vgs[ref])) +
                       ", Vds = " + pretty(dc_value(dc.vds[ref])) +
                       (sq ? ", Vov = " : ", Vdsat = ") +
                       pretty(dc_value(dc.vov[ref], false)) +
                       ", Id = " + pretty(dc_value(dc.id[ref])) + " region=" +
                       mos_region_name(region) + region_mark + "\n";
                lr << "\\text{" << ref << ": }V_{GS}="
                   << to_latex(dc_value(dc.vgs[ref]))
                   << ",\\ V_{DS}=" << to_latex(dc_value(dc.vds[ref]))
                   << ",\\ " << (sq ? "V_{ov}" : "V_{dsat}") << "="
                   << to_latex(dc_value(dc.vov[ref], false))
                   << ",\\ I_D=" << to_latex(dc_value(dc.id[ref]));
                if (have_dev_region)
                    lr << ",\\ \\text{region}=\\text{" << mos_region_name(region)
                       << "}";
                 lr << "\\;\\text{(symbolic operating point)}\n";
                if (region == MosRegion::Subthreshold) {
                    rep += std::string("      relation: Id = uCox*(W/L)*(n*Vt)^2 * "
                                       "exp((Vgs - ") +
                           th + ")/(n*Vt)) * (1 - exp(-Vds/Vt))\n";
                } else if (s.tech.dc_mode == DcMode::SquareLaw) {
                    if (in_triode)
                        rep += std::string("      relation: Id = uCox*(W/L)*((Vgs - ") +
                               th + ")*Vds - Vds^2/2)\n";
                    else
                        rep += std::string("      relation: Id = 1/2*uCox*(W/L)*(Vgs - ") +
                               th + ")^2" +
                               (s.tech.include_clm ? "*(1 + lambda*Vds)" : "") +
                               "\n";
                } else {
                    rep += std::string("      relation: Vdsat_") + ref + " = 2*Id_" +
                           ref + "/gm_" + ref + " = Vgs - " + th;
                    if (s.tech.include_clm)
                        rep += ", lambda_" + ref + " = 1/(ro_" + ref + "*Id_" + ref +
                               ")";
                    rep += "\n";
                }
                // Relation mirrors so the Math tab carries the same
                // relations as the Report tab's device section.
                if (region == MosRegion::Subthreshold) {
                    lr << "\\text{relation: }I_D=uCox(W/L)(nV_t)^2"
                       << "\\,e^{(V_{GS}-" << th << ")/(nV_t)}"
                       << "\\left(1-e^{-V_{DS}/V_t}\\right)\n";
                } else if (sq) {
                    if (in_triode)
                        lr << "\\text{relation: }I_D=uCox(W/L)"
                           << "\\left((V_{GS}-" << th << ")V}_{DS}"
                           << "-V_{DS}^2/2\\right)\n";
                    else
                        lr << "\\text{relation: }I_D=\\frac{1}{2}uCox(W/L)"
                           << "\\left(V_{GS}-" << th << "\\right)^2"
                           << (s.tech.include_clm ? "(1+\\lambda V_{DS})" : "")
                           << "\n";
                } else {
                    lr << "\\text{relation: }V_{dsat," << ref << "}=2ID_"
                       << ref << "/gm_" << ref << "=V}_{GS}-" << th;
                    if (s.tech.include_clm)
                        lr << ",\\ \\lambda_" << ref
                           << "=1/(ro_" << ref << "*ID_" << ref << ")";
                    lr << "\n";
                }
            }
        }
    }
    if (have_region_nr && !region_nr.mos.empty()) {
        rep += "\nNumeric region check (uCox, W/L; actual bias):\n";
        lr << "\\text{Numeric region check (uCox, W/L; actual bias)}\n";
        for (const auto& op : region_nr.mos) {
            char b[192];
            std::snprintf(b, sizeof(b),
                          "  %s: Vgs=%.5g Vds=%.5g Id=%.5g A region=%s\n",
                          op.ref.c_str(), op.vgs, op.vds, op.id,
                          mos_region_name(op.region));
            rep += b;
            lr << "\\text{" << op.ref << ": }V_{GS}=" << op.vgs
               << ",\\ V_{DS}=" << op.vds << ",\\ I_D=" << op.id
               << "\\;\\mathrm{A},\\;\\text{region}="
               << mos_region_name(op.region) << "\n";
        }
    }
    cr.report = rep;
    cr.text = cr.summary;
    cr.latex_report = lr.str();
    return cr;
}

// ---------------------------------------------------------------------------
// PSR / PSRR: excitation = the supply rail (VDD); PSR = H(VDD->out),
// PSRR = H(Vin->out) / H(VDD->out).
// ---------------------------------------------------------------------------
CardResult analyze_psrr(const Circuit& c, const AnalysisSpec& s) {
    // PSR: drive the supply. The Kind::VDD symbol now stamps as an ideal
    // voltage source from VDD to ground, so the supply rail IS the input.
    // Drive it by re-pointing the analysis input at "VDD" (the supply net)
    // and running H(s) the same way as for any other source.
    bool has_vdd = false;
    for (const auto& cc : c.comps) {
        if (cc.kind == Kind::VDD) has_vdd = true;
        for (const auto& n : cc.nodes)
            if (n == "VDD") has_vdd = true;
    }

    CardResult cr;
    cr.kind = AnalysisKind::PSRR;
    cr.title = "PSR / PSRR";
    if (!has_vdd) {
        cr.summary = "no VDD rail in this circuit (place a VDD symbol)";
        cr.report = cr.summary + "\n";
        return cr;
    }

    // Signal path: H_sig = Vout/Vin (input = user-selected source). The same
    // return-ratio front end used by H(s) keeps this factored when a feedback
    // loop is present; otherwise raw_tf falls back to the direct MNA solve.
    auto tf_for = [&](const std::string& in) {
        return raw_tf(c, in, s.output);
    };
    RawTF sig = tf_for(s.input_ref);

    // Supply path: drive the VDD rail directly. VDD stamps as an ideal V
    // source so the rail is the input -- no test source needed (and adding
    // one would over-constrain the MNA). Use the VDD symbol's own ref as
    // the input so the engine treats it as the excitation.
    std::string vdd_ref;
    for (const auto& cc : c.comps) {
        if (cc.kind == Kind::VDD) { vdd_ref = cc.ref; break; }
    }
    if (vdd_ref.empty()) vdd_ref = "VDD";
    RawTF psr = tf_for(vdd_ref);

    ex s_sym = sig.params.get("s");
    ex Hsig = (sig.num / sig.den).normal();
    ex Hpsr = (psr.num / psr.den).normal();
    ex psrr;
    bool psrr_ok = true;
    if (Hpsr.is_zero()) {
        psrr = ex(0);
        psrr_ok = false;
    } else {
        psrr = (Hsig / Hpsr).normal();
    }

    PruneOptions o = opts_of(s);
    // Prune the two transfers separately, then form PSRR as their ratio of
    // factored forms. Pruning Hsig/Hpsr directly expands a large rational
    // expression and can spend minutes in symbolic normalization.
    Pruned sig_p = prune_low_entropy(sig.num, sig.den, sig.params, o);
    Pruned psr_p = prune_low_entropy(psr.num, psr.den, psr.params, o);
    Pruned psrr_p;
    if (psrr_ok) {
        psrr_p.gain = (sig_p.gain / psr_p.gain).normal();
        psrr_p.num_factors = sig_p.num_factors;
        psrr_p.num_factors.insert(psrr_p.num_factors.end(),
                                  psr_p.den_factors.begin(),
                                  psr_p.den_factors.end());
        psrr_p.den_factors = psr_p.num_factors;
        psrr_p.den_factors.insert(psrr_p.den_factors.end(),
                                  sig_p.den_factors.begin(),
                                  sig_p.den_factors.end());
        psrr_p.gain = to_parallel(psrr_p.gain);
        for (auto& f : psrr_p.num_factors) {
            f.expr = to_parallel(f.expr);
            f.text = pretty(f.expr);
        }
        for (auto& f : psrr_p.den_factors) {
            f.expr = to_parallel(f.expr);
            f.text = pretty(f.expr);
        }
        ex num = psrr_p.gain;
        for (const auto& f : psrr_p.num_factors) num *= f.expr;
        ex den = ex(1);
        for (const auto& f : psrr_p.den_factors) den *= f.expr;
        psrr_p.num_poly = num;
        psrr_p.den_poly = den;
        psrr_p.text = pretty_ratio(num, den, s_sym);
        psrr_p.latex = "H(s) = " + to_latex(num / den);
    }
    if (psrr_p.text.empty()) psrr_p.text = "0 (no supply coupling)";

    std::string rep = "PSR / PSRR analysis\n";
    rep += "input: " + s.input_ref + "   supply: " + vdd_ref + "\n";
    rep += "----------------------------------------\n";
    rep += "PSR  = H(VDD -> out)  = " + psr_p.text + "\n";
    rep += "PSRR = H(Vin -> out) / H(VDD -> out) = " + psrr_p.text + "\n";

    cr.text = "PSR = " + psr_p.text + " ;  PSRR = " + psrr_p.text;
    cr.latex = "PSRR = " + latex_rhs(psrr_p.latex);
    // The LaTeX report mirrors the text report section-for-section.
    {
        std::ostringstream lr;
        lr << "PSR / PSRR:\\quad \\mathrm{input}=" << s.input_ref
           << ",\\ \\mathrm{supply}=" << vdd_ref << "\n";
        lr << "PSR:\n";
        lr << "\\mathrm{PSR} = \\frac{\\mathrm{V_{out}}}{\\mathrm{V_{DD}}} = "
           << latex_rhs(psr_p.latex) << "\n";
        lr << "PSRR:\n";
        lr << "\\mathrm{PSRR} = \\frac{\\mathrm{V_{out}/V_{in}}}"
              "{\\mathrm{V_{out}/V_{DD}}} = "
           << latex_rhs(psrr_p.latex) << "\n";
        cr.latex_report = lr.str();
    }
    cr.summary = cr.text;
    cr.report = rep;
    cr.has_transfer = true;
    {
        AnalysisResult res;
        res.label = "PSR";
        res.input_desc = "VDD";
        res.output_desc = psr.out_desc;
        res.num_raw = psr.num;
        res.den_raw = psr.den;
        res.params = psr.params;
        res.opts = o;
        res.pruned = psr_p;
        res.report = format_report(res);
        cr.transfer = res;
    }
    return cr;
}

// ---------------------------------------------------------------------------
// Differential analysis: Adm, Acm and CMRR for a differential input port.
//
// The circuit is linear, so each modal response is a linear combination of
// ordinary single-source transfers. With a 1 V differential drive (v(i+) =
// +1/2, v(i-) = -1/2) the output is the differential-mode response; with a 1 V
// common-mode drive (v(i+) = v(i-) = 1) it is the common-mode response. We
// realise each drive by adding two ideal test voltage sources (one per input
// node) to a copy of the circuit and solving once, so the input port need not
// be an existing independent source. The output may itself be a port
// ("V(out+)-V(out-)" or a single "V(out)"), which the solver already handles.
// ---------------------------------------------------------------------------
CardResult analyze_differential(const Circuit& c, const AnalysisSpec& s) {
    CardResult cr;
    cr.kind = AnalysisKind::Differential;
    cr.title = "Differential (Adm / Acm / CMRR)";

    // The port fields accept either a bare node name ("n2") or a probe
    // ("V(n2)"); strip a surrounding V(..) so both forms work.
    auto as_node = [](std::string t) {
        if (t.size() > 3 && (t[0] == 'V' || t[0] == 'v') && t[1] == '(' &&
            t.back() == ')')
            t = t.substr(2, t.size() - 3);
        return t == "GND" ? std::string("0") : t;
    };
    std::string ip = as_node(s.input_port_p), in = as_node(s.input_port_n);
    if (ip.empty() || in.empty() || ip == "0" || in == "0") {
        cr.summary = "differential analysis needs two distinct input-port nodes";
        cr.report = cr.summary + "\n";
        return cr;
    }
    // Validate the port nodes exist, so a typo is a clear error rather than a
    // silent 0 V answer (a phantom node has no connection).
    {
        std::set<std::string> nodes;
        for (const auto& cc : c.comps)
            for (const auto& n : cc.nodes)
                nodes.insert(n == "GND" ? "0" : n);
        for (const std::string& nd : {ip, in})
            if (!nodes.count(nd)) {
                std::string avail;
                for (const auto& n : nodes)
                    if (n != "0") avail += (avail.empty() ? "" : ", ") + n;
                cr.summary = "differential input port node '" + nd +
                             "' does not exist. Existing nets: " +
                             (avail.empty() ? std::string("(none)") : avail);
                cr.report = cr.summary + "\n";
                return cr;
            }
    }

    // The differential response is H(i+ -> out) - H(i- -> out); the common-mode
    // response is H(i+ -> out) + H(i- -> out) (superposition: driving i+ with
    // +v and i- with -v, or both with +v). Each way of driving the port is one
    // ordinary solve.
    //
    // BOTH port nodes get a ground-referenced test source in every solve: the
    // selected input is driven at 1 V and the other source is zeroed by the
    // engine -- which grounds that port node (so it is never left floating when
    // the original bridging source, e.g. the V1 between the gates, is removed)
    // and gives the i- drive its own reference. Removing the incident
    // independent sources first avoids an ideal source in parallel with ours.
    auto port_solve = [&](const std::string& driven) -> RawTF {
        Circuit ct = c;
        std::vector<Component> keep;
        for (auto& cc : ct.comps) {
            if (is_independent_source(cc.kind)) {
                bool touches = false;
                for (const auto& n : cc.nodes)
                    if (n == ip || n == in) touches = true;
                if (touches) continue; // drop sources clamping a port node
                cc.value_text = "0";
            }
            keep.push_back(cc);
        }
        ct.comps.swap(keep);
        auto add_src = [&](const std::string& node, const char* ref) {
            Component vs;
            vs.kind = Kind::V;
            vs.ref = ref;
            vs.nodes = {node, "0"};
            vs.dc_text = "0";
            vs.ac_text = "1";
            vs.value_text = "1";
            ct.comps.push_back(vs);
        };
        add_src(ip, "__DP__");
        add_src(in, "__DN__");
        // Solve directly (no OCTC): the differential card only needs the
        // transfer polynomials, and OCTC runs a full solve per reactive element
        // -- doubling or tripling the cost for no benefit here.
        AnalysisRequest r;
        r.input_ref = driven;
        r.output = s.output;
        Solved sv = solve(ct, r);
        RawTF t;
        t.num = sv.num;
        t.den = sv.den;
        t.params = std::move(sv.params);
        t.out_desc = sv.output_desc;
        return t;
    };
    RawTF tp = port_solve("__DP__");
    RawTF tn = port_solve("__DN__");
    // The denominator is det(Y), which does NOT depend on which source drives,
    // so tp.den == tn.den and the modal responses are just numerator sums over
    // that one denominator (no degree-doubling product, no gcd):
    //     Adm = (num_p - num_n)/den,   Acm = (num_p + num_n)/(2*den).
    // The common-mode 1 -> 1/2 scale is a *denominator* factor 2 so a stray 2.0
    // never enters the symbolic numerator.
    auto combine = [&](bool common) -> RawTF {
        RawTF t;
        t.params = tp.params;
        t.out_desc = s.output;
        t.octc = tp.octc;
        t.num = common ? (tp.num + tn.num) : (tp.num - tn.num);
        t.den = common ? (2 * tp.den) : tp.den;
        return t;
    };

    RawTF dm = combine(false);
    RawTF cm = combine(true);
    // Adm = dm.num/det and Acm = cm.num/det share the denominator, so
    // CMRR = Adm/Acm = dm.num/cm.num: form the ratio directly and let the
    // pruner reduce it.
    ex CMRR_num = dm.num;
    ex CMRR_den = cm.num;
    bool cm_zero = cm.num.expand().is_zero();

    PruneOptions o = opts_of(s);
    Pruned adm_p = prune_low_entropy(dm.num, dm.den, dm.params, o);
    Pruned cm_p = prune_low_entropy(cm.num, cm.den, cm.params, o);
    Pruned cmrr_p;
    if (!cm_zero)
        cmrr_p = prune_low_entropy(CMRR_num, CMRR_den, dm.params, o);
    if (cmrr_p.text.empty())
        cmrr_p.text = cm_zero
                          ? std::string("infinite (no common-mode response)")
                          : pretty(CMRR_num / CMRR_den);

    cr.text = "Adm = " + adm_p.text + " ;  Acm = " + cm_p.text +
              " ;  CMRR = " + cmrr_p.text;
    cr.latex = "A_{dm} = " + latex_rhs(adm_p.latex);

    std::string rep = "Differential analysis\n";
    rep += "input port: " + ip + " - " + in + "   output: " + s.output + "\n";
    rep += "----------------------------------------\n";
    rep += "Adm(s)  = Vout / (v(" + ip + ") - v(" + in + ")) = " + adm_p.text + "\n";
    rep += "Acm(s)  = Vout / (common-mode drive)            = " + cm_p.text + "\n";
    rep += "CMRR(s) = Adm / Acm                             = " + cmrr_p.text + "\n";
    cr.report = rep;

    cr.latex_report = "Differential (input " + ip + " - " + in + "):\n";
    cr.latex_report += "A_{dm} = " + latex_rhs(adm_p.latex) + "\n";
    cr.latex_report += "A_{cm} = " + latex_rhs(cm_p.latex) + "\n";
    if (!cmrr_p.latex.empty())
        cr.latex_report += "\\mathrm{CMRR} = " + latex_rhs(cmrr_p.latex) + "\n";

    cr.has_transfer = true;
    {
        AnalysisResult res;
        res.label = "A_{dm}";
        res.input_desc = ip + " - " + in;
        res.output_desc = s.output;
        res.num_raw = dm.num;
        res.den_raw = dm.den;
        res.params = dm.params;
        res.opts = o;
        res.pruned = adm_p;
        res.report = format_report(res);
        cr.transfer = res;
    }
    return cr;
}

// ---------------------------------------------------------------------------
// Loop gain by the return-ratio (Rosenstark) method.
//
// We never break the loop. The reference amplifier is:
//   1. replaced by a nullor to get the asymptotic (ideal) closed-loop gain
//      H_inf -- the inputs become a virtual short;
//   2. replaced by an *independent test voltage* at its output, with its
//      control coupling opened, so the network returns the feedback factor
//      beta = v(ctrl+) - v(ctrl-) to its control port.
// The return ratio is T(s) = -A(s)*beta, where A(s) = A/(1 + s*A/(2*pi*GBW))
// is the amplifier's own single-pole gain. H_inf and T are both reported.
// ---------------------------------------------------------------------------
namespace {

struct AmpPorts {
    std::string cp, cn; // control port (cp - cn is the returned voltage)
    std::string op, on; // output port the test source drives
    bool ok = false;
    bool current_control = false; // CCCS/CCVS: control is a branch current
};

AmpPorts amp_ports(const Component& c) {
    const auto& nd = c.nodes;
    switch (c.kind) {
        case Kind::OPAMP:
            if (nd.size() >= 3) return {nd[0], nd[1], nd[2], "0", true};
            break;
        case Kind::FDOTA:
        case Kind::FDOPAMP:
            if (nd.size() >= 4) return {nd[0], nd[1], nd[2], nd[3], true};
            break;
        case Kind::NULLOR:
            // Two-port: in+ , in- , out+ , out-
            if (nd.size() >= 4) return {nd[0], nd[1], nd[2], nd[3], true};
            break;
        case Kind::AMP:
            // single-ended input to ground, output to ground
            if (nd.size() >= 2) return {nd[0], "0", nd[1], "0", true};
            break;
        case Kind::OTA:
            // in+, in-, out
            if (nd.size() >= 3) return {nd[0], nd[1], nd[2], "0", true};
            break;
        case Kind::GM:
            // in, out (both single-ended to ground)
            if (nd.size() >= 2) return {nd[0], "0", nd[1], "0", true};
            break;
        case Kind::E:
        case Kind::G:
            // control port (ctrl+, ctrl-), output port (out+, out-).
            if (nd.size() >= 4) return {nd[2], nd[3], nd[0], nd[1], true};
            break;
        case Kind::CCCS:
        case Kind::CCVS:
            // current control is the current through the shorted input port.
            if (nd.size() >= 4) return {nd[0], nd[1], nd[2], nd[3], true, true};
            break;
        case Kind::NMOS:
        case Kind::PMOS:
            // Control port is gate-source; output port is drain-source. Using
            // drain-ground breaks as soon as the source is not at AC ground
            // (a cascode / source follower / output stage).
            if (nd.size() >= 3) return {nd[1], nd[2], nd[0], nd[2], true};
            break;
        case Kind::NPN:
        case Kind::PNP:
            if (nd.size() >= 3) return {nd[1], nd[2], nd[0], nd[2], true};
            break;
        default:
            break;
    }
    return {};
}

// ---------------------------------------------------------------------------
// Shared return-ratio pieces
// ---------------------------------------------------------------------------

std::string rr_num_text(double v) {
    std::ostringstream os;
    os << std::setprecision(17) << v;
    return os.str();
}

// Add a synthetic passive carrying a model-parameter symbol. The component
// reference is deliberately the parameter symbol itself (e.g. Cds_M1), so the
// synthesized H_inf/beta network keeps the same symbolic names as the device
// model and the low-entropy pruner can still recognise them.
void add_synth_passive(Circuit& circ, Kind kind, const std::string& ref,
                       const std::string& a, const std::string& b, double value) {
    if (ref.empty() || circ.find(ref)) return;
    Component x;
    x.kind = kind;
    x.ref = ref;
    x.nodes = {a, b};
    x.value_text = rr_num_text(value);
    circ.comps.push_back(x);
}

void add_device_parasitics(Circuit& circ, const Component& orig,
                           const AmpPorts& ports) {
    const auto& nd = orig.nodes;
    if (orig.kind == Kind::NMOS || orig.kind == Kind::PMOS) {
        if (nd.size() < 3) return;
        if (orig.param_enabled("ro"))
            add_synth_passive(circ, Kind::R, param_symbol(orig, "ro"),
                              nd[0], nd[2], orig.param_estimate("ro"));
        if (orig.param_enabled("Cgs"))
            add_synth_passive(circ, Kind::C, param_symbol(orig, "Cgs"),
                              nd[1], nd[2], orig.param_estimate("Cgs"));
        if (orig.param_enabled("Cgd"))
            add_synth_passive(circ, Kind::C, param_symbol(orig, "Cgd"),
                              nd[1], nd[0], orig.param_estimate("Cgd"));
        if (orig.param_enabled("Cds"))
            add_synth_passive(circ, Kind::C, param_symbol(orig, "Cds"),
                              nd[0], nd[2], orig.param_estimate("Cds"));
        return;
    }
    if (orig.kind == Kind::NPN || orig.kind == Kind::PNP) {
        if (nd.size() < 3) return;
        if (orig.param_enabled("rpi"))
            add_synth_passive(circ, Kind::R, param_symbol(orig, "rpi"),
                              nd[1], nd[2], orig.param_estimate("rpi"));
        if (orig.param_enabled("ro"))
            add_synth_passive(circ, Kind::R, param_symbol(orig, "ro"),
                              nd[0], nd[2], orig.param_estimate("ro"));
        if (orig.param_enabled("Cpi"))
            add_synth_passive(circ, Kind::C, param_symbol(orig, "Cpi"),
                              nd[1], nd[2], orig.param_estimate("Cpi"));
        if (orig.param_enabled("Cmu"))
            add_synth_passive(circ, Kind::C, param_symbol(orig, "Cmu"),
                              nd[1], nd[0], orig.param_estimate("Cmu"));
        return;
    }
    if (orig.kind == Kind::OTA || orig.kind == Kind::FDOTA ||
        orig.kind == Kind::GM) {
        if (orig.param_enabled("Rout"))
            add_synth_passive(circ, Kind::R, param_symbol(orig, "Rout"),
                              ports.op, ports.on, orig.param_estimate("Rout"));
        if (orig.kind == Kind::FDOTA) {
            if (orig.param_enabled("Rin"))
                add_synth_passive(circ, Kind::R, param_symbol(orig, "Rin"),
                                  ports.cp, ports.cn, orig.param_estimate("Rin"));
            if (orig.param_enabled("Cin"))
                add_synth_passive(circ, Kind::C, param_symbol(orig, "Cin"),
                                  ports.cp, ports.cn, orig.param_estimate("Cin"));
            if (orig.param_enabled("Cout"))
                add_synth_passive(circ, Kind::C, param_symbol(orig, "Cout"),
                                  ports.op, ports.on, orig.param_estimate("Cout"));
        }
        return;
    }
    if (orig.kind == Kind::OPAMP || orig.kind == Kind::FDOPAMP ||
        orig.kind == Kind::AMP) {
        if (orig.param_enabled("Rin"))
            add_synth_passive(circ, Kind::R, param_symbol(orig, "Rin"),
                              ports.cp, ports.cn, orig.param_estimate("Rin"));
        if (orig.param_enabled("Cin"))
            add_synth_passive(circ, Kind::C, param_symbol(orig, "Cin"),
                              ports.cp, ports.cn, orig.param_estimate("Cin"));
        if (orig.kind == Kind::FDOPAMP &&
            orig.param_enabled("Rout"))
            add_synth_passive(circ, Kind::R, param_symbol(orig, "Rout"),
                              ports.op, ports.on, orig.param_estimate("Rout"));
        if (orig.param_enabled("Cout"))
            add_synth_passive(circ, Kind::C, param_symbol(orig, "Cout"),
                              ports.op, ports.on, orig.param_estimate("Cout"));
    }
}

Circuit nullor_reference_circuit(const Circuit& c, const std::string& ref,
                                 const AmpPorts& ports,
                                 bool include_parasitics = true) {
    Circuit ci = c;
    for (auto& cc : ci.comps) {
        if (cc.ref != ref) continue;
        Component orig = cc;
        cc.kind = Kind::NULLOR;
        cc.nodes = {ports.cp, ports.cn, ports.op, ports.on};
        cc.value_text.clear();
        cc.param_on.clear();
        cc.param_text.clear();
        cc.param_override.clear();
        cc.links.clear();
        // A reference that is itself a copy must not remain a copy of a
        // MOSFET/BJT after becoming a nullor.
        cc.mirror_ref.clear();
        if (include_parasitics) add_device_parasitics(ci, orig, ports);
        break;
    }
    // The reference has become a nullor; copies still pointing at it would make
    // resolve_mirrors reject a kind mismatch. They keep their materialised
    // parameters and become independent devices in this reduced network.
    for (auto& cc : ci.comps)
        if (cc.mirror_ref == ref) cc.mirror_ref.clear();
    return ci;
}

Circuit beta_reference_circuit(const Circuit& c, const std::string& ref,
                               const AmpPorts& ports,
                               bool include_parasitics = true) {
    Circuit ct = c;
    Component orig;
    bool found = false;
    for (size_t i = 0; i < ct.comps.size(); ++i) {
        if (ct.comps[i].ref == ref) {
            orig = ct.comps[i];
            ct.comps.erase(ct.comps.begin() + i);
            found = true;
            break;
        }
    }
    if (found && include_parasitics) add_device_parasitics(ct, orig, ports);
    for (auto& cc : ct.comps)
        if (cc.mirror_ref == ref) cc.mirror_ref.clear();
    return ct;
}

Circuit zero_gain_reference_circuit(const Circuit& c, const std::string& ref,
                                    const AmpPorts& ports) {
    Circuit c0 = c;
    for (auto& cc : c0.comps) {
        if (cc.ref != ref) continue;
        Component orig = cc;
        if (orig.kind == Kind::NMOS || orig.kind == Kind::PMOS ||
            orig.kind == Kind::NPN || orig.kind == Kind::PNP) {
            cc.param_text["gm"] = "0";
            cc.param_on["gm"] = true;
            cc.param_override.erase("gm");
        } else if (orig.kind == Kind::OPAMP || orig.kind == Kind::AMP ||
                   orig.kind == Kind::FDOPAMP) {
            Component off;
            off.kind = Kind::V;
            off.ref = ref;
            off.nodes = {ports.op, ports.on};
            off.value_text = "0";
            cc = off;
            add_device_parasitics(c0, orig, ports);
        } else {
            // OTA/GM, VCVS/VCCS, CCCS/CCVS: an explicit zero value is the
            // zero-gain limit. A zero-voltage output (E, CCVS) is a 0 V
            // branch; a zero current gain is an open output.
            cc.value_text = "0";
        }
        break;
    }
    return c0;
}

ex controlled_gain(ParamTable& pt, const Component& c) {
    switch (c.kind) {
        case Kind::NMOS:
        case Kind::PMOS:
        case Kind::NPN:
        case Kind::PNP:
            return reg_param(pt, c, "gm");
        case Kind::OTA:
        case Kind::FDOTA:
        case Kind::GM: {
            std::string name = param_symbol(c, "gm");
            ex sym = pt.get(name);
            double g = c.estimate();
            double mag = std::fabs(g);
            if (!std::isfinite(mag)) mag = 1e-3;
            pt.set(name, mag, UnitClass::Siemens);
            return (g < 0.0) ? -sym : sym;
        }
        case Kind::OPAMP:
        case Kind::FDOPAMP:
        case Kind::AMP: {
            std::string name = "A_" + c.ref;
            ex sym = pt.get(name);
            double a = c.estimate();
            double mag = std::fabs(a);
            if (!std::isfinite(mag)) mag = 1.0;
            pt.set(name, mag, UnitClass::Plain);
            return (a < 0.0) ? -sym : sym;
        }
        case Kind::E:
        case Kind::G:
        case Kind::CCCS:
        case Kind::CCVS:
            // These blocks use a numeric gain in the MNA stamp.
            return ex(c.estimate());
        default:
            break;
    }
    return ex(0);
}

bool has_reference_pole(Kind k) {
    return k == Kind::OPAMP || k == Kind::FDOPAMP || k == Kind::AMP ||
           k == Kind::OTA || k == Kind::FDOTA || k == Kind::GM;
}

bool reference_uses_current_test(const Component& c) {
    // A transconductance/current-output reference is tested with a current
    // source (its natural output quantity); a voltage-output reference with a
    // voltage source. With the matching test the return ratio is dimensionless
    // and T = -A*beta is exact for every controlled-source type.
    switch (c.kind) {
        case Kind::NMOS:
        case Kind::PMOS:
        case Kind::NPN:
        case Kind::PNP:
        case Kind::OTA:
        case Kind::FDOTA:
        case Kind::GM:
        case Kind::G:
        case Kind::CCCS:
            return true;
        default:
            return false;
    }
}

std::string reference_gain_symbol(const Component& c) {
    switch (c.kind) {
        case Kind::NMOS:
        case Kind::PMOS:
        case Kind::NPN:
        case Kind::PNP:
        case Kind::OTA:
        case Kind::FDOTA:
        case Kind::GM:
            return param_symbol(c, "gm");
        case Kind::OPAMP:
        case Kind::FDOPAMP:
        case Kind::AMP:
            return "A_" + c.ref;
        default:
            return "";
    }
}

// ---------------------------------------------------------------------------
// Signal-flow graph used to find the loop-defining controlled source.
// ---------------------------------------------------------------------------
} // namespace

CardResult analyze_loop_gain(const Circuit& c, const AnalysisSpec& s) {
    CardResult cr;
    cr.kind = AnalysisKind::LoopGain;
    cr.title = "Return ratio (loop gain)";

    const Component* ref = c.find(s.probe_ref);
    if (!ref) {
        cr.summary = "reference element '" + s.probe_ref + "' not found";
        cr.report = cr.summary + "\n";
        return cr;
    }
    AmpPorts ports = amp_ports(*ref);
    if (!ports.ok) {
        cr.summary = "reference element '" + s.probe_ref +
                     "' is not an amplifier-like device";
        cr.report = cr.summary + "\n";
        return cr;
    }

    // Compute the closed-loop H(s) before constructing any of the reduced
    // nullor/beta/H0 networks. This keeps the card's H(s) identical to the
    // ordinary transfer-function analysis and avoids carrying state from the
    // reduced solves into the presentation.
    AnalysisSpec hspec = s;
    hspec.kind = AnalysisKind::TransferFunction;
    CardResult hcl = analyze_tf(c, hspec);
    Pruned Hcl_p = hcl.transfer.pruned;
    const bool have_hcl = hcl.has_transfer;

    // Only the ideal/asymptotic solve and beta are needed for T. The actual
    // closed-loop H(s) is H_inf*T/(1+T) + H0/(1+T); solving it separately was
    // a full extra symbolic MNA solve and dominated the loop-gain runtime.
    ParamTable pt;
    ex s_ex;

    // ---- 1. H_inf: replace the amplifier with a nullor (virtual short) ----
    // The nullor is a two-port: the INPUT port (in+, in-) is the nullator and
    // the OUTPUT port (out+, out-) is the norator. Map each amplifier kind's
    // ports onto it.
    // Keep the reference's physical parasitics in the nullor and beta
    // networks. Removing them for speed made T and H_inf disagree with the
    // closed-loop transfer (e.g. Cds_M1 vanished from loop gain but remained
    // in H(s)). The fast determinant is now cheap enough to keep them.
    Circuit ci = nullor_reference_circuit(c, s.probe_ref, ports, true);
    CardResult ideal;
    try {
        ideal = analyze_tf(ci, s);
    } catch (const std::exception& e) {
        cr.summary = std::string("nullor substitution failed: ") + e.what();
        cr.report = cr.summary + "\n";
        return cr;
    }
    pt = ideal.transfer.params;
    s_ex = pt.get("s");

    // ---- 2. beta: drive the output with a test voltage, control opened ----
    Circuit ct = beta_reference_circuit(c, s.probe_ref, ports, true);
    {
        Component vt;
        vt.kind = reference_uses_current_test(*ref) ? Kind::I : Kind::V;
        vt.ref = "__TEST__";
        vt.nodes = std::vector<std::string>{ports.op, ports.on};
        vt.value_text = "1";
        ct.comps.push_back(vt);
        if (ports.current_control) {
            Component sense;
            sense.kind = Kind::V;
            sense.ref = "__SENSE__";
            sense.nodes = {ports.cp, ports.cn};
            sense.value_text = "0";
            ct.comps.push_back(sense);
        }
    }
    ex beta;
    try {
        std::string out;
        if (ports.current_control) {
            // A CCCS/CCVS control quantity is the current through its shorted
            // input port, so beta is the sense-branch current per test volt.
            out = "I(__SENSE__)";
        } else {
            // One differential probe instead of two separate MNA solves.
            auto add_node = [&](const std::string& node, bool negative) {
                if (node == "0" || node == "GND") return;
                if (!out.empty() || negative) out += negative ? "-" : "+";
                out += "V(" + node + ")";
            };
            add_node(ports.cp, false);
            add_node(ports.cn, true);
        }
        if (out.empty()) {
            beta = 0;
        } else {
            // beta is a single low-order transfer; the direct MNA solve is
            // cheaper than setting up EET probes for it.
            RawTF t = raw_tf(ct, "__TEST__", out, {});
            beta = (t.num / t.den).normal();
        }
    } catch (const std::exception& e) {
        cr.summary = std::string("return-ratio test failed: ") + e.what();
        cr.report = cr.summary + "\n";
        return cr;
    }
    // A nullor has infinite gain: the return ratio is infinite and the
    // closed-loop gain is exactly H_inf. Reporting T = -A*beta with A = 1 (the
    // generic fallback estimate) would claim a finite loop gain and a finite
    // closed-loop gain, which is wrong. There is no finite unity-gain
    // crossover to plot either, so this card has no transfer curve.
    if (ref->kind == Kind::NULLOR) {
        cr.text = "T(s) = infinite (ideal nullor)";
        cr.latex = "T(s) = \\infty";
        cr.summary = "H_inf = " + ideal.text +
                     " ;  T = infinite (ideal nullor)";
        std::string rep;
        rep += "Return-ratio / loop-gain analysis\n";
        rep += "reference amplifier: " + s.probe_ref + "\n";
        rep += "----------------------------------------\n\n";
        rep += "Asymptotic (ideal) gain:\n  H_inf(s) = " + ideal.text + "\n";
        rep += "\nForward gain with the amplifier off:\n  H_0(s) = 0\n";
        rep += "\nReturn ratio:\n"
               "  T(s) = infinite (ideal nullor: A = infinity)\n";
        rep += "\nFeedback factor:\n  beta(s) = " + pretty(beta) + "\n";
        rep += "\nClosed-loop gain:\n"
               "  H(s) = H_inf (ideal nullor: T -> infinity)\n";
        rep += "\n";
        cr.report = rep;
        std::string lrep;
        lrep += "Return-ratio / loop-gain analysis\n";
        lrep += "reference amplifier: " + s.probe_ref + "\n";
        lrep += "----------------------------------------\n\n";
        lrep += "Asymptotic (ideal) gain:\n";
        lrep += "H_{\\infty}(s) = " + latex_rhs(ideal.latex) + "\n";
        lrep += "\nForward gain with the amplifier off:\n";
        lrep += "H_0(s) = 0\n";
        lrep += "\nReturn ratio:\n";
        lrep += "T(s) = \\infty \\quad (\\mathrm{ideal\\ nullor})\n";
        lrep += "\nFeedback factor:\n";
        lrep += "\\beta(s) = " + to_latex(beta) + "\n";
        lrep += "\nClosed-loop gain:\n";
        lrep += "H(s) = H_{\\infty} \\quad (T \\to \\infty)\n";
        lrep += "\n";
        cr.latex_report = lrep;
        cr.has_transfer = false;
        return cr;
    }

    // A(s) = A / (1 + s*A/GBW)  (GBW_<ref> is the unity-gain angular frequency
    // in rad/s -- the user's Hz value converted once here); T(s) = -A(s)*beta.
    // The reference gain is the actual controlled-source gain: gm for a
    // transistor/OTA/Gm, A for a voltage amplifier, and the numeric gain for a
    // VCVS/VCCS/CCCS/CCVS.
    ex A_sym = controlled_gain(pt, *ref);
    ex gbw_sym = pt.get("GBW_" + s.probe_ref);
    double gbw_num = 2.0 * M_PI * ref->param_estimate("GBW"); // rad/s
    bool gbw_on = has_reference_pole(ref->kind) &&
                  ref->param_enabled("GBW") && gbw_num > 0.0;
    if (gbw_on)
        pt.set("GBW_" + s.probe_ref, gbw_num, UnitClass::Plain);
    ex T = (-A_sym * beta).normal();
    if (gbw_on)
        T = (T / (1 + s_ex * A_sym / gbw_sym)).normal();

    PruneOptions o = opts_of(s);
    Pruned Tp = prune_low_entropy(T.numer(), T.denom(), pt, o);
    if (Tp.text.empty()) Tp.text = "0";

    AnalysisResult res;
    res.input_desc = "return ratio";
    res.output_desc = "T(" + s.probe_ref + ")";
    res.num_raw = T.numer();
    res.den_raw = T.denom();
    res.params = pt;
    res.opts = o;
    res.sweep = s.sweep;
    res.pruned = Tp;
    res.report = format_report(res);

    // Phase margin: at the unity-gain crossover, PM = 180 + angle(T). Also
    // capture the pole corner frequencies so the symbolic PM below can be
    // written in terms of the dominant pole.
    double pm = -1.0, ugf = -1.0;
    {
        double f0 = s.sweep.f_start_hz > 0 ? s.sweep.f_start_hz : 1.0;
        double f1 = s.sweep.f_stop_hz > f0 ? s.sweep.f_stop_hz : f0 * 1e6;
        const int N = 800;
        // Normalize the rational ONCE (see compute_metrics) -- 800 gcds would
        // otherwise dominate the loop-gain analysis. The parameter
        // substitution happens once too (NumericEvaluator): eval_mag_db would
        // rebuild the whole parameter map at every one of the 800 points.
        ex Hloop = (res.num_raw / res.den_raw);
        if (!GiNaC::is_a<GiNaC::numeric>(Hloop)) Hloop = Hloop.normal();
        NumericEvaluator He(Hloop, res.params);
        auto mag_db_of = [](const std::complex<double>& z) {
            double mg = std::hypot(z.real(), z.imag());
            return mg > 0.0 ? 20.0 * std::log10(mg)
                            : -std::numeric_limits<double>::infinity();
        };
        double prev_f = f0;
        double prev_m = mag_db_of(He(2.0 * M_PI * f0));
        for (int i = 1; i <= N; ++i) {
            double t = double(i) / N;
            double f = f0 * std::pow(f1 / f0, t);
            double m = mag_db_of(He(2.0 * M_PI * f));
            if (std::isfinite(prev_m) && std::isfinite(m) && prev_m > 0.0 &&
                m <= 0.0) {
                double frac = (prev_m - 0.0) / (prev_m - m);
                ugf = prev_f + frac * (f - prev_f);
                double ph = phase_deg_at(res, 2.0 * M_PI * ugf);
                pm = 180.0 + ph;
                break;
            }
            prev_f = f;
            prev_m = m;
        }
    }

    // A closed-form phase margin. With the loop factored as
    //   T(s) = K / prod(1 + j*w/w_pi) * prod(1 + j*w/w_zj),
    // the phase at the unity-gain frequency w_ug is a sum of arctangents, so
    //   PM = 180 - sum_i atan(w_ug/w_pi) + sum_j atan(w_ug/w_zj).
    // w_ug itself has no closed form for a general loop, but for the common
    // single-pole case w_ug = K*w_p0 and PM = 180 - atan(K), which we write
    // symbolically; a two-pole loop gives the classic
    //   PM = 90 - atan(w_ug/w_p1).
    // PM = 180 - sum atan(w_ug/w_pi) + sum atan(w_ug/w_zj). The unity-gain
    // frequency w_ug is a plain number (it was found numerically), so the
    // symbolic PM is the exact arctangent sum with w_ug pinned to that number
    // and the pole corner frequencies kept symbolic: this is low entropy and
    // matches the numeric PM.
    // PM is written in the low-entropy form
    //   PM = 180 - sum_i atan(w_ug / w_pi)  [+ sum_j atan(w_ug/w_zj)]
    // with w_ug pinned to its numeric value and each w_pi kept as the symbol
    // omega_pi (their symbolic values are listed under Pole Corner
    // Frequencies), so the reader sees the structure, not a substituted mess.
    std::string pm_ENVLP_txt, pm_ENVLP_tex;
    if (pm >= 0.0 && ugf > 0.0) {
        char wugb[64];
        std::snprintf(wugb, sizeof(wugb), "%s", eng::format_rads(2 * M_PI * ugf).c_str());
        std::string t = "180";
        std::string l = "180";
        for (size_t i = 0; i < Tp.poles.size(); ++i) {
            t += " - atan(" + std::string("omega_ug") + "/omega_p" +
                 std::to_string(i) + ")";
            l += " - \\atan\\left(\\frac{\\omega_{ug}}{\\omega_{p" +
                 std::to_string(i) + "}}\\right)";
        }
        for (size_t i = 0; i < Tp.zeros.size(); ++i) {
            t += " + atan(omega_ug/omega_z" + std::to_string(i) + ")";
            l += " + \\atan\\left(\\frac{\\omega_{ug}}{\\omega_{z" +
                 std::to_string(i) + "}}\\right)";
        }
        pm_ENVLP_txt = "PM = " + t + "   (omega_ug = " + wugb +
                     ", one atan per pole/zero)";
        pm_ENVLP_tex = "\\mathrm{PM} = " + l +
                     ",\\quad \\omega_{ug} = \\mathrm{" + wugb + "}";
    }

    // H_0: the forward gain with the reference amplifier's gain set to zero.
    // A zero-gain voltage amplifier forces v(out) = 0, i.e. its output is a
    // virtual ground: model it as a 0 V source there (for a fully differential
    // amp, a 0 V source between out+ and out-). The surrounding network then
    // provides whatever feedforward the output sees with the amplifier off.
    ex H0 = 0;
    {
        try {
            Circuit c0 = zero_gain_reference_circuit(c, s.probe_ref, ports);
            AnalysisRequest r;
            r.input_ref = s.input_ref;
            r.output = s.output;
            Solved sv = solve(c0, r);
            H0 = (sv.num / sv.den).normal();
            std::string gs = reference_gain_symbol(*ref);
            if (!gs.empty()) {
                GiNaC::exmap zm;
                zm[pt.get(gs)] = ex(0);
                H0 = H0.subs(zm).normal();
            }
        } catch (const std::exception&) {
            H0 = 0;
        }
    }

    // Phase margin is reported inside the gain/bandwidth block (there is no
    // separate "Stability" section). Its symbolic form is the arctangent sum
    // derived above.
    std::string pm_sym = pm_ENVLP_txt, pm_ENVLP_latex = pm_ENVLP_tex;

    // Closed-loop gain assembled from the asymptotic-gain formula, so the
    // printed expression is exactly what the formula evaluates to:
    //   H = H_inf*T/(1+T) + H_0/(1+T) = (H_inf*T + H_0)/(1+T).
    //
    // Rebuild H_inf and T from their *low-entropy* forms (gain x factors) so a
    // parallel combination stays the held atom (R1||R2) instead of being
    // multiplied back out into R1*R2/(R1+R2), which would make the product
    // high-entropy.
    auto le_expr = [](const Pruned& p) {
        ex e = p.gain;
        for (const auto& f : p.num_factors) e *= f.expr;
        ex d = ex(1);
        for (const auto& f : p.den_factors) d *= f.expr;
        return (e / d).normal();
    };
    ex Hinf = le_expr(ideal.transfer.pruned);
    const std::string hinf_text = ideal.text;
    const std::string hinf_tex = latex_rhs(ideal.latex);
    ex Tle = le_expr(Tp);
    if (!have_hcl) {
        ex Hcl_formula = ((Hinf * Tle + H0) / (1 + Tle)).normal();
        ex Hcl_ratio = (Hcl_formula.numer() / Hcl_formula.denom()).normal();
        Hcl_p = prune_low_entropy(Hcl_ratio.numer(), Hcl_ratio.denom(), pt, o);
    }

    // Publish the phase margin on the return-ratio result so the gain/bandwidth
    // metrics block can print it alongside the other characteristics.
    if (pm >= 0.0) {
        res.has_pm = true;
        res.ugf_hz = eng::format_hz(ugf);
        res.pm_deg = pm;
        res.pm_sym = pm_sym;
        res.pm_ENVLP_latex = pm_ENVLP_latex;
        // The first report pass happened before the phase margin was known;
        // invalidate the cached metrics so the final report includes it.
        res.metrics_cache.reset();
    }
    res.report = format_report(res);

    std::string rep = "Return-ratio / loop-gain analysis\n";
    rep += "reference amplifier: " + s.probe_ref + "\n";
    rep += "----------------------------------------\n";
    rep += "\nAsymptotic (ideal) gain:\n  H_inf(s) = " + hinf_text + "\n";
    rep += "\nForward gain with the amplifier off:\n  H_0(s) = " +
           pretty(H0) + "\n";
    rep += "\nReturn ratio:\n  T(s) = -A(s)*beta(s) = " + Tp.text + "\n";
    rep += "\nFeedback factor:\n  beta(s) = " + pretty(beta) + "\n";
    rep += "\nClosed-loop gain:\n";
    rep += "  H(s) = H_inf*T/(1+T) + H_0/(1+T) = " + Hcl_p.text + "\n";
    // The return ratio's own gain/bandwidth (which now carries the phase
    // margin) and poles/zeros, with the leading "H(s) = ..." line stripped.
    rep += "\n" + strip_first_line(res.report);
    rep += "\n";

    // The LaTeX report mirrors the text report section-for-section (the Math
    // tab shows exactly the same content, typeset). Section headings end in
    // ':' so MathPanel renders them as headings, exactly like poles/zeros.
    std::string lrep;
    lrep += "Asymptotic gain:\n";
    lrep += "H_{\\infty}(s) = " + hinf_tex + "\n";
    lrep += "Forward gain with the amplifier off:\n";
    lrep += "H_0(s) = " + to_latex(H0) + "\n";
    lrep += "Return ratio:\n";
    lrep += "T(s) = -A(s)\\beta(s) = " + latex_rhs(Tp.latex) + "\n";
    lrep += "Feedback factor:\n";
    lrep += "\\beta(s) = " + to_latex(beta) + "\n";
    lrep += "Closed-loop gain:\n";
    lrep += "H(s) = \\frac{H_{\\infty} T}{1+T} + \\frac{H_0}{1+T} = " +
            latex_rhs(Hcl_p.latex) + "\n";
    lrep += "\n";
    // The gain/bandwidth block (which now includes the phase margin) follows.
    lrep += format_report_latex(res);

    cr.text = "T(s) = " + Tp.text;
    // No headline expression: the return-ratio section already shows T(s), so
    // the typeset tab leads straight with the report and does not repeat it.
    cr.latex.clear();
    cr.latex_report = lrep;
    cr.summary = "H_inf = " + hinf_text + " ;  T = " + Tp.text;
    cr.report = rep;
    cr.has_transfer = true;
    cr.transfer = res;
    return cr;
}

// ---------------------------------------------------------------------------
// Short-circuit current: short the node to ground through a 0 V source and
// report the current through it.
// ---------------------------------------------------------------------------
CardResult analyze_short_circuit(const Circuit& c, const AnalysisSpec& s) {
    // which node?
    std::string node = s.output;
    if (node.size() > 3 && node.front() == 'V' && node.back() == ')')
        node = node.substr(2, node.size() - 3);
    else
        node = s.output;

    Circuit cs = c;
    Component vs;
    vs.kind = Kind::V;
    vs.ref = "__SHORT__";
    vs.nodes = {node, "0"};
    vs.value_text = "0";
    // The short is the *measurement*, not an excitation: it must not drive the
    // network in the superposition, or its own response (the impedance seen
    // looking into the shorted node) would be added to the answer -- which on
    // an RC swamps V1/R1 with the capacitor's current.
    vs.ac_text = "0";
    cs.comps.push_back(vs);

    // The short-circuit current is driven like the AC card: every independent
    // source is excited in turn and the responses superpose.
    AnalysisSpec s2 = s;
    s2.output = "I(__SHORT__)";
    CardResult cr = analyze_ac(cs, s2);
    cr.kind = AnalysisKind::ShortCircuitCurrent;
    cr.title = "Short-circuit current at " + node;

    // The AC card names the internal branch it measures. That name is an
    // implementation detail, so the result says what the current is instead.
    const std::string branch = "I(__SHORT__)";
    const std::string branch_tex = "I(\\_\\_SHORT\\_\\_)";
    const std::string nice = "Isc(" + node + ")";
    auto swap = [&](std::string t) {
        size_t p;
        while ((p = t.find(branch_tex)) != std::string::npos)
            t.replace(p, branch_tex.size(), nice);
        while ((p = t.find(branch)) != std::string::npos)
            t.replace(p, branch.size(), nice);
        return t;
    };
    cr.report = swap(cr.report);
    cr.latex_report = swap(cr.latex_report);
    cr.latex = swap(cr.latex);
    // The AC card's report header and its per-source terms are about the
    // sources; the measured quantity is the short's current. Report that.
    const std::string ac_head =
        "AC (small-signal) -- superposition of the sources' AC values\n";
    if (cr.report.compare(0, ac_head.size(), ac_head) == 0)
        cr.report = "Short-circuit current at " + node +
                    " (current flowing out of the node into the short)\n" +
                    cr.report.substr(ac_head.size());
    const std::string ac_tex = "AC (superposition of the sources' AC values):\n";
    if (cr.latex_report.compare(0, ac_tex.size(), ac_tex) == 0)
        cr.latex_report = "Short-circuit current at " + node + ":\n" +
                          cr.latex_report.substr(ac_tex.size());
    // Name the result after the measured current, in the report and in the
    // transfer the plot is built from.
    cr.transfer.label = nice;
    cr.transfer.report = swap(cr.transfer.report);
    cr.text = nice + " = " + cr.transfer.pruned.text;
    cr.summary = cr.text;
    return cr;
}

// ---------------------------------------------------------------------------
// Input impedance: Zin = V(in)/I(in) seen by the excitation.
//
// The generic, source-agnostic definition: apply a 1 A test current *into the
// input node* and read the voltage there. This works whether the driving
// source is a voltage or a current source (and does not depend on the source
// being of one particular type). The input node is the node the configured
// input source's first terminal sits on.
// ---------------------------------------------------------------------------
CardResult analyze_zin(const Circuit& c, const AnalysisSpec& s) {
    // Input impedance = the input source's OWN response, exactly the way the
    // EET treats an impedance: the "transfer function" is defined as the
    // source's own output, so there is nothing to specify beyond the source.
    //
    //   * current source  -> Zin = V(source)/1A : the node voltage it sees.
    //   * voltage source  -> Zin = V(source)/I(source) = 1/(I/V) : the current
    //     it must deliver. (I(source)/V(source) is the driving-point
    //     admittance, so the impedance is its reciprocal.)
    //
    // Both come out of one ordinary solve: drive the source with a unit
    // excitation and read the *other* quantity. No test source is added, the
    // output is not asked for, and the result is in low-entropy form.
    const Component* src = c.find(s.input_ref);
    if (!src || !is_independent_source(src->kind) || src->nodes.empty()) {
        CardResult cr;
        cr.kind = AnalysisKind::InputImpedance;
        cr.title = "Input impedance";
        cr.summary = "set the input source (a V or I source) whose impedance "
                     "to measure";
        cr.report = cr.summary + "\n";
        return cr;
    }
    const std::string node = src->nodes[0];
    const bool is_current = (src->kind == Kind::I);

    // Drive the source with 1 (the other sources are zeroed by the solver, as
    // for every transfer function) and read the quantity that shares its
    // terminal. V(node) is a node voltage; I(ref) is the branch current, which
    // the solver already exposes for a voltage source.
    const std::string probe =
        is_current ? ("V(" + node + ")") : ("I(" + s.input_ref + ")");
    RawTF rt = raw_tf(c, s.input_ref, probe);
    ex driven = (rt.num / rt.den).normal(); // V(node) per A, or I(src) per V

    // Zin is the voltage-per-amp in both cases. The engine's source convention
    // is that the source's value is the current flowing + to - *through* the
    // source, which is the reverse of the current delivered to the network at
    // the + terminal. So for both source kinds the impedance is the negative
    // of the raw response: V(node)/I(src) for a current source, and
    // I(src)/V(src) -> reciprocal (also negated) for a voltage source.
    bool infinite = false;
    ex Z;
    if (is_current) {
        Z = driven.is_zero() ? ex(0) : (-driven).normal();
    } else if (driven.is_zero()) {
        infinite = true;
        Z = ex(0);
    } else {
        Z = (ex(-1) / driven).normal();
    }

    PruneOptions o = opts_of(s);
    o.octc = rt.octc;
    ParamTable pt = rt.params;

    CardResult cr;
    cr.kind = AnalysisKind::InputImpedance;
    cr.title = "Input impedance";
    if (infinite) {
        cr.text = "Zin = infinite (the source drives an open circuit)";
        cr.latex = "Z_{in}(s) = \\infty";
        cr.summary = cr.text;
        cr.report = "Input impedance seen by " + s.input_ref + " (at " + node +
                    ")\n----------------------------------------\n  " + cr.text +
                    "\n";
        cr.latex_report = "Input impedance:\n" + cr.latex + "\n";
        return cr;
    }
    Pruned p = prune_low_entropy(Z.numer(), Z.denom(), pt, o);

    cr.text = "Zin = " + p.text;
    std::string zl = p.latex;
    if (zl.rfind("H(s) = ", 0) == 0) zl = zl.substr(7);
    cr.latex = "Z_{in}(s) = " + zl;
    cr.summary = cr.text;
    std::string rep = "Input impedance seen by " + s.input_ref + " (at " +
                      node + ")\n";
    rep += "----------------------------------------\n";
    rep += "  Zin(s) = " + p.text + "\n";
    cr.report = rep;
    // LaTeX report mirrors the text report.
    cr.latex_report = "Input impedance:\nZ_{in}(s) = " + zl + "\n";
    cr.has_transfer = true;
    {
        AnalysisResult res;
        res.label = "Z_{in}(s)";
        res.input_desc = s.input_ref;
        res.output_desc = "Zin";
        res.sweep = s.sweep;
        res.num_raw = Z.numer();
        res.den_raw = Z.denom();
        res.params = pt;
        res.opts = o;
        res.pruned = p;
        res.report = format_report(res);
        cr.transfer = res;
    }
    return cr;
}

// ---------------------------------------------------------------------------
// Output impedance: drive the output node with a 1 A test current and read
// the voltage -- Zout = V(out)/1A, with the input source zeroed.
// ---------------------------------------------------------------------------
CardResult analyze_zout(const Circuit& c, const AnalysisSpec& s) {
    std::string node = s.output;
    if (node.size() > 3 && node.front() == 'V' && node.back() == ')')
        node = node.substr(2, node.size() - 3);

    // Turn off *every* independent source (the output impedance is a property
    // of the network alone -- the driven input is irrelevant), then add a 1 A
    // test current *into* the node. With the SPICE convention ({n+,n-}: current
    // flows n+ -> n- through the source), a source pushing 1 A into `node` has
    // its n- terminal there: {0, node}.
    Circuit cs = c;
    for (auto& cc : cs.comps)
        if (is_independent_source(cc.kind)) cc.value_text = "0";
    Component it;
    it.kind = Kind::I;
    it.ref = "__ITEST__";
    it.nodes = {"0", node};
    it.value_text = "1";
    cs.comps.push_back(it);

    AnalysisSpec s2 = s;
    s2.input_ref = "__ITEST__";
    s2.output = "V(" + node + ")";
    // A driving-point impedance is not a forward transfer with a feedback
    // loop: going through the return-ratio detector only tries (and rejects)
    // amplifier references. Solve it directly and prune once.
    RawTF t = raw_tf(cs, "__ITEST__", s2.output);
    // An ideal voltage source (or a chain of ideal blocks driving the output)
    // presents a zero driving-point impedance. There is no denominator to
    // normalize in that case, so make_transfer's normalization would divide by
    // zero; report the physical zero directly.
    if (t.num.expand().is_zero()) {
        CardResult cr;
        cr.kind = AnalysisKind::OutputImpedance;
        cr.title = "Output impedance at " + node;
        cr.text = "Zout = 0";
        cr.summary = cr.text;
        cr.latex = "Z_{out}(s) = 0";
        cr.report = "Output impedance at " + node +
                    "\n----------------------------------------\n  Zout(s) = 0\n";
        return cr;
    }
    CardResult cr = make_transfer(t, s2, "Output impedance");
    cr.kind = AnalysisKind::OutputImpedance;
    cr.title = "Output impedance at " + node;
    cr.text = "Zout = " + cr.text;
    cr.summary = cr.text;
    if (cr.latex.rfind("H(s) = ", 0) == 0)
        cr.latex = "Z_{out}(s) = " + cr.latex.substr(7);
    else if (!cr.latex.empty())
        cr.latex = "Z_{out}(s) = " + cr.latex;
    // The transfer is still useful for the plot, but it is an impedance: name
    // it so the report does not call it H(s).
    cr.transfer.label = "Z_{out}(s)";
    cr.transfer.report = format_report(cr.transfer);
    {
        // The report's leading line carries the old name.
        const std::string pfx = "H(s) = ";
        std::string& rep = cr.report;
        if (rep.rfind(pfx, 0) == 0)
            rep = "Zout(s) = " + rep.substr(pfx.size());
    }
    return cr;
}

// ---------------------------------------------------------------------------
// Noise: output-referred noise over the sweep band.
//
// Every noisy element is modelled as a current source between its physical
// terminals (thermal 4kT/R for resistors, 4kT*(2/3)*gm + 1/f for MOSFETs,
// shot + 1/f for BJTs/diodes), or as a voltage source in series with an
// amplifier's input (en, the op-amp's input voltage noise density). Each
// source's transfer to the output is found once symbolically and evaluated
// across the sweep; powers add. Flicker noise follows the standard
//   i_n^2(f) = i_th^2 * (1 + fcn/f)
// so `fcn` is the 1/f corner frequency where flicker equals thermal.
//
// The report leads with the output density as a sum over the distinct
// per-source transfers (|H1|^2*(4kT/R1) + ...), with those transfers listed
// in low-entropy form, then the density at the start of the sweep, the
// integrated rms over the band, the per-source contributions, the
// input-referred density at the sweep start (S_out/|H(s)|^2 there -- the
// unambiguous single-frequency referral; a band-integrated referral is not
// reported because for a network whose gain falls away it diverges toward
// the top of the band), and the signal transfer. Densities are V/sqrt(Hz)
// for a voltage-source excitation and A/sqrt(Hz) for a current-source one.
// ---------------------------------------------------------------------------
CardResult analyze_noise(const Circuit& c, const AnalysisSpec& s) {
    CardResult cr;
    cr.kind = AnalysisKind::Noise;
    cr.title = "Noise";

    const double kT = 1.380649e-23 * 300.15; // kT at 300.15 K
    const double q = 1.602176634e-19;        // electron charge

    ParamTable pt;
    // Register every component symbol/estimate so the noise transfer functions
    // can be evaluated numerically (independent of the excitation type).
    for (const auto& cc : c.comps) {
        try {
            MnaSystem sys = build_mna(c, cc.ref);
            pt = sys.params;
            break;
        } catch (const std::exception&) {
        }
    }
    ex s_sym = pt.get("s");

    // Sweep band (for the spectrum, corner frequency and integrated noise).
    double f0 = s.sweep.f_start_hz > 0 ? s.sweep.f_start_hz : 1.0;
    double f1 = s.sweep.f_stop_hz > f0 ? s.sweep.f_stop_hz : f0 * 1e6;
    if (f1 <= f0) f1 = f0 * 1e3;
    int npts = s.sweep.points_per_interval > 0 ? s.sweep.points_per_interval * 20
                                               : 200;
    npts = std::max(50, std::min(2000, npts));
    std::vector<double> freqs = sweep_hz(f0, f1, npts);

    // ---- collect noise sources -------------------------------------------
    struct Src {
        std::string ref, mech;
        bool voltage = false;         // true: series voltage source
        std::string na, nb;           // terminals
        double psd_const = 0.0;       // A^2/Hz (or V^2/Hz) thermal/shot part
        double corner_hz = 0.0;       // 1/f corner (0 = no flicker)
        ex xfer;                      // unit-source transfer to V(out)
        ex psd_sym;                   // symbolic thermal/shot PSD
        ex psd_flick_sym;             // symbolic flicker coefficient (times 1/f)
        bool unity = false;           // amplifier en: appears at the output with
                                      // unity gain (see below), so no transfer
                                      // solve is needed
        ex h2;                        // factored |xfer|^2 used for the sweep
        ex h2_scale = 1.0;            // constant transfer ratio to fwd, if any
        Pruned pruned;                // factored transfer used for the sweep
    };
    // kT is a symbolic design constant so the noise densities stay analytic
    // (e.g. 4*kT/R1) rather than collapsing to a decimal.
    ex kT_sym = pt.get("kT");
    pt.set("kT", kT, UnitClass::Plain);
    ex q_sym = pt.get("q");
    pt.set("q", q, UnitClass::Plain);

    std::vector<Src> srcs;
    for (const auto& cc : c.comps) {
        if (cc.kind == Kind::R) {
            double R = cc.estimate();
            if (R > 0.0) {
                // Mirror-aware: a copied resistor's noise is expressed via its
                // unit (R2 -> 4kT/R1), so a "copy of" ratio stays collapsed.
                ex Rs = value_symbol_scaled(pt, c, cc);
                srcs.push_back({cc.ref, "4kT/R", false, cc.nodes[0],
                                cc.nodes[1], 4.0 * kT / R, 0.0, ex(0),
                                4 * kT_sym / Rs, ex(0)});
            }
        } else if (cc.kind == Kind::NMOS || cc.kind == Kind::PMOS) {
            double gm = cc.param_estimate("gm");
            if (gm > 0.0) {
                double fcn = cc.param_enabled("fcn")
                                 ? cc.param_estimate("fcn")
                                 : 0.0;
                // Mirror-aware: a copied device's gm is mult*gm_unit, so the
                // noise of, say, four parallel devices is expressed via M1.
                ex gms = reg_param(pt, cc, "gm");
                // thermal: 4kT*(2/3)*gm; flicker coefficient: (thermal)*fcn,
                // with fcn the 1/f corner frequency kept symbolic.
                ex i_th = 4 * kT_sym * (ex(2) / 3) * gms;
                // The 1/f corner is a property of the unit device, so a copy
                // shares M1's fcn symbol.
                ex fcn_sym = reg_param(pt, cc, "fcn");
                ex i_fl = fcn > 0.0 ? i_th * fcn_sym : ex(0);
                srcs.push_back({cc.ref, "4kT(2/3)gm + 1/f", false, cc.nodes[0],
                                cc.nodes[2], 4.0 * kT * (2.0 / 3.0) * gm, fcn,
                                ex(0), i_th, i_fl});
            }
        } else if (cc.kind == Kind::NPN || cc.kind == Kind::PNP) {
            double gm = cc.param_estimate("gm");
            double beta = 100.0;
            double ic = gm * kT / q;
            double ib = ic / beta;
            double i2 = 2.0 * q * (ic + ib);
            if (i2 > 0.0) {
                double fcn = cc.param_enabled("fcn")
                                 ? cc.param_estimate("fcn")
                                 : 0.0;
                srcs.push_back({cc.ref, "2q(Ic+Ib) + 1/f", false, cc.nodes[0],
                                cc.nodes[2], i2, fcn, ex(0),
                                GiNaC::numeric(i2), GiNaC::numeric(i2 * fcn)});
            }
        } else if (cc.kind == Kind::D) {
            double rd = cc.param_estimate("rd");
            double gd = rd > 0.0 ? 1.0 / rd : 0.0;
            double id = gd * kT / q;
            double i2 = 2.0 * q * id + 4.0 * kT * gd * (2.0 / 3.0);
            if (i2 > 0.0) {
                double fcn = cc.param_enabled("fcn")
                                 ? cc.param_estimate("fcn")
                                 : 0.0;
                srcs.push_back({cc.ref, "2qId + 4kTgm + 1/f", false, cc.nodes[0],
                                cc.nodes[1], i2, fcn, ex(0),
                                GiNaC::numeric(i2), GiNaC::numeric(i2 * fcn)});
            }
        } else if (cc.kind == Kind::OPAMP || cc.kind == Kind::FDOPAMP ||
                   cc.kind == Kind::AMP) {
            // input voltage noise density en (V/sqrt(Hz)), optional 1/f below
            // en_flicker ... simplified: en is the flat density, and en_flicker
            // is the density at 1 Hz, so the corner is (en_flicker/en)^2.
            if (!cc.param_enabled("en")) continue;
            double en = cc.param_estimate("en");
            if (!(en > 0.0)) continue;
            double en1 = cc.param_enabled("en_flicker")
                             ? cc.param_estimate("en_flicker")
                             : 0.0;
            double fcn = 0.0;
            if (en1 > en) fcn = (en1 / en) * (en1 / en); // where 1/f = flat
            std::string ip = cc.nodes.size() > 0 ? cc.nodes[0] : "0";
            std::string im = cc.nodes.size() > 1 ? cc.nodes[1] : "0";
            ex ens = pt.get("en_" + cc.ref);
            pt.set("en_" + cc.ref, en, UnitClass::Plain);
            ex v_th = ens * ens;
            ex v_fl = fcn > 0.0 ? v_th * GiNaC::numeric(fcn) : ex(0);
            // From en's own perspective the amplifier is in unity-gain
            // configuration, so its input voltage noise appears at the output
            // with |H_en|^2 = 1 (the in-band value). No transfer solve needed.
            Src s_en{cc.ref, "en (input voltage)", true, ip, im, en * en, fcn,
                     ex(1), v_th, v_fl};
            s_en.unity = true;
            srcs.push_back(s_en);
        }
    }
    if (srcs.empty()) {
        cr.summary = "No noise sources (no resistors, devices or amplifiers)";
        cr.report = cr.summary + "\n";
        return cr;
    }

    // ---- transfer of each unit source to V(out) --------------------------
    // Current-source noise transfers share the same MNA matrix: the source
    // only changes the right-hand side. Build and factor the determinant once
    // instead of doing a fresh symbolic solve for every noise source.
    MnaSystem noise_sys;
    ex noise_det;
    bool noise_sys_ok = false;
    try {
        std::set<std::string> used;
        if (s.output.size() > 3 && s.output.front() == 'V' &&
            s.output.back() == ')')
            used.insert(s.output.substr(2, s.output.size() - 3));
        noise_sys = build_mna(c, "", used);
        noise_det = mna_determinant(noise_sys);
        noise_sys_ok = !noise_det.is_zero();
    } catch (const std::exception&) {
        noise_sys_ok = false;
    }
    auto xfer_from_current = [&](const std::string& na, const std::string& nb)
        -> ex {
        if (noise_sys_ok) {
            auto node_of = [&](const std::string& raw) -> int {
                std::string key = (raw == "GND") ? "0" : raw;
                if (key == "0") return -1;
                auto it = noise_sys.node_idx.find(key);
                return it == noise_sys.node_idx.end() ? -2 : it->second;
            };
            int ia = node_of(na), ib = node_of(nb);
            if (ia != -2 && ib != -2) {
                GiNaC::matrix rhs(noise_sys.n, 1);
                if (ia >= 0) rhs(ia, 0) -= 1;
                if (ib >= 0) rhs(ib, 0) += 1;
                int out_idx = -1;
                if (s.output.size() > 3 && s.output.front() == 'V' &&
                    s.output.back() == ')') {
                    auto it = noise_sys.node_idx.find(
                        s.output.substr(2, s.output.size() - 3));
                    if (it != noise_sys.node_idx.end()) out_idx = it->second;
                }
                if (out_idx >= 0) {
                    ex num = mna_column(noise_sys, rhs, out_idx);
                    return (num / noise_det).normal();
                }
            }
        }
        Circuit ct = c;
        Component it;
        it.kind = Kind::I;
        it.ref = "__INOISE__";
        it.nodes = {na, nb};
        it.value_text = "1";
        ct.comps.push_back(it);
        try {
            RawTF t = raw_tf(ct, "__INOISE__", s.output);
            return (t.num / t.den).normal();
        } catch (const std::exception&) {
            return ex(0);
        }
    };
    auto xfer_from_voltage = [&](const std::string& na, const std::string& nb)
        -> ex {
        Circuit ct = c;
        Component vt;
        vt.kind = Kind::V;
        vt.ref = "__VNOISE__";
        vt.nodes = {na, nb};
        vt.value_text = "1";
        ct.comps.push_back(vt);
        try {
            RawTF t = raw_tf(ct, "__VNOISE__", s.output);
            return (t.num / t.den).normal();
        } catch (const std::exception&) {
            return ex(0);
        }
    };
    for (auto& src : srcs) {
        if (src.unity) continue; // en already has its output gain (= 1) set
        src.xfer = src.voltage ? xfer_from_voltage(src.na, src.nb)
                               : xfer_from_current(src.na, src.nb);
    }

    // ---- forward transfer H_fwd(s): excitation -> V(out) -----------------
    // Use the already-pruned ordinary H(s) result. Computing the raw forward
    // transfer and then pruning it here duplicated the expensive symbolic
    // work; the transfer-function analysis already provides the compact form.
    ex fwd;
    Pruned fwd_pruned;
    bool input_is_current = false;
    {
        std::vector<std::string> cands;
        if (!s.input_ref.empty()) cands.push_back(s.input_ref);
        for (const auto& cc : c.comps)
            if (is_independent_source(cc.kind) && cc.ref != s.input_ref)
                cands.push_back(cc.ref);
        for (const auto& src : cands) {
            const Component* sc = c.find(src);
            if (!sc) continue;
            try {
                AnalysisSpec hs = s;
                hs.kind = AnalysisKind::TransferFunction;
                hs.input_ref = src;
                CardResult hcl = analyze_tf(c, hs);
                if (hcl.has_transfer) {
                    fwd_pruned = hcl.transfer.pruned;
                    const Pruned& p = hcl.transfer.pruned;
                    ex H = p.gain;
                    for (const auto& f : p.num_factors) H *= f.expr;
                    for (const auto& f : p.den_factors) H /= f.expr;
                    if (!H.is_zero()) {
                        fwd = H;
                        input_is_current = (sc->kind == Kind::I);
                        break;
                    }
                }
            } catch (const std::exception&) {
            }
        }
    }

    // ---- low-entropy symbolic |H(j2*pi*f)|^2 -----------------------------
    // Factor the transfer into gain x (1 + s*tau) factors (|| atoms held), then
    //   |H(jw)|^2 = K^2 * prod_num |brick(jw)|^2 / prod_den |brick(jw)|^2
    // with w = 2*pi*f and |1 + s*tau at s=jw|^2 = 1 + (w*tau)^2 built as
    // re^2 + im^2 per brick. Crucially this never expands or rationalizes the
    // whole expression: the result stays a product of physical brackets (e.g.
    // (Cgs+Cgd)*R2) rather than a single giant polynomial ratio.
    ex f_sym = pt.get("f");
    pt.set("f", s.f0_hz, UnitClass::Plain);
    ex w_expr = 2 * GiNaC::Pi * f_sym;
    auto brick2 = [&](const ex& b) -> ex {
        int deg = 0;
        try { deg = b.has(s_sym) ? b.degree(s_sym) : 0; } catch (...) { deg = 0; }
        if (deg <= 0) { ex c0 = b.coeff(s_sym, 0); return c0 * c0; }
        if (deg == 1) {
            ex c0 = b.coeff(s_sym, 0), c1 = b.coeff(s_sym, 1);
            return c0 * c0 + (c1 * w_expr) * (c1 * w_expr);
        }
        // 1 + a*s + b*s^2 (a complex pair): |.|^2 = (1 - b w^2)^2 + (a w)^2
        ex c0 = b.coeff(s_sym, 0), c1 = b.coeff(s_sym, 1),
           c2 = b.coeff(s_sym, 2);
        ex re = c0 - c2 * w_expr * w_expr, im = c1 * w_expr;
        return re * re + im * im;
    };
    auto mag2f = [&](const ex& H, Pruned* out = nullptr) -> ex {
        if (H.is_zero()) return ex(0);
        try {
            ex ratio = (H.numer() / H.denom()).normal();
            Pruned p = prune_low_entropy(ratio.numer(), ratio.denom(), pt,
                                         opts_of(s));
            if (out) *out = p;
            ex n2 = p.gain * p.gain;
            for (const auto& fac : p.num_factors) n2 *= brick2(fac.expr);
            ex d2 = ex(1);
            for (const auto& fac : p.den_factors) d2 *= brick2(fac.expr);
            if (d2.is_zero()) return ex(0);
            return n2 / d2; // raw product/quotient, no normal()/expand()
        } catch (const std::exception&) {
            return ex(0);
        }
    };

    // ---- symbolic magnitude-squared |H(j2*pi*f)|^2 (real coefficients) ---
    // With real component values H(-jw) = conj(H(jw)), so |H(jw)|^2 =
    // H(jw)*H(-jw). Substituting s = j*2*pi*f and using H(-jw) removes the

    // ---- output noise spectrum -------------------------------------------
    // Many noise sources share the same transfer to the output (a resistor
    // and a device current both see the same H(s), for example). Compute the
    // factored forward transfer once; for a source whose transfer is a
    // constant multiple of it, the PSD only needs the constant scale.
    // The forward transfer was already pruned by the H(s) analysis. Build
    // |H|^2 from that factored result directly instead of pruning it again.
    ex h2_fwd = fwd_pruned.gain * fwd_pruned.gain;
    for (const auto& fac : fwd_pruned.num_factors) h2_fwd *= brick2(fac.expr);
    ex d2_fwd = ex(1);
    for (const auto& fac : fwd_pruned.den_factors) d2_fwd *= brick2(fac.expr);
    if (!d2_fwd.is_zero()) h2_fwd = h2_fwd / d2_fwd;
    auto h2_of = [&](Src& src) {
        src.h2_scale = ex(1);
        src.pruned = fwd_pruned;
        if (src.xfer.is_equal(fwd)) {
            src.h2 = h2_fwd;
            return;
        }
        std::complex<double> a0 = eval_complex(src.xfer, pt, 1.0);
        std::complex<double> b0 = eval_complex(fwd, pt, 1.0);
        std::complex<double> a1 = eval_complex(src.xfer, pt, 1e6);
        std::complex<double> b1 = eval_complex(fwd, pt, 1e6);
        if (!std::isfinite(a0.real()) || !std::isfinite(a0.imag()) ||
            !std::isfinite(b0.real()) || !std::isfinite(b0.imag()) ||
            !std::isfinite(a1.real()) || !std::isfinite(a1.imag()) ||
            !std::isfinite(b1.real()) || !std::isfinite(b1.imag()) ||
            std::abs(b0) == 0.0 || std::abs(b1) == 0.0) {
            src.h2 = mag2f(src.xfer, &src.pruned);
            return;
        }
        std::complex<double> r0 = a0 / b0, r1 = a1 / b1;
        // The common case is that every noise source sees the same factored
        // forward transfer. Reuse it and carry only the numeric scale.
        // (If the transfer is not a scalar multiple of fwd, the fallback is
        // still available below.)
        if (std::abs(r0 - r1) <= 1e-4 * std::max(std::abs(r0), 1e-30)) {
            ex ratio = (src.xfer / fwd).normal();
            if (!ratio.has(s_sym)) {
                src.h2_scale = ratio;
                src.h2 = h2_fwd;
                return;
            }
        }
        src.h2 = mag2f(src.xfer, &src.pruned);
    };
    for (auto& src : srcs) {
        if (src.unity) {
            // The amplifier's en is already referred to the output with unity
            // gain, so its |H|^2 is simply 1 and it needs no transfer solve.
            src.h2 = ex(1);
            src.h2_scale = ex(1);
            src.pruned.gain = ex(1);
            continue;
        }
        h2_of(src);
    }

    auto psd_of = [](const Src& src, double f) {
        double p = src.psd_const;
        if (src.corner_hz > 0.0 && f > 0.0)
            p *= (1.0 + src.corner_hz / f);
        return p;
    };
    std::vector<double> vout(npts, 0.0);    // output V^2/Hz
    std::vector<std::pair<std::string, double>> per_source;    // output V^2
    // Evaluate each distinct |H|^2 spectrum once. Most sources share it, so
    // the sweep is not repeated per noise source.
    struct Spectrum {
        ex h2;
        std::vector<double> values;
    };
    std::vector<Spectrum> spectra;
    auto spectrum_of = [&](const Src& src) -> const std::vector<double>& {
        for (const auto& s : spectra)
            if (s.h2.is_equal(src.h2)) return s.values;
        // Evaluate the factored transfer directly. Building one giant |H|^2
        // expression and evaluating it repeatedly was much slower than
        // evaluating the gain and the individual factors.
        const Pruned& p = src.pruned;
        NumericEvaluator ge(p.gain, pt);
        std::vector<NumericEvaluator> nf, df;
        for (const auto& f : p.num_factors) nf.emplace_back(f.expr, pt);
        for (const auto& f : p.den_factors) df.emplace_back(f.expr, pt);
        std::vector<double> values(npts);
        for (int i = 0; i < npts; ++i) {
            double w = 2.0 * M_PI * freqs[i];
            double value = std::norm(ge(w));
            for (auto& e : nf) value *= std::norm(e(w));
            for (auto& e : df) value /= std::norm(e(w));
            values[i] = value;
        }
        spectra.push_back({src.h2, std::move(values)});
        return spectra.back().values;
    };
    for (auto& src : srcs) {
        // trapezoid in log-f for the integrated power
        const std::vector<double>& spec = spectrum_of(src);
        double scale_num = eval_complex(src.h2_scale, pt, 0.0).real();
        double area = 0.0;
        for (int i = 1; i < npts; ++i) {
            double c = psd_of(src, freqs[i]) * spec[i] * scale_num * scale_num;
            double cm = psd_of(src, freqs[i - 1]) * spec[i - 1] *
                        scale_num * scale_num;
            double lf = std::log(freqs[i] / freqs[i - 1]);
            area += 0.5 * (c * freqs[i] + cm * freqs[i - 1]) * lf;
            vout[i] += c;
            vout[i - 1] += cm;
        }
        per_source.push_back({src.ref, area});
    }
    // total integrated output noise power (V rms^2) over the band
    double vout_total2 = 0.0;
    for (const auto& ps : per_source) vout_total2 += ps.second;

    // ---- symbolic output noise density -----------------------------------
    // Whiteboard-style decomposition: the output noise is a sum of per-source
    // contributions, each = (source current-noise density) x |H(j2*pi*f)|^2,
    // where H(s) is the transfer from that source's noise current to V(out).
    // Sources that share the same H(s) are grouped, so the total reads as
    //   S_v(f) = |H(s)|^2 * (i_R1^2 + i_M1,thermal^2 + i_M1,flicker^2/f + ...)
    // with the current densities and H(s) listed separately, exactly as an
    // engineer would write it by hand. Thermal and flicker are kept apart.
    struct Group {
        ex h2;                       // |H(j2*pi*f)|^2 (bracket product)
        ex H;                        // the transfer itself (for the report)
        ex i_th = 0;                 // sum of thermal/shot densities
        ex i_fl = 0;                 // sum of flicker coefficients (x 1/f)
        std::vector<std::string> refs;
    };
    std::vector<Group> groups;
    for (const auto& src : srcs) {
        ex h2 = src.h2;
        if (h2.is_zero()) continue;
        ex th = src.psd_sym.is_zero() ? ex(GiNaC::numeric(src.psd_const))
                                      : src.psd_sym;
        ex fl = src.psd_flick_sym;
        if (!src.h2_scale.is_equal(ex(1))) {
            ex scale2 = src.h2_scale * src.h2_scale;
            th = th * scale2;
            fl = fl * scale2;
        }
        bool merged = false;
        for (auto& g : groups)
            if (g.h2.is_equal(h2)) {
                g.i_th += th;
                if (!fl.is_zero()) g.i_fl += fl;
                g.refs.push_back(src.ref);
                merged = true;
                break;
            }
        if (!merged) {
            Group g;
            g.h2 = h2;
            g.H = src.xfer;
            g.i_th = th;
            g.i_fl = fl;
            g.refs.push_back(src.ref);
            groups.push_back(g);
        }
    }

    const bool output_is_current = s.output.size() > 3 &&
                                   s.output.rfind("I(", 0) == 0;
    const std::string out_sym = output_is_current ? "S_i" : "S_v";
    const std::string out_unit = output_is_current ? "A" : "V";
    const std::string out_rms_name = output_is_current ? "I_n,out" : "V_n,out";

    // ---- output and input noise ------------------------------------------
    // Output: each source contributes its own PSD times |H_j(jw)|^2, where H_j
    // is the transfer from that source's noise current (or the amp's en
    // voltage) to V(out). Units: A^2/Hz * (V/A)^2 = V^2/Hz for a current
    // source, V^2/Hz * 1 = V^2/Hz for the amplifier's en.
    // Input: divide the whole output density by |H_fwd(jw)|^2 (the excitation
    // -> V(out) transfer). The device/resistor currents (H_j = H_fwd) then
    // reduce to their densities, while the amp's en keeps en^2/|H_fwd|^2.

    // Numeric input-referred density at f0 = S_out(f0)/|H_fwd(f0)|^2.
    double hfwd2_f0 = 1.0;
    if (!fwd.is_zero()) {
        double hv = std::norm(eval_complex(fwd, pt, 2.0 * M_PI * f0));
        if (hv > 0.0) hfwd2_f0 = hv;
    }

    double vout_rms = std::sqrt(vout_total2);

    // Output density at f0 and input-referred density at f0 (numeric).
    double sv_at_f0 = npts > 0 ? vout[0] : 0.0;
    double sin_at_f0 = sv_at_f0 / hfwd2_f0;

    // ---- symbolic report (text + LaTeX) ----------------------------------
    // Whiteboard-style, split into an output section and an input section.
    // Output: S_out(f) = sum_j |H_j|^2 * (i_j,th + i_j,fl/f), where H_j is the
    // transfer from source j to V(out) (V/A for a current source, 1 for the
    // amp's en).
    // Input:  S_in(f)  = S_out(f) / |H_fwd|^2, so the amp's en term becomes
    // en^2/|H_fwd|^2 while the device/resistor terms (H_j = H_fwd) lose it.
    // Render a transfer in low-entropy factored form.
    auto render_xfer = [&](const ex& H, std::string& txt, std::string& tex) {
        try {
            ex ratio = (H.numer() / H.denom()).normal();
            Pruned hp = prune_low_entropy(ratio.numer(), ratio.denom(), pt,
                                          opts_of(s));
            txt = hp.text;
            tex = latex_rhs(hp.latex);
        } catch (const std::exception&) {
            txt = pretty(H);
            tex = to_latex(H);
        }
    };
    // Forward transfer (excitation -> out), named H(s).
    std::string fwd_txt, fwd_tex;
    render_xfer(fwd, fwd_txt, fwd_tex);
    // Name each group: the forward transfer is "H"; a unity group (the amp's
    // en) has no transfer symbol at all; others get H1/H2/...
    auto inner_expr = [&](const Group& g, std::string& txt,
                          std::string& tex) {
        txt = pretty(g.i_th);
        tex = to_latex(g.i_th);
        if (!g.i_fl.is_zero()) {
            txt += " + " + pretty(g.i_fl) + "/f";
            tex += " + \\frac{" + to_latex(g.i_fl) + "}{f}";
        }
    };
    // Symbolic OUTPUT density, whiteboard style: one term per distinct
    // transfer, each = |H_j(s)|^2 * (thermal + flicker/f). Groups whose
    // transfer is the signal transfer H(s) use |H|^2; the rest are named
    // H1, H2, ... and their low-entropy forms are listed under the formula,
    // so the reader can see exactly where each source's noise goes (a series
    // resistor's noise does NOT travel by H(s): R1's does here, R2's sees a
    // zero from the feedback path).
    std::string out_ENVLP_txt, out_ENVLP_tex;
    std::vector<std::string> group_names;   // per group: "", "H", "H1", ...
    {
        ex fwd_h2 = mag2f(fwd);
        // Number the non-unity, non-H groups H1, H2, ...
        group_names.assign(groups.size(), "");
        int hn = 1;
        for (size_t j = 0; j < groups.size(); ++j) {
            const Group& g = groups[j];
            if (g.h2.is_equal(ex(1))) group_names[j] = "";
            else if (!fwd.is_zero() && g.h2.is_equal(fwd_h2)) group_names[j] = "H";
            else {
                char b[16];
                std::snprintf(b, sizeof(b), "H%d", hn++);
                group_names[j] = b;
            }
        }
        std::ostringstream t, x;
        std::string tt = "    " + out_sym + "(f) = ";
        std::string xx = std::string("S_{") +
                         (output_is_current ? "i" : "v") + "}(f) = ";
        std::ostringstream lt, lx;   // the named transfer list
        for (size_t j = 0; j < groups.size(); ++j) {
            const Group& g = groups[j];
            std::string in_t, in_x;
            inner_expr(g, in_t, in_x);
            bool unity = g.h2.is_equal(ex(1));
            tt += std::string(j ? " + " : "");
            xx += std::string(j ? " + " : "");
            if (unity) {
                // the amp's en is already an output voltage density
                tt += "(" + in_t + ")";
                xx += "\\left(" + in_x + "\\right)";
            } else {
                tt += "|" + group_names[j] + "(s)|^2*(" + in_t + ")";
                xx += "\\left|" + group_names[j] +
                      "\\right|^2\\left(" + in_x + "\\right)";
                if (group_names[j] != "H") {
                    // list this group's transfer so |H1|^2 is not a bare symbol
                    std::string xt, xx2;
                    render_xfer(g.H, xt, xx2);
                    std::string refs;
                    for (size_t k = 0; k < g.refs.size(); ++k)
                        refs += (k ? ", " : "") + g.refs[k];
                    lt << "    " << group_names[j] << "(s) = " << xt << "   ["
                       << refs << "]\n";
                    lx << "\\mathrm{" << group_names[j]
                       << "}(s) = " << xx2 << "\\quad \\mathrm{[" << refs <<
                          "]}\n";
                }
            }
        }
        t << tt << "\n";
        x << xx << "\n";
        out_ENVLP_txt = t.str() + lt.str();
        out_ENVLP_tex = x.str() + lx.str();
    }


    // ---- report: text and LaTeX, section-for-section identical ------------
    // One output-noise section, in reading order: the symbolic density with
    // its named transfers, the density at the sweep start, the integrated
    // rms, the per-source contributions, the input-referred density, and the
    // signal transfer.
    std::sort(per_source.begin(), per_source.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });
    double tot = vout_total2 > 0 ? vout_total2 : 1e-300;

    std::string rep, lrep;
    {
        std::ostringstream t, x;
        // Header
        std::string hdr = "Noise Analysis   " + eng::format_hz(f0) + " .. " +
                          eng::format_hz(f1);
        t << hdr << "\n========================================\n";
        x << "Noise:\\quad \\mathrm{" << eng::latex_safe(eng::format_hz(f0))
          << "} .. \\mathrm{" << eng::latex_safe(eng::format_hz(f1)) << "}\n";

        // ============================ OUTPUT =============================
        t << "\nOutput Noise\n------------\n";
        x << "Output Noise:\n";
        // Symbolic density: one term per distinct transfer, then the named
        // transfers themselves (so |H1|^2 is never a bare symbol).
        t << out_ENVLP_txt;
        x << out_ENVLP_tex;
        // density at f0 (numeric), with the sqrt-Hz reading
        {
            char b[200];
            std::snprintf(b, sizeof(b),
                          "    %s(%s) = %.4g %s^2/Hz  =  %s %s/sqrt(Hz)\n",
                          out_sym.c_str(), eng::format_hz(f0).c_str(), sv_at_f0,
                          out_unit.c_str(),
                          eng::format_eng(std::sqrt(std::max(0.0, sv_at_f0)), 4)
                              .c_str(),
                          out_unit.c_str());
            t << b;
            x << "S_{" << (output_is_current ? "i" : "v")
              << "} = \\mathrm{" << eng::format_si(sv_at_f0, 4) << "\\ "
              << out_unit << "^2/Hz}\n";
        }
        // integrated over the band
        {
            char b[160];
            std::snprintf(b, sizeof(b),
                          ("    Integrated: " + out_rms_name + " = %.4g " +
                           out_unit + " rms\n").c_str(),
                          vout_rms);
            t << b;
            x << "\\mathrm{Integrated:}\\ \\mathrm{"
              << (output_is_current ? "I_{n,out}" : "V_{n,out}")
              << "} = \\mathrm{" << eng::format_si(vout_rms, 4) << "\\ "
              << out_unit << "_{rms}}\n";
        }
        t << "  Contribution:\n";
        x << "\\mathrm{Contribution:}\n";
        for (const auto& ps : per_source) {
            std::string pct = eng::format_percent(100.0 * ps.second / tot, 3);
            char sb[192];
            std::snprintf(sb, sizeof(sb),
                          ("    %-8s %8s %%   %.3g " + out_unit + "^2" +
                           "   %s %s rms\n").c_str(),
                          ps.first.c_str(), pct.c_str(), ps.second,
                          eng::format_eng(std::sqrt(ps.second), 4).c_str(),
                          out_unit.c_str());
            t << sb;
            x << "\\mathrm{" << ps.first << "} = " << pct << "\\%\n";
        }
        // Input-referred density, at one frequency only. Referring the whole
        // spectrum (dividing by |H(s)|^2 across the band) is meaningless for
        // a network whose gain falls away: S_out/|H|^2 grows exactly where H
        // falls, so an "integrated input-referred noise" is dominated by the
        // top of the band and describes nothing. The density at the band
        // start is the unambiguous figure.
        {
            const char* ref_unit = input_is_current ? "A" : "V";
            char b[192];
            std::snprintf(b, sizeof(b),
                          (std::string("    Input-referred at %s: %s %s/sqrt(Hz)") +
                           "   (= %s/|H(s)|^2)\n").c_str(),
                          eng::format_hz(f0).c_str(),
                          eng::format_eng(std::sqrt(std::max(0.0, sin_at_f0)),
                                          4)
                              .c_str(),
                          ref_unit, out_sym.c_str());
            t << b;
            x << "\\mathrm{Input\\text{-}referred}\\ \\mathrm{at}\\ "
              << eng::latex_safe(eng::format_hz(f0)) << ":\\ \\mathrm{"
              << eng::format_si(std::sqrt(std::max(0.0, sin_at_f0)), 4) << "\\ "
              << ref_unit << "/sqrt(Hz)}\n";
        }
        // The signal transfer, so the noise can be read against it.
        t << "    Signal transfer H(s) = " << fwd_txt << "\n";
        x << "\\mathrm{H}(s) = " << fwd_tex << "\n";

        rep = t.str();
        lrep = x.str();
    }

    // ---- publish spectrum + metrics on the result ------------------------
    {
        AnalysisResult res;
        res.input_desc = s.input_ref;
        res.output_desc = s.output;
        res.params = pt;
        res.sweep = s.sweep;
        res.has_noise = true;
        res.noise_input_is_current = input_is_current;
        res.noise_ENVLP_text = out_ENVLP_txt;
        res.noise_ENVLP_latex = out_ENVLP_tex;
        for (int i = 0; i < npts; ++i) {
            res.noise_f_hz.push_back(freqs[i]);
            res.noise_vout.push_back(std::sqrt(vout[i]));
        }
        cr.transfer = res;
        cr.has_transfer = true;
    }

    // One-line summary = the output density expression (for the card list).
    {
        std::ostringstream tx;
        tx << out_sym << "(f) = ";
        for (size_t j = 0; j < groups.size(); ++j) {
            const Group& g = groups[j];
            std::string in_t, in_x;
            inner_expr(g, in_t, in_x);
            bool unity = g.h2.is_equal(ex(1));
            tx << (j ? " + " : "");
            if (unity) tx << "(" << in_t << ")";
            else tx << "|" << group_names[j] << "(s)|^2*(" << in_t << ")";
        }
        cr.summary = tx.str();
    }
    // No headline expression: the report already leads with the symbolic
    // density, so the typeset tab does not repeat it (matches loop gain).
    cr.latex.clear();
    cr.latex_report = lrep;
    cr.text = cr.summary;
    cr.report = rep;
    cr.values.push_back({"Vout_n", eng::format_si(vout_rms, 8)});
    cr.values.push_back({input_is_current ? "Iin_n(f0)" : "Vin_n(f0)",
                         eng::format_si(std::sqrt(std::max(0.0, sin_at_f0)),
                                        4)});
    return cr;
}

// ---------------------------------------------------------------------------
// Numeric transient. The DC solve at t=0 sets the initial capacitor voltages
// and inductor currents; every following step is a backward-Euler Newton solve.
// The MOSFET regions are selected once from the initial DC operating point and
// then locked for the whole transient. This is the back-of-envelope model: the
// region equation stays nonlinear, but a device is not allowed to switch from
// saturation to triode/subthreshold mid-run.
// ---------------------------------------------------------------------------
// Symbolic operating-point limits for a stepped transient: solve the same DC
// equations at t=0+ and at t=infinity. This keeps the transient report in the
// same design language as the DC card instead of ending at a bare number.
struct TransientOperatingPoint {
    std::string text, latex;
};

TransientOperatingPoint transient_symbolic_operating_point(
    const Circuit& c, const AnalysisSpec& s, const std::string& node) {
    TransientOperatingPoint out;
    if (node.empty() || node == "0" || node == "GND") return out;

    struct StepSrc {
        std::string ref;
        double before = 0.0;
        double after = 0.0;
        double delay = 0.0;
    };
    std::vector<StepSrc> steps;
    for (const auto& cc : c.comps) {
        if (cc.kind != Kind::V && cc.kind != Kind::I) continue;
        SourceStep ss = transient_step_info(cc);
        if (!ss.is_step) continue;
        steps.push_back({cc.ref, ss.before, ss.after, ss.delay});
    }
    if (steps.empty()) return out;

    Circuit initial = c, final = c;
    for (const auto& st : steps) {
        const double at_inf = (st.delay <= s.t_stop) ? st.after : st.before;
        for (auto& cc : initial.comps)
            if (cc.ref == st.ref)
                cc.dc_text = eng::format_eng(st.before, 8);
        for (auto& cc : final.comps)
            if (cc.ref == st.ref)
                cc.dc_text = eng::format_eng(at_inf, 8);
    }

    auto expr_for = [&](Circuit& cc, bool initial_value,
                        std::string& err) -> GiNaC::ex {
        try {
            DcSolution dc = solve_dc(cc, s.tech);
            auto it = dc.node_v.find(node);
            if (it == dc.node_v.end()) {
                err = "no operating-point expression for V(" + node + ")";
                return 0;
            }
            // The initial value is a number (the pre-step bias); the final
            // value keeps its design symbols. Both are easier to read than a
            // substituted expression full of component values.
            return initial_value ? dc.params.eval_real(it->second) : it->second;
        } catch (const std::exception& e) {
            err = e.what();
            return 0;
        }
    };

    std::string e0, e1;
    GiNaC::ex x0 = expr_for(initial, true, e0);
    GiNaC::ex x1 = expr_for(final, false, e1);
    if (!e0.empty() || !e1.empty()) {
        out.text = "Symbolic transient operating point unavailable: " + e0 +
                   (e0.empty() ? "" : " / ") + e1 + "\n";
        return out;
    }
    const std::string p0 = pretty(x0), p1 = pretty(x1);
    if (p0.size() > 320 || p1.size() > 320) return out;
    out.text = "Symbolic transient operating point:\n";
    out.text += "  V(" + node + ")(0+) = " + p0 + "\n";
    out.text += "  V(" + node + ")(inf) = " + p1 + "\n";
    out.latex = "\\text{Symbolic transient operating point}\n";
    out.latex += "V_{\\mathrm{" + node + "}}(0^+)=" + to_latex(x0) + "\n";
    out.latex += "V_{\\mathrm{" + node + "}}(\\infty)=" + to_latex(x1) + "\n";
    return out;
}

// Elements that are linear for a hand small-signal/transient analysis. The
// transient path may use the same symbolic transfer function as the AC card,
// so controlled sources, ideal amplifiers, coupled inductors, and the ideal
// s/1s blocks belong here too. MOSFETs/BJTs/diodes are handled by their
// explicit small-signal parameters where possible, not by this predicate.
bool is_linear_element(Kind k) {
    if (syms::is_annotation(k)) return true;
    switch (k) {
        case Kind::R:
        case Kind::C:
        case Kind::L:
        case Kind::V:
        case Kind::I:
        case Kind::E:
        case Kind::G:
        case Kind::GND:
        case Kind::VDD:
        case Kind::T:
        case Kind::K:
        case Kind::NULLOR:
        case Kind::OPAMP:
        case Kind::OTA:
        case Kind::FDOTA:
        case Kind::FDOPAMP:
        case Kind::AMP:
        case Kind::GM:
        case Kind::IS:
        case Kind::SBLK:
        case Kind::CCCS:
        case Kind::CCVS:
            return true;
        default:
            return false;
    }
}

// A step has no period to divide down, so derive a useful time step from the
// reactive parts instead. This is deliberately a conservative hand-analysis
// estimate: the smallest R*C, L/R, or sqrt(L*C) in the network. Without it a
// 1 ns RC driven by a step and the UI's default 1 us step looks like a slow
// numerical ramp rather than a step.
struct StepTimeScale {
    bool applicable = false;
    bool only_step_sources = true;
    double h = 0.0;
    double needed_stop = 0.0;
    double tau_min = 0.0;
    double tau_max = 0.0;
    double max_delay = 0.0;
};

StepTimeScale step_time_scale(const Circuit& c) {
    StepTimeScale out;
    std::vector<double> rs, cs, ls;
    for (const auto& cc : c.comps) {
        if (cc.kind == Kind::R || cc.kind == Kind::C || cc.kind == Kind::L) {
            double v = 0.0;
            if (!eng::parse_value(cc.value_text, v) || !(v > 0.0) ||
                !std::isfinite(v))
                continue;
            if (cc.kind == Kind::R) rs.push_back(v);
            else if (cc.kind == Kind::C) cs.push_back(v);
            else ls.push_back(v);
        }
        if (cc.kind != Kind::V && cc.kind != Kind::I) continue;
        SourceStep st = transient_step_info(cc);
        if (st.is_step) {
            out.applicable = true;
            out.max_delay = std::max(out.max_delay, st.delay);
            continue;
        }
        const std::string w = cc.value_text;
        std::string low;
        for (char ch : w) low += char(std::tolower((unsigned char)ch));
        size_t b = low.find_first_not_of(" \t\r\n");
        low = b == std::string::npos ? std::string() : low.substr(b);
        double v = 0.0;
        if (low.empty() || low.rfind("dc", 0) == 0 ||
            eng::parse_value(low, v))
            continue;
        out.only_step_sources = false;
    }
    if (!out.applicable) return out;

    auto add = [&](double tau) {
        if (!(tau > 0.0) || !std::isfinite(tau)) return;
        if (out.tau_min == 0.0 || tau < out.tau_min) out.tau_min = tau;
        if (tau > out.tau_max) out.tau_max = tau;
    };
    for (double r : rs)
        for (double cap : cs) add(r * cap);
    for (double l : ls)
        for (double cap : cs) add(std::sqrt(l * cap));
    if (cs.empty())
        for (double l : ls)
            for (double r : rs) add(l / r);

    if (out.tau_min > 0.0) {
        out.h = out.tau_min / 20.0;
        out.needed_stop = out.max_delay + 100.0 * out.tau_max;
    }
    return out;
}

// A linear circuit driven by a sine is a hand-analysis problem: assume the
// sine has been running forever and report the phase-shifted steady-state
// output. There is no startup exponential because the reactive state is
// initialised to the AC phasor at t=0.
bool analyze_sine_steady_state(const Circuit& c, const AnalysisSpec& s,
                               CardResult& cr) {
    // The transfer-function engine already builds the small-signal model for
    // MOSFETs/BJTs/diodes from their explicit gm/ro/caps. Use it here too:
    // otherwise every transistor example silently loses its symbolic sine.
    bool all_linear = true;
    for (const auto& cc : c.comps)
        if (!is_linear_element(cc.kind)) {
            all_linear = false;
            break;
        }
    struct Term {
        const Component* source;
        SourceSine sine;
        double mag = 0.0, phase = 0.0, h0 = 0.0;
        // Ascending powers of s. Keeping the whole polynomial lets the
        // steady-state sine use the real/imaginary parts of H(j*omega)
        // directly, so a second-order (or higher) RC/RLC network still gets a
        // symbolic amplitude and phase instead of falling back to numbers.
        std::vector<ex> nc, dc;
    };
    std::vector<Term> terms;
    for (const auto& cc : c.comps) {
        if (cc.kind != Kind::V && cc.kind != Kind::I) continue;
        SourceSine sn = transient_sine_info(cc);
        if (!sn.is_sine || !(sn.freq > 0.0)) continue;
        AnalysisSpec tf = s;
        tf.kind = AnalysisKind::TransferFunction;
        tf.input_ref = cc.ref;
        tf.output = s.output;
        // Exact symbolic H(s) is compact for linear passives/controlled
        // sources. For a transistor stage the exact rational can be singular
        // or enormous; the low-entropy small-signal form is the hand model.
        tf.prune = all_linear ? false : true;
        try {
            // Some ideal transistor topologies are singular in one pruning
            // mode and fine in another. Try the small-signal variants before
            // giving up on the symbolic result.
            CardResult tfr;
            bool got = false;
            for (int variant = 0; variant < 8 && !got; ++variant) {
                AnalysisSpec tt = tf;
                if (variant == 1) tt.prune = false;
                if (variant == 2) {
                    tt.prune = true;
                    tt.approx_factor = false;
                }
                if (variant == 3) {
                    tt.prune = false;
                    tt.approx_factor = false;
                }
                if (variant == 4) tt.tech.assume_saturation = true;
                if (variant == 5) tt.tech.dc_mode = DcMode::GmOverId;
                if (variant == 6) {
                    tt.tech.assume_saturation = true;
                    tt.tech.dc_mode = DcMode::GmOverId;
                }
                if (variant == 7) {
                    tt.tech.dc_mode = DcMode::GmOverId;
                    tt.prune = false;
                }
                try {
                    tfr = analyze_tf(c, tt);
                    got = tfr.has_transfer;
                } catch (...) {
                    got = false;
                }
            }
            if (!got) return false;
            ex ss = tfr.transfer.params.get("s");
            int nz = 0, dz = 0;
            for (const auto& f : tfr.transfer.pruned.num_factors)
                if (f.origin_s) ++nz;
            for (const auto& f : tfr.transfer.pruned.den_factors)
                if (f.origin_s) ++dz;
            ex np = tfr.transfer.pruned.num_poly * GiNaC::pow(ss, nz);
            ex dp = tfr.transfer.pruned.den_poly * GiNaC::pow(ss, dz);
            int nd = 0, dd = 0;
            try {
                nd = np.has(ss) ? np.degree(ss) : 0;
                dd = dp.has(ss) ? dp.degree(ss) : 0;
            } catch (...) {
                return false;
            }
            if (dd < 0 || dd > 4 || nd < 0 || nd > 4) return false;
            std::vector<ex> nc, dc;
            for (int k = 0; k <= nd; ++k) nc.push_back(np.coeff(ss, k));
            for (int k = 0; k <= dd; ++k) dc.push_back(dp.coeff(ss, k));
            const double w = 2.0 * M_PI * sn.freq;
            const double db = syms::mag_db_at(tfr.transfer, w);
            const double ph = syms::phase_deg_at(tfr.transfer, w);
            if (!std::isfinite(db) || !std::isfinite(ph)) return false;
            double h0 = 0.0;
            try {
                const double db0 = syms::mag_db_at(tfr.transfer, 0.0);
                if (std::isfinite(db0)) h0 = std::pow(10.0, db0 / 20.0);
            } catch (...) {
                h0 = 0.0;
            }
            terms.push_back({&cc, sn, std::pow(10.0, db / 20.0),
                             ph * M_PI / 180.0, h0, nc, dc});
        } catch (...) {
            return false;
        }
    }
    if (terms.empty()) return false;

    double h = s.t_step;
    for (const auto& t : terms) h = std::min(h, 1.0 / (40.0 * t.sine.freq));
    if (!(h > 0.0)) h = 1e-9;
    const long steps = long(std::ceil(s.t_stop / h - 1e-12));
    if (steps < 0 || steps > 200000) return false;

    cr.kind = AnalysisKind::Transient;
    cr.title = "Transient (steady-state sine)";
    cr.has_time = true;
    cr.time_label = s.output;
    cr.text = s.output + " steady-state sine";

    ex t_sym = GiNaC::symbol("t");
    ex total = 0;
    for (size_t i = 0; i < terms.size(); ++i) {
        const Term& t = terms[i];
        const std::string omega_name =
            terms.size() == 1 ? "omega" : ("omega_" + std::to_string(i + 1));
        ex omega = GiNaC::symbol(omega_name);
        ex u = t_sym; // steady-state assumption: no sine start-up delay
        ex num_re = 0, num_im = 0, den_re = 0, den_im = 0;
        auto split = [&](const std::vector<ex>& poly, ex& re, ex& im) {
            for (size_t k = 0; k < poly.size(); ++k) {
                ex term = poly[k] * GiNaC::pow(omega, int(k));
                const int q = int(k / 2);
                ex sign = (q % 2) ? ex(-1) : ex(1);
                if (k % 2 == 0)
                    re += sign * term;
                else
                    im += sign * term;
            }
        };
        split(t.nc, num_re, num_im);
        split(t.dc, den_re, den_im);
        ex amp = GiNaC::sqrt(num_re * num_re + num_im * num_im) /
                 GiNaC::sqrt(den_re * den_re + den_im * den_im);
        ex phase;
        if (t.dc.size() == 2) {
            // Keep the familiar first-order atan form for a single pole.
            const ex& a0 = t.nc[0];
            const ex a1 = t.nc.size() > 1 ? t.nc[1] : ex(0);
            if (a0.is_zero())
                phase = ex(M_PI / 2) -
                        GiNaC::atan(t.dc[1] * omega);
            else
                phase = GiNaC::atan(a1 * omega / a0) -
                        GiNaC::atan(t.dc[1] * omega);
        } else {
            phase = GiNaC::atan2(num_im, num_re) -
                    GiNaC::atan2(den_im, den_re);
        }
        total += t.nc[0] * ex(t.sine.offset) +
                 ex(t.sine.amplitude) * amp * GiNaC::sin(omega * u + phase);
    }
    std::string eq = s.output + "(t) = " + pretty(total);
    std::string tex = "\\mathrm{" + s.output + "}(t) = " + to_latex(total);
    cr.latex = tex;
    cr.latex_report = "\\text{Steady-state sine response}\\quad " + tex + "\n";
    cr.report =
        std::string("Transient analysis -- steady-state sine (") +
        (all_linear ? "linear circuit" : "small-signal model") + ")\n"
        "The input is assumed to have been running for a long time; the\n"
        "startup exponential is intentionally omitted.\n";
    cr.report += "f = " + eng::format_eng(terms.front().sine.freq, 6) +
                 " Hz\n";
    for (size_t i = 0; i < terms.size(); ++i) {
        const std::string omega_name =
            terms.size() == 1 ? "omega" : ("omega_" + std::to_string(i + 1));
        cr.report += "  " + omega_name + " = 2*pi*" +
                     eng::format_eng(terms[i].sine.freq, 6) + " rad/s\n";
    }
    for (const auto& t : terms) {
        cr.report += "  " + t.source->ref + ": |H| = " +
                     eng::format_eng(t.mag, 6) + ", phase = " +
                     eng::format_eng(t.phase * 180.0 / M_PI, 6) + " deg\n";
        cr.values.push_back({"|H(" + t.source->ref + ")|",
                             eng::format_eng(t.mag, 6)});
        cr.values.push_back({"phase(" + t.source->ref + ")",
                             eng::format_eng(t.phase * 180.0 / M_PI, 6) +
                                 " deg"});
    }
    cr.report += "\n" + eq + "\n";
    for (long k = 0; k <= steps; ++k) {
        const double time = std::min(s.t_stop, double(k) * h);
        double y = 0.0;
        for (const auto& t : terms) {
            const double w = 2.0 * M_PI * t.sine.freq;
            const double u = time;
            y += t.sine.offset * t.h0;
            y += t.sine.amplitude * t.mag *
                 std::sin(w * u + t.phase);
        }
        cr.time.push_back(time);
        cr.time_values.push_back(y);
    }
    cr.summary = s.output + " steady-state sine";
    return true;
}

CardResult analyze_transient(const Circuit& c, const AnalysisSpec& s) {
    CardResult cr;
    cr.kind = AnalysisKind::Transient;
    cr.title = "Transient";

    if (analyze_sine_steady_state(c, s, cr)) return cr;

    MosModel nm, pm;
    nm.level = 1;
    nm.vto = s.tech.vthn;
    nm.kp = s.tech.uncox;
    pm.level = 1;
    pm.pmos = true;
    pm.vto = s.tech.vthp;
    pm.kp = s.tech.upcox;

    TransientOptions to;
    to.t_step = s.t_step;
    to.t_stop = s.t_stop;
    to.t_start = s.t_start;
    std::string auto_step_note;
    for (const auto& cc : c.comps) {
        if (cc.kind != Kind::V && cc.kind != Kind::I) continue;
        SourceTiming timing = transient_source_timing(cc);
        if (!timing.has_period || !(timing.period > 0.0)) continue;
        const double h = timing.period / 40.0;
        if (h < to.t_step) {
            to.t_step = h;
            auto_step_note = "time step reduced to " + eng::format_si(h, 6) +
                             " s to resolve " + cc.ref + " (" +
                             eng::format_si(timing.period, 6) + " s period)\n";
        }
    }
    // A step is a one-shot edge. Use the reactive time constants to keep the
    // edge from being stretched into a numerical ramp, and shorten an
    // over-long stop time to a range where the step can actually be seen.
    {
        StepTimeScale scale = step_time_scale(c);
        if (scale.applicable && scale.needed_stop > 0.0 &&
            scale.only_step_sources && to.t_stop > scale.needed_stop) {
            auto_step_note += "stop time shortened to " +
                              eng::format_si(scale.needed_stop, 6) +
                              " s to show the step (slowest time constant " +
                              eng::format_si(scale.tau_max, 6) + " s)\n";
            to.t_stop = scale.needed_stop;
        }
        if (scale.applicable && scale.h > 0.0 && scale.h < to.t_step) {
            auto_step_note += "time step reduced to " +
                              eng::format_si(scale.h, 6) +
                              " s to resolve the step edge (fastest time "
                              "constant " +
                              eng::format_si(scale.tau_min, 6) + " s)\n";
            to.t_step = scale.h;
        }
        long steps = long(std::ceil(to.t_stop / to.t_step - 1e-12));
        if (steps > 200000) {
            to.t_step = to.t_stop / 200000.0;
            auto_step_note += "time step limited to " +
                              eng::format_si(to.t_step, 6) +
                              " s by the point limit; reduce the stop time for "
                              "more edge detail\n";
        }
    }
    TransientResult tr = solve_transient_numeric(c, nm, pm, s.tech.vdd, to);
    std::string numeric_error;
    if (!tr.ok) {
        // The symbolic small-signal equation is still useful even when the
        // large-signal Newton solve cannot follow a hard step (a cascoded
        // mirror is the usual case). Keep a placeholder point so the same
        // output/equation path can run; the report says the plot is absent.
        numeric_error = tr.error;
        tr.points.clear();
        TransientPoint p;
        p.t = 0.0;
        tr.points.push_back(p);
    }
    if (tr.points.empty())
        throw std::runtime_error("transient: no output points");

    auto trim = [](std::string x) {
        while (!x.empty() && std::isspace((unsigned char)x.front()))
            x.erase(x.begin());
        while (!x.empty() && std::isspace((unsigned char)x.back())) x.pop_back();
        return x;
    };
    auto node_voltage = [](const TransientPoint& p, const std::string& node) {
        if (node.empty() || node == "0" || node == "GND") return 0.0;
        auto it = p.node_v.find(node);
        return it == p.node_v.end() ? 0.0 : it->second;
    };
    auto strip_v = [&](std::string t, std::string& node) {
        t = trim(t);
        if (t.size() > 3 && (t[0] == 'V' || t[0] == 'v') && t[1] == '(' &&
            t.back() == ')') {
            node = trim(t.substr(2, t.size() - 3));
            return true;
        }
        return false;
    };
    std::string out = trim(s.output);
    std::string node_a, node_b, branch;
    bool is_current = false;
    bool is_diff = false;
    if (out.rfind("I(", 0) == 0 || out.rfind("i(", 0) == 0) {
        if (out.size() > 3 && out.back() == ')') {
            branch = trim(out.substr(2, out.size() - 3));
            is_current = true;
        }
    } else if (out.rfind("V(", 0) == 0 || out.rfind("v(", 0) == 0) {
        // V(a)-V(b) is the only two-node form the transient card needs.
        const size_t dash = out.find(")-V(");
        if (dash != std::string::npos) {
            node_a = trim(out.substr(2, dash - 2));
            node_b = trim(out.substr(dash + 4,
                                     out.size() - (dash + 4) - 1));
            is_diff = true;
        } else {
            strip_v(out, node_a);
        }
    } else {
        node_a = out;
    }
    if (node_a.empty() && !is_current)
        throw std::runtime_error("transient: choose an output such as V(out)");
    const std::string label = is_current ? "I(" + branch + ")"
                             : is_diff  ? "V(" + node_a + ")-V(" + node_b + ")"
                                        : "V(" + node_a + ")";

    auto value_at = [&](const TransientPoint& p) -> double {
        if (is_current) {
            auto it = p.branch_i.find(branch);
            return it == p.branch_i.end() ? 0.0 : it->second;
        }
        double v = node_voltage(p, node_a);
        if (is_diff) v -= node_voltage(p, node_b);
        return v;
    };

    // Keep the serialized waveform bounded while still preserving the shape.
    const size_t max_points = 5000;
    const size_t stride =
        std::max<size_t>(1, (tr.points.size() + max_points - 1) / max_points);
    for (size_t i = 0; i < tr.points.size(); i += stride) {
        cr.time.push_back(tr.points[i].t);
        cr.time_values.push_back(value_at(tr.points[i]));
    }
    if (cr.time.empty() || cr.time.back() != tr.points.back().t) {
        cr.time.push_back(tr.points.back().t);
        cr.time_values.push_back(value_at(tr.points.back()));
    }

    // A STEP source is an ideal discontinuity, but the fixed-step solver only
    // stores one sample per grid point. If the requested output is the source
    // node itself, the first sample after the edge and the last before it get
    // joined by a line and read as a ramp. Put both limits at the edge into the
    // plot. Energy-storage nodes keep their continuous numerical waveform.
    if (!is_current && !is_diff) {
        struct Edge { double t, before, after; };
        std::vector<Edge> edges;
        for (const auto& cc : c.comps) {
            if (cc.kind != Kind::V) continue;
            SourceStep ss = transient_step_info(cc);
            if (!ss.is_step) continue;
            if (node_a != cc.nodes[0] && node_a != cc.nodes[1]) continue;
            if (ss.delay < 0.0 || ss.delay > to.t_stop) continue;
            edges.push_back({ss.delay, ss.before, ss.after});
        }
        if (!edges.empty()) {
            std::vector<std::pair<double, double>> series;
            series.reserve(cr.time.size() + edges.size() * 2);
            for (size_t i = 0; i < cr.time.size(); ++i)
                series.push_back({cr.time[i], cr.time_values[i]});
            for (const auto& e : edges) {
                series.push_back({e.t, e.before});
                series.push_back({e.t, e.after});
            }
            std::stable_sort(series.begin(), series.end(),
                             [](const auto& a, const auto& b) {
                                 return a.first < b.first;
                             });
            cr.time.clear();
            cr.time_values.clear();
            for (const auto& p : series) {
                cr.time.push_back(p.first);
                cr.time_values.push_back(p.second);
            }
        }
    }
    cr.has_time = true;
    cr.time_label = label;
    cr.text = label + " vs time";

    const TransientPoint& last = tr.points.back();
    char b[256];
    std::snprintf(b, sizeof(b),
                  "Transient analysis -- backward Euler\n"
                  "t_step = %.6g s, t_stop = %.6g s, points = %zu\n",
                  to.t_step, to.t_stop, tr.points.size());
    cr.report = b;
    if (!auto_step_note.empty()) cr.report += auto_step_note;
    if (!numeric_error.empty()) {
        cr.report += "numeric waveform unavailable: " + numeric_error +
                     "\n(symbolic small-signal equation follows)\n";
    }
    cr.report += "----------------------------------------\n";
    std::snprintf(b, sizeof(b), "final %s = %.9g\n", label.c_str(),
                  value_at(last));
    cr.report += b;
    cr.values.push_back({label, eng::format_si(value_at(last), 8)});
    if (!last.mos_region.empty()) {
        cr.report += "\nDevice regions (locked from DC):\n";
        for (const auto& kv : last.mos_region) {
            cr.report += "  " + kv.first + ": " +
                         std::string(mos_region_name(kv.second)) + "\n";
            cr.values.push_back({"region(" + kv.first + ")",
                                 mos_region_name(kv.second)});
        }
    }
    // Add the closed-form time-domain equation alongside the numerical
    // waveform. The transfer engine supplies the small-signal H(s) for
    // transistor circuits as well, so a simple first-order gm*R stage still
    // gets the hand equation instead of only a plot.
    std::string eq_text, eq_latex, eq_note;
    {
        std::string src = s.input_ref;
        const Component* source = src.empty() ? nullptr : c.find(src);
        if (!source) {
            for (const auto& cc : c.comps)
                if (cc.kind == Kind::V || cc.kind == Kind::I) {
                    source = &cc;
                    src = cc.ref;
                    break;
                }
        }
        bool have_step = false;
        double step_amp = 0.0;
        if (source && !source->value_text.empty()) {
            const std::string w = trim(source->value_text);
            std::string lw = w;
            for (char& ch : lw) ch = char(std::tolower((unsigned char)ch));
            const size_t open = w.find('(');
            const size_t close = w.rfind(')');
            if (open != std::string::npos && close > open &&
                lw.rfind("step", 0) == 0) {
                std::string body = w.substr(open + 1, close - open - 1);
                for (char& ch : body)
                    if (ch == ',') ch = ' ';
                std::istringstream is(body);
                std::string t0, t1;
                if (is >> t0 >> t1) {
                    double v0 = 0.0, v1 = 0.0;
                    if (eng::parse_value(t0, v0) && eng::parse_value(t1, v1)) {
                        step_amp = v1 - v0;
                        have_step = true;
                    }
                }
            }
        }
        if (source && have_step) {
            try {
                // The closed form is a small-signal linearization, so it has
                // to be the same linearization the waveform settled into:
                // sync the device parameters the symbolic model reads (gm,
                // ro) from the MOSFETs at the settled operating point (the
                // last waveform point), filling only parameters the user has
                // not set, and run the source levels at their end-of-run
                // value so the operating point is the settled one.
                Circuit c_eq = c;
                for (auto& cc : c_eq.comps) {
                    if (cc.kind != Kind::V && cc.kind != Kind::I) continue;
                    cc.dc_text = eng::format_eng(
                        transient_source_value(cc, to.t_stop, to.t_stop), 12);
                }
                {
                    const TransientPoint& settled = tr.points.back();
                    for (auto& cc : c_eq.comps) {
                        if (cc.kind != Kind::NMOS && cc.kind != Kind::PMOS)
                            continue;
                        const MosModel& mm =
                            (cc.kind == Kind::NMOS) ? nm : pm;
                        const double vgs =
                            node_voltage(settled, cc.nodes[1]) -
                            node_voltage(settled, cc.nodes[2]);
                        const double vds =
                            node_voltage(settled, cc.nodes[0]) -
                            node_voltage(settled, cc.nodes[2]);
                        MosEval e = eval_mos(mm, cc.param_estimate("W"),
                                             cc.param_estimate("L"), vgs,
                                             vds);
                        if (std::fabs(e.gm) > 0.0 &&
                            cc.param_text.find("gm") ==
                                cc.param_text.end() &&
                            cc.param_enabled("gm")) {
                            cc.param_text["gm"] = eng::format_eng(e.gm, 6);
                            cc.param_on["gm"] = true;
                        }
                        if (e.gds > 0.0 && std::isfinite(e.gds) &&
                            cc.param_text.find("ro") ==
                                cc.param_text.end() &&
                            cc.param_enabled("ro")) {
                            cc.param_text["ro"] =
                                eng::format_eng(1.0 / e.gds, 6);
                            cc.param_on["ro"] = true;
                        } else if (cc.param_text.find("ro") ==
                                       cc.param_text.end() &&
                                   cc.param_enabled("ro")) {
                            // The model has no channel-length modulation at
                            // this bias (gds == 0): ro is infinite, so the
                            // symbolic ro (enabled by default at 100k) would
                            // soften the gain. Drop it to match the model.
                            cc.param_on["ro"] = false;
                        }
                    }
                }
                AnalysisSpec tf = s;
                tf.kind = AnalysisKind::TransferFunction;
                tf.input_ref = src;
                tf.output = s.output;
                CardResult tfr;
                bool got = false;
                for (int variant = 0; variant < 8 && !got; ++variant) {
                    AnalysisSpec tt = tf;
                    if (variant == 1) tt.prune = false;
                    if (variant == 2) {
                        tt.prune = true;
                        tt.approx_factor = false;
                    }
                    if (variant == 3) {
                        tt.prune = false;
                        tt.approx_factor = false;
                    }
                    if (variant == 4) tt.tech.assume_saturation = true;
                    if (variant == 5) tt.tech.dc_mode = DcMode::GmOverId;
                    try {
                        tfr = analyze_tf(c_eq, tt);
                        got = tfr.has_transfer;
                    } catch (...) {
                        got = false;
                    }
                }
                if (got) {
                    ex s_sym = tfr.transfer.params.get("s");
                    auto origins = [](const Pruned& p) {
                        int nz = 0, dz = 0;
                        for (const auto& f : p.num_factors)
                            if (f.origin_s) ++nz;
                        for (const auto& f : p.den_factors)
                            if (f.origin_s) ++dz;
                        return std::make_pair(nz, dz);
                    };
                    std::pair<int, int> od = origins(tfr.transfer.pruned);
                    int nz = od.first, dz = od.second;
                    ex np =
                        tfr.transfer.pruned.num_poly *
                        GiNaC::pow(s_sym, nz);
                    ex dp =
                        tfr.transfer.pruned.den_poly *
                        GiNaC::pow(s_sym, dz);
                    // A second-order hand equation prints its time constants
                    // in physical form, which needs the polynomial's symbolic
                    // coefficients. The approximate-factoring path rebuilds
                    // them from numeric roots (right response, useless as a
                    // hand equation), so retry with it off and take the
                    // symbolic polynomial when it is the same degree. Skip
                    // the retry entirely when the coefficients are already
                    // symbolic -- that is a whole extra TF solve for nothing.
                    {
                        int dd0 = 0;
                        bool numeric_top = false;
                        try {
                            dd0 = dp.has(s_sym) ? dp.degree(s_sym) : 0;
                            ex top = dp.coeff(s_sym, dd0);
                            numeric_top = is_a<GiNaC::numeric>(top);
                        } catch (...) {
                        }
                        if (dd0 != 2 || !numeric_top) goto have_coeffs;
                        AnalysisSpec tt = tf;
                        tt.approx_factor = false;
                        try {
                            CardResult tfr2 = analyze_tf(c, tt);
                            if (tfr2.has_transfer) {
                                std::pair<int, int> od2 =
                                    origins(tfr2.transfer.pruned);
                                ex np2 = tfr2.transfer.pruned.num_poly *
                                         GiNaC::pow(s_sym, od2.first);
                                ex dp2 = tfr2.transfer.pruned.den_poly *
                                         GiNaC::pow(s_sym, od2.second);
                                int ddx = 0;
                                try {
                                    ddx = dp2.has(s_sym)
                                              ? dp2.degree(s_sym)
                                              : 0;
                                } catch (...) {
                                    ddx = -1;
                                }
                                if (ddx == 2) {
                                    np = np2;
                                    dp = dp2;
                                    nz = od2.first;
                                    dz = od2.second;
                                }
                            }
                        } catch (...) {
                        }
                    }
                    have_coeffs:
                    int nd = 0, dd = 0;
                    try {
                        nd = np.has(s_sym) ? np.degree(s_sym) : 0;
                        dd = dp.has(s_sym) ? dp.degree(s_sym) : 0;
                    } catch (...) {
                        dd = -1;
                    }
                    if (dd == 0 && nd == 0) {
                        ex a0 = np.coeff(s_sym, 0);
                        ex v = ex(step_amp) * a0;
                        eq_text = label + "(t) = " + pretty(v);
                        eq_latex = label + "(t) = " + to_latex(v);
                    } else if (dd == 1 && nd <= 1) {
                        ex a0 = np.coeff(s_sym, 0);
                        ex a1 = nd == 1 ? np.coeff(s_sym, 1) : ex(0);
                        ex b1 = dp.coeff(s_sym, 1);
                        if (!b1.is_zero()) {
                            const std::string tau = pretty(b1);
                            std::string expr, tex;
                            const double amp = step_amp;
                            if (a1.is_zero()) {
                                std::string a0t = pretty(a0);
                                if (a0.is_equal(ex(1))) {
                                    expr = "(1 - exp(-t/(" + tau + ")))";
                                    tex = "\\left(1 - e^{-t/\\left(" +
                                          to_latex(b1) + "\\right)}\\right)";
                                } else {
                                    expr = "(" + a0t +
                                           "*(1 - exp(-t/(" + tau + "))))";
                                    tex = "\\left(" + to_latex(a0) +
                                          "\\left(1 - e^{-t/\\left(" +
                                          to_latex(b1) + "\\right)}\\right)\\right)";
                                }
                            } else if (a0.is_zero()) {
                                ex k = (a1 / b1).normal();
                                expr = "(" + pretty(k) + "*exp(-t/(" + tau +
                                       ")))";
                                tex = to_latex(k) + "\\,e^{-t/\\left(" +
                                      to_latex(b1) + "\\right)}";
                            } else {
                                ex k = (a1 / b1 - a0).normal();
                                expr = "(" + pretty(a0) + " + " + pretty(k) +
                                       "*exp(-t/(" + tau + ")))";
                                tex = to_latex(a0) + " + " + to_latex(k) +
                                      "\\,e^{-t/\\left(" + to_latex(b1) +
                                      "\\right)}";
                            }
                            const std::string amp_txt =
                                eng::format_eng(amp, 4);
                            if (std::fabs(amp - 1.0) > 1e-12) {
                                expr = amp_txt + "*" + expr;
                                tex = to_latex(ex(amp)) + "\\left(" + tex +
                                      "\\right)";
                            }
                            eq_text = label + "(t) = " + expr;
                            eq_latex = label + "(t) = " + tex;
                        }
                    } else if (dd == 2 && nd <= 2) {
                        // A two-capacitor network is still a hand equation: two
                        // real poles give the sum of two exponentials. The
                        // coefficients are evaluated from the low-entropy
                        // quadratic; the printed form keeps tau1/tau2 and
                        // K1/K2 as named quantities, with their values in the
                        // note, rather than burying the reader in a quartic.
                        ex a0 = np.coeff(s_sym, 0);
                        ex a1 = nd >= 1 ? np.coeff(s_sym, 1) : ex(0);
                        ex a2 = nd >= 2 ? np.coeff(s_sym, 2) : ex(0);
                        ex b1 = dp.coeff(s_sym, 1);
                        ex b2 = dp.coeff(s_sym, 2);
                        // Factored, so squaring keeps (R1 + R2)^2 grouped
                        // instead of distributing C2 into the sum first.
                        ex b1f = GiNaC::factor(b1);
                        if (!b2.is_zero()) {
                            ex disc = b1f * b1f - 4 * b2;
                            double disc_v = 0.0;
                            try {
                                disc_v = syms::eval_complex(
                                             disc, tfr.transfer.params, 0.0)
                                             .real();
                            } catch (...) {
                                disc_v = 0.0;
                            }
                            if (disc_v > 0.0) {
                                ex sq = GiNaC::sqrt(disc);
                                ex r1 = (-b1f - sq) / (2 * b2);
                                ex r2 = (-b1f + sq) / (2 * b2);
                                ex n1 = a0 + a1 * r1 + a2 * r1 * r1;
                                ex n2 = a0 + a1 * r2 + a2 * r2 * r2;
                                ex k1 =
                                    (n1 / (r1 * b2 * (r1 - r2))).normal();
                                ex k2 =
                                    (n2 / (r2 * b2 * (r2 - r1))).normal();
                                ex tau1 = (-1 / r1).normal();
                                ex tau2 = (-1 / r2).normal();
                                auto tau_text = [](const ex& x) {
                                    try {
                                        const double v =
                                            GiNaC::ex_to<GiNaC::numeric>(
                                                x.eval())
                                                .to_double();
                                        return eng::format_si(v, 6);
                                    } catch (...) {
                                        return pretty(x);
                                    }
                                };
                                const std::string amp_txt =
                                    eng::format_eng(step_amp, 4);
                                std::string body =
                                    pretty(a0) + " + K1*exp(-t/tau1) + " +
                                    "K2*exp(-t/tau2)";
                                std::string body_tex =
                                    to_latex(a0) +
                                    " + K_1\\,e^{-t/\\tau_1} + "
                                    "K_2\\,e^{-t/\\tau_2}";
                                if (std::fabs(step_amp - 1.0) > 1e-12) {
                                    body = amp_txt + "*(" + body + ")";
                                    body_tex = to_latex(ex(step_amp)) +
                                               "\\left(" + body_tex + "\\right)";
                                }
                                eq_text = label + "(t) = " + body;
                                eq_latex = label + "(t) = " + body_tex +
                                           "\\quad \\tau_1=" +
                                           to_latex(tau1) + ",\\;\\tau_2=" +
                                           to_latex(tau2) + ",\\;K_1=" +
                                           to_latex(k1) + ",\\;K_2=" +
                                           to_latex(k2);
                                eq_note =
                                    "second-order real-pole response; tau1 = " +
                                    tau_text(tau1) + " s, tau2 = " +
                                    tau_text(tau2) + " s, K1 = " + pretty(k1) +
                                    ", K2 = " + pretty(k2);
                            } else if (disc_v < 0.0) {
                                // Underdamped pair. With a constant numerator
                                // the step response has the textbook form
                                //   K*(1 - e^{-t/tau}*(cos(omega_d*t) +
                                //        sin(omega_d*t)/(tau*omega_d)))
                                // in which only tau and omega_d are named;
                                // with numerator zeros the general two-term
                                // form keeps Kc/Ks.
                                ex alpha = (-b1f / (2 * b2)).normal();
                                // No .normal() on wd: it expands (R1 + R2)^2
                                // into four flat terms, and the grouped power
                                // is the form a hand equation keeps.
                                ex wd = GiNaC::sqrt(4 * b2 - b1f * b1f) /
                                        (2 * b2);
                                if (!alpha.is_zero()) {
                                    ex tau = (-1 / alpha).normal();
                                    const std::string amp_txt =
                                        eng::format_eng(step_amp, 4);
                                    std::string body, body_tex;
                                    if (nd == 0) {
                                        body = "(1 - exp(-t/tau)*(cos(omega_d*t)"
                                               " + sin(omega_d*t)/(tau*omega_d)))";
                                        body_tex =
                                            "\\left(1 - e^{-t/\\tau}"
                                            "\\left(\\cos(\\omega_d t)"
                                            "+\\frac{1}{\\tau\\,\\omega_d}"
                                            "\\sin(\\omega_d t)\\right)"
                                            "\\right)";
                                        if (!a0.is_equal(ex(1))) {
                                            body = "(" + pretty(a0) + "*" +
                                                   body + ")";
                                            body_tex =
                                                "\\left(" + to_latex(a0) +
                                                "*" + body_tex + "\\right)";
                                        }
                                    } else {
                                        ex nre = a0 + a1 * alpha +
                                                 a2 * (alpha * alpha -
                                                       wd * wd);
                                        ex nim = a1 * wd + 2 * a2 * alpha * wd;
                                        ex dre = b1f + 2 * b2 * alpha;
                                        ex dim = 2 * b2 * wd;
                                        ex dre2 = alpha * dre - wd * dim;
                                        ex dim2 = alpha * dim + wd * dre;
                                        ex den2 = dre2 * dre2 + dim2 * dim2;
                                        ex kc = (2 * (nre * dre2 + nim * dim2) /
                                                 den2)
                                                    .normal();
                                        ex ks = (-2 *
                                                     (nim * dre2 - nre * dim2) /
                                                 den2)
                                                    .normal();
                                        body = pretty(a0) +
                                               " + exp(-t/tau)*(Kc*cos(omega_d*t)"
                                               " + Ks*sin(omega_d*t))";
                                        body_tex = to_latex(a0) +
                                                   " + e^{-t/\\tau}\\left(K_c"
                                                   "\\cos(\\omega_d t)+K_s"
                                                   "\\sin(\\omega_d t)"
                                                   "\\right)";
                                    }
                                    if (std::fabs(step_amp - 1.0) > 1e-12) {
                                        body = amp_txt + "*" + body;
                                        body_tex = to_latex(ex(step_amp)) +
                                                   "\\left(" + body_tex +
                                                   "\\right)";
                                    }
                                    eq_text = label + "(t) = " + body;
                                    eq_latex = label + "(t) = " + body_tex +
                                               "\\quad \\tau=" +
                                               to_latex(tau) +
                                               ",\\;\\omega_d=" +
                                               to_latex(wd);
                                    // tau and omega_d in physical form (the
                                    // symbolic polynomial makes them R/C
                                    // expressions), with their values beside.
                                    double tau_n = 0.0, wd_n = 0.0;
                                    try {
                                        tau_n = syms::eval_complex(
                                                    tau, tfr.transfer.params,
                                                    0.0)
                                                    .real();
                                    } catch (...) {
                                    }
                                    try {
                                        wd_n = syms::eval_complex(
                                                   wd, tfr.transfer.params, 0.0)
                                                   .real();
                                    } catch (...) {
                                    }
                                    eq_note =
                                        "second-order complex-pole response; "
                                        "tau = " +
                                        pretty(tau) + " = " +
                                        eng::format_eng(tau_n, 4) + " s; "
                                        "omega_d = " +
                                        pretty(wd) + " = " +
                                        eng::format_si(wd_n, 5) + " rad/s";
                                }
                            }
                        }
                    }
                    // The output cannot jump: v(0+) is the t=0 node voltage,
                    // while the closed form's constant is the settled value.
                    // Add the initial value as a leading constant so the
                    // equation and the waveform share a reference, and say
                    // what the equation is.
                    if (!eq_text.empty() && !tr.points.empty()) {
                        const TransientPoint& p0 = tr.points.front();
                        double off = 0.0;
                        if (is_current) {
                            auto it = p0.branch_i.find(branch);
                            off = it == p0.branch_i.end() ? 0.0 : it->second;
                        } else if (is_diff) {
                            off = node_voltage(p0, node_a) -
                                  node_voltage(p0, node_b);
                        } else {
                            off = node_voltage(p0, node_a);
                        }
                        if (off != 0.0) {
                            const std::string pre = label + "(t) = ";
                            eq_text = pre + eng::format_eng(off, 6) + " + " +
                                      eq_text.substr(pre.size());
                            eq_latex = pre + eng::format_eng(off, 6) + " + " +
                                       eq_latex.substr(pre.size());
                            eq_note = (eq_note.empty() ? std::string()
                                                       : eq_note + "; ") +
                                      "small-signal: linearized about the "
                                      "settled operating point; the leading "
                                      "constant is v(0+)";
                        }
                    }
                }
            } catch (...) {
                // The symbolic transfer may be unavailable for a topology;
                // the numerical waveform is still valid.
            }
        }
        // A sine first-order response has a compact closed form. For the other
        // non-step waveforms keep the first-order convolution expression, so
        // every transient source still gets a symbolic output.
        if (eq_text.empty() && source) {
            try {
                AnalysisSpec tf = s;
                tf.kind = AnalysisKind::TransferFunction;
                tf.input_ref = src;
                tf.output = s.output;
                CardResult tfr;
                bool got = false;
                for (int variant = 0; variant < 8 && !got; ++variant) {
                    AnalysisSpec tt = tf;
                    if (variant == 1) tt.prune = false;
                    if (variant == 2) {
                        tt.prune = true;
                        tt.approx_factor = false;
                    }
                    if (variant == 3) {
                        tt.prune = false;
                        tt.approx_factor = false;
                    }
                    if (variant == 4) tt.tech.assume_saturation = true;
                    if (variant == 5) tt.tech.dc_mode = DcMode::GmOverId;
                    try {
                        tfr = analyze_tf(c, tt);
                        got = tfr.has_transfer;
                    } catch (...) {
                        got = false;
                    }
                }
                if (got) {
                    ex s_sym = tfr.transfer.params.get("s");
                    int nz = 0, dz = 0;
                    for (const auto& f : tfr.transfer.pruned.num_factors)
                        if (f.origin_s) ++nz;
                    for (const auto& f : tfr.transfer.pruned.den_factors)
                        if (f.origin_s) ++dz;
                    ex np =
                        tfr.transfer.pruned.num_poly *
                        GiNaC::pow(s_sym, nz);
                    ex dp =
                        tfr.transfer.pruned.den_poly *
                        GiNaC::pow(s_sym, dz);
                    int nd = 0, dd = 0;
                    try {
                        nd = np.has(s_sym) ? np.degree(s_sym) : 0;
                        dd = dp.has(s_sym) ? dp.degree(s_sym) : 0;
                    } catch (...) {
                        dd = -1;
                    }
                    if (dd == 1) {
                        ex a0 = np.coeff(s_sym, 0);
                        ex a1 = nd == 1 ? np.coeff(s_sym, 1) : ex(0);
                        ex b1 = dp.coeff(s_sym, 1);
                        if (!b1.is_zero()) {
                            const std::string tau = pretty(b1);
                            SourceSine sn = transient_sine_info(*source);
                            if (sn.is_sine && a1.is_zero() &&
                                sn.freq > 0.0 && std::fabs(sn.theta) < 1e-15) {
                                // Build this as a GiNaC expression rather than
                                // by concatenating strings: GiNaC cancels the
                                // 1*0 and 1*1 artifacts before printing.
                                ex t_sym = GiNaC::symbol("t");
                                ex omega = GiNaC::symbol("omega");
                                ex u = sn.delay > 0.0 ? t_sym - ex(sn.delay)
                                                      : t_sym;
                                ex den = 1 +
                                         GiNaC::pow(omega * b1, 2);
                                // One phase-shifted sine (steady state) plus
                                // the turn-on exponential needed to satisfy the
                                // zero initial condition at t=0. This is much
                                // easier to read than separate sin/cos terms.
                                ex phase = GiNaC::atan(omega * b1);
                                ex amp = a0 * ex(sn.amplitude) /
                                         GiNaC::sqrt(den);
                                ex steady = a0 * ex(sn.offset) +
                                            amp * GiNaC::sin(omega * u - phase);
                                ex turn_on =
                                    a0 * ex(sn.amplitude) * omega * b1 / den *
                                    GiNaC::exp(-u / b1);
                                ex resp = steady + turn_on;
                                std::string expr = pretty(resp);
                                std::string tex = to_latex(resp);
                                if (sn.delay > 0.0) {
                                    expr += " for t >= " +
                                            pretty(ex(sn.delay));
                                    tex += "\\quad t\\ge " +
                                           to_latex(ex(sn.delay));
                                }
                                eq_text = label + "(t) = " + expr;
                                eq_latex = label + "(t) = " + tex;
                                eq_note =
                                    "steady-state sine + turn-on exponential "
                                    "from the zero initial condition";
                            } else if (!sn.is_sine) {
                                const std::string K = pretty(a0);
                                eq_text = label + "(t) = (" + K + "/(" + tau +
                                          "))*Integral(0,t," + src +
                                          "(x)*exp(-(t-x)/(" + tau + "))) + " +
                                          label + "(0)*exp(-t/(" + tau + "))";
                                eq_latex = label + "(t) = \\frac{" + to_latex(a0) +
                                           "}{" + to_latex(b1) +
                                           "}\\int_0^t " + src +
                                           "(\\xi)e^{-(t-\\xi)/" +
                                           to_latex(b1) + "}\\,d\\xi";
                            }
                        }
                    }
                }
            } catch (...) {
                // Keep the numerical result if the symbolic path is singular.
            }
        }
    }
    if (!eq_text.empty()) {
        std::string header = "Transient equation:\n  " + eq_text + "\n";
        if (!eq_note.empty()) header += "  (" + eq_note + ")\n";
        cr.report = header + "\n" + cr.report;
        cr.text = eq_text;
        cr.latex = eq_latex;
    }
    SimpleEqs simple = dc_simple_device_equations(c, s);
    if (!simple.text.empty()) {
        cr.report += "\n" + simple.text;
        cr.latex_report += simple.latex;
    }
    TransientOperatingPoint tsym =
        transient_symbolic_operating_point(c, s, is_current || is_diff ? ""
                                                                         : node_a);
    if (!tsym.text.empty()) {
        cr.report += "\n" + tsym.text;
        cr.latex_report += tsym.latex;
    }
    cr.summary = label + " transient, " + std::to_string(tr.points.size()) +
                 " points";
    cr.latex_report = "\\mathrm{" + label + "}\\ \\mathrm{vs}\\ t\n" +
                      cr.latex_report;
    return cr;
}

// ---------------------------------------------------------------------------
// dispatch
// ---------------------------------------------------------------------------

// The large-signal bias determines the small-signal parameters. In
// square-law mode gm seeding always runs (the small-signal model otherwise
// uses the component's gm estimate, which for a freshly placed device is
// just the 1 mS default). With the "bias from DC operating point" option
// (spec.bias_from_dc) the same solve also seeds ro, the DC-derived Cgs and
// the BJT gm -- in every mode, and respecting each component's parameter
// switches: a parasitic the component carries switched off stays ideal.
// Explicit values are always left alone: they are deliberate overrides.
Circuit apply_dc_bias_to_small_signal(const Circuit& cin,
                                      const AnalysisSpec& spec,
                                      std::string& note) {
    note.clear();
    Circuit c = cin;
    const bool square = spec.tech.dc_mode == DcMode::SquareLaw;
    if (!square && !spec.bias_from_dc) return c;

    MosModel nm, pm;
    if (spec.has_lib_models) {
        // The selected technology's own cards: they carry lambda/theta/eta
        // on top of the vto/kp the tech params mirror, so the solve (and the
        // ro it yields) is the process's, not the generic default's.
        nm = spec.lib_nmos;
        pm = spec.lib_pmos;
    } else {
        nm.level = 1;
        nm.vto = spec.tech.vthn;
        nm.kp = spec.tech.uncox;
        pm.level = 1;
        pm.pmos = true;
        pm.vto = spec.tech.vthp;
        pm.kp = spec.tech.upcox;
    }
    NumericDcResult nr = solve_dc_numeric(cin, nm, pm, spec.tech.vdd, &spec.bjt);
    if (!nr.ok) return c;

    for (const auto& op : nr.mos) {
        for (auto& cc : c.comps) {
            if (cc.ref != op.ref) continue;
            if (cc.kind != Kind::NMOS && cc.kind != Kind::PMOS) continue;
            const bool explicit_gm =
                cc.param_text.find("gm") != cc.param_text.end();
            if (!explicit_gm && cc.param_enabled("gm")) {
                const double gm = std::fabs(op.gm);
                if (gm > 0.0 && std::isfinite(gm)) {
                    cc.param_text["gm"] = eng::format_eng(gm, 6);
                    cc.param_on["gm"] = true;
                    note += "  gm(" + cc.ref + ") = " + eng::format_si(gm, 6) +
                            " S (from DC)\n";
                }
            }
            if (spec.bias_from_dc) {
                // ro = 1/gds from the operating point.
                const bool explicit_ro =
                    cc.param_text.find("ro") != cc.param_text.end();
                if (!explicit_ro && cc.param_enabled("ro") && op.gds > 1e-12) {
                    const double ro = 1.0 / op.gds;
                    if (std::isfinite(ro)) {
                        cc.param_text["ro"] = eng::format_eng(ro, 6);
                        cc.param_on["ro"] = true;
                        note += "  ro(" + cc.ref + ") = " +
                                eng::format_si(ro, 6) + " ohm (from DC)\n";
                    }
                }
                // Cgs: channel charge from the selected model's oxide
                // (2/3 WL*Cox in saturation, WL*Cox in triode) plus its gate
                // overlap. Without tox/cgso there is nothing physical to
                // build from (uCox alone cannot separate Cox from mobility),
                // so the capacitance is left to the component.
                const bool explicit_cgs =
                    cc.param_text.find("Cgs") != cc.param_text.end();
                if (!explicit_cgs && cc.param_enabled("Cgs") &&
                    spec.has_lib_models) {
                    const MosModel& mm =
                        (cc.kind == Kind::PMOS) ? spec.lib_pmos : spec.lib_nmos;
                    double cgs = 0.0;
                    if (mm.tox > 0.0) {
                        const double cox = 3.9 * 8.854e-12 / mm.tox;
                        const double w = cc.param_estimate("W");
                        const double l = cc.param_estimate("L");
                        const double k = op.region == MosRegion::Saturation
                                             ? 2.0 / 3.0
                                             : 1.0;
                        cgs = k * w * l * cox;
                    }
                    if (mm.cgso > 0.0) cgs += mm.cgso * cc.param_estimate("W");
                    if (cgs > 0.0 && std::isfinite(cgs)) {
                        cc.param_text["Cgs"] = eng::format_eng(cgs, 6);
                        cc.param_on["Cgs"] = true;
                        note += "  Cgs(" + cc.ref + ") = " +
                                eng::format_si(cgs, 6) + " F (from DC)\n";
                    }
                }
            }
            break;
        }
    }
    if (spec.bias_from_dc) {
        // BJT gm = Ic/VT from the same operating point.
        constexpr double kVT = 0.025852;
        for (const auto& op : nr.bjt) {
            for (auto& cc : c.comps) {
                if (cc.ref != op.ref) continue;
                if (cc.kind != Kind::NPN && cc.kind != Kind::PNP) continue;
                if (cc.param_text.find("gm") != cc.param_text.end()) continue;
                if (!cc.param_enabled("gm")) continue;
                const double gm = std::fabs(op.ic) / kVT;
                if (!(gm > 0.0) || !std::isfinite(gm)) continue;
                cc.param_text["gm"] = eng::format_eng(gm, 6);
                cc.param_on["gm"] = true;
                note += "  gm(" + cc.ref + ") = " + eng::format_si(gm, 6) +
                        " S (from DC)\n";
                break;
            }
        }
    }
    return c;
}

CardResult run_analysis(const Circuit& c, const AnalysisSpec& spec) {
    switch (spec.kind) {
        case AnalysisKind::DC: return analyze_dc(c, spec);
        case AnalysisKind::Transient: return analyze_transient(c, spec);
        default: break;
    }

    std::string bias_note;
    Circuit biased = apply_dc_bias_to_small_signal(c, spec, bias_note);
    CardResult cr;
    switch (spec.kind) {
        case AnalysisKind::TransferFunction: cr = analyze_tf(biased, spec); break;
        case AnalysisKind::AC: cr = analyze_ac(biased, spec); break;
        case AnalysisKind::PSRR: cr = analyze_psrr(biased, spec); break;
        case AnalysisKind::Differential:
            cr = analyze_differential(biased, spec);
            break;
        case AnalysisKind::LoopGain: cr = analyze_loop_gain(biased, spec); break;
        case AnalysisKind::ShortCircuitCurrent:
            cr = analyze_short_circuit(biased, spec);
            break;
        case AnalysisKind::InputImpedance: cr = analyze_zin(biased, spec); break;
        case AnalysisKind::OutputImpedance: cr = analyze_zout(biased, spec); break;
        case AnalysisKind::Noise: cr = analyze_noise(biased, spec); break;
        default: throw std::runtime_error("unknown analysis kind");
    }
    if (!bias_note.empty())
        cr.report = "Small-signal parameters from the DC operating point:\n" +
                    bias_note + "\n" + cr.report;
    return cr;
}

} // namespace syms
