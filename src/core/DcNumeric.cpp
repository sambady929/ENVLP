#include "core/DcNumeric.h"
#include "core/Eng.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>

namespace syms {

namespace {

// --- small dense linear solve (Gaussian elimination, partial pivoting) ------
bool solve_linear(std::vector<std::vector<double>>& A, std::vector<double>& b,
                  std::vector<double>& x) {
    int n = int(b.size());
    for (int col = 0; col < n; ++col) {
        int piv = col;
        double best = std::fabs(A[col][col]);
        for (int r = col + 1; r < n; ++r)
            if (std::fabs(A[r][col]) > best) { best = std::fabs(A[r][col]); piv = r; }
        if (best < 1e-18) return false;
        if (piv != col) {
            std::swap(A[piv], A[col]);
            std::swap(b[piv], b[col]);
        }
        double d = A[col][col];
        for (int r = col + 1; r < n; ++r) {
            double f = A[r][col] / d;
            if (f == 0.0) continue;
            for (int c = col; c < n; ++c) A[r][c] -= f * A[col][c];
            b[r] -= f * b[col];
        }
    }
    x.assign(n, 0.0);
    for (int r = n - 1; r >= 0; --r) {
        double s = b[r];
        for (int c = r + 1; c < n; ++c) s -= A[r][c] * x[c];
        x[r] = s / A[r][r];
    }
    return true;
}

} // namespace

const char* mos_region_name(MosRegion r) {
    switch (r) {
        case MosRegion::Subthreshold: return "subthreshold";
        case MosRegion::Triode: return "triode";
        case MosRegion::Saturation: return "saturation";
    }
    return "unknown";
}

// One MOSFET's drain current and its derivatives at a bias. Signed by
// polarity: for a PMOS everything is evaluated in magnitudes and the returned
// current is negated (drain current flows out of the source).
MosEval eval_mos(const MosModel& m, double w, double l, double vgs, double vds) {
    MosEval e;
    const double sgn = m.pmos ? -1.0 : 1.0;
    // Work in magnitudes for a PMOS.
    double Vgs = sgn * vgs;      // >= Vth to conduct
    double Vds = sgn * vds;
    double W = std::max(w, 1e-12);
    double L = std::max(l, 1e-12);
    double Vth = std::fabs(m.vto); // magnitude (a PMOS card stores a negative vto)
    // (No body terminal: the body is tied to the source, so Vbs = 0 and the
    // body-effect term drops out.)
    double Vov = Vgs - Vth;
    e.vov = sgn * Vov;
    const double k = m.kp * W / L;

    // Weak inversion. The current is an exponential in Vgs and has the
    // transport factor (1 - exp(-Vds/Vt)), so it vanishes at Vds = 0 and
    // saturates once Vds is a few thermal voltages. The subthreshold slope is
    // the usual n ≈ 1.35, thermal voltage ≈ 25.85 mV at 300 K.
    constexpr double kVt = 0.025852;
    constexpr double kSubSlope = 1.35;
    auto weak_inversion = [&](double vov) {
        const double nvt = kSubSlope * kVt;
        const double exp_gate =
            std::exp(std::max(-80.0, std::min(80.0, vov / nvt)));
        const double exp_drain =
            std::exp(std::max(-40.0, std::min(40.0, -Vds / kVt)));
        const double ispec = k * nvt * nvt;
        e.id = ispec * exp_gate * (1.0 - exp_drain);
        e.gm = e.id / nvt;
        e.gds = ispec * exp_gate * exp_drain / kVt;
        e.saturated = false;
        e.region = MosRegion::Subthreshold;
    };

    if (Vov <= 0.0) {
        weak_inversion(Vov);
        e.id *= sgn;
        return e;
    }
    // Output-conductance factor. lambda describes channel-length modulation in
    // saturation (Vds > 0); for Vds < 0 it must NOT apply or (1+lambda*Vds)
    // turns negative and flips the triode current, manufacturing spurious roots.
    const double lam = 1.0 + m.lambda * std::max(Vds, 0.0);
    if (m.level >= 3) {
        // Simplified level 3: mobility degradation + DIBL + lambda.
        double Vth_eff = Vth - m.eta * Vds;         // DIBL pulls Vth down
        double Vov3 = Vgs - Vth_eff;
        if (Vov3 <= 0.0) {
            weak_inversion(Vov3);
            e.id *= sgn;
            return e;
        }
        double denom = 1.0 + m.theta * Vov3;
        double vdsat = Vov3 / denom;
        if (Vds >= vdsat) {
            e.saturated = true;
            e.region = MosRegion::Saturation;
            double id0 = 0.5 * k * Vov3 * Vov3 / denom;
            e.id = id0 * lam;
            e.gm = k * Vov3 / (denom * denom) * lam;
            e.gds = id0 * m.lambda;
        } else {
            e.saturated = false;
            e.region = MosRegion::Triode;
            // Gradual channel: a smooth quadratic between 0 and vdsat.
            double f = Vds / vdsat;
            e.id = 0.5 * k * Vov3 * Vov3 / denom * (2.0 * f - f * f) * lam;
            e.gm = 0.9 * e.id / std::max(Vov3, 1e-6);
            e.gds = e.id / std::max(Vds, 1e-9);
        }
    } else {
        // Level 1 square law.
        double vdsat = Vov;
        if (Vds >= vdsat) {
            e.saturated = true;
            e.region = MosRegion::Saturation;
            e.id = 0.5 * k * Vov * Vov * lam;
            e.gm = k * Vov * lam;
            e.gds = 0.5 * k * Vov * Vov * m.lambda;
        } else {
            e.saturated = false;
            e.region = MosRegion::Triode;
            e.id = k * (Vov - 0.5 * Vds) * Vds * lam;
            e.gm = k * Vds * lam;
            e.gds = k * (Vov - Vds) * lam +
                    k * (Vov - 0.5 * Vds) * Vds * m.lambda;
        }
    }
    e.id *= sgn;
    // gm and gds are DERIVATIVES of the (signed) drain current: d(id)/d(vgs) and
    // d(id)/d(vds). For a PMOS both come out positive (id falls as vgs rises,
    // and vgs = -|vgs|), so they are left as the magnitudes computed above; only
    // the current itself is negated.
    return e;
}

BjtEval eval_bjt(double vbe, double vce, double isat, double beta, double go) {
    BjtEval e;
    // Forward magnitudes. The exponential is clamped so a wild iterate cannot
    // overflow; VT at 300 K.
    const double Vbe = std::max(0.0, vbe);
    const double Vce = std::max(0.0, vce);
    constexpr double kVt = 0.025852;
    const double x = std::min(Vbe / kVt, 30.0);
    e.ic = isat * std::exp(x);
    e.gm = e.ic / kVt;
    e.gds = go;
    e.gpi = e.gm / std::max(beta, 1.0);
    e.vbe = Vbe;
    e.vce = Vce;
    // Below ~Vbe - 0.45 V the collector junction is forward enough to matter;
    // the current law stays the forward one (back-of-envelope), the flag only
    // tells the report the device is out of active mode.
    e.saturated = Vce < Vbe - 0.45;
    return e;
}

NumericDcResult solve_dc_numeric(const Circuit& c, const MosModel& nmos_model,
                                 const MosModel& pmos_model, double vdd,
                                 const BjtDefaults* bjt) {
    NumericDcResult out;
    static const BjtDefaults kDefaultBjt;
    if (!bjt) bjt = &kDefaultBjt;

    // --- node index (ground excluded) ---
    std::vector<std::string> nodes;
    std::set<std::string> seen;
    auto add_node = [&](const std::string& raw) {
        std::string nd = (raw == "GND") ? "0" : raw;
        if (nd == "0") return;
        if (seen.insert(nd).second) nodes.push_back(nd);
    };
    for (const auto& cc : c.comps)
        for (const auto& n : cc.nodes) add_node(n);
    std::map<std::string, int> nidx;
    for (size_t i = 0; i < nodes.size(); ++i) nidx[nodes[i]] = int(i);
    auto N = [&](const std::string& raw) -> int {
        std::string nd = (raw == "GND") ? "0" : raw;
        if (nd == "0") return -1;
        auto it = nidx.find(nd);
        return it == nidx.end() ? -1 : it->second;
    };

    // Current-output controlled sources, stamped without a branch row:
    // CCCS (output current = gain * control-branch current) and G, the VCCS
    // (output current = gain * control-voltage difference).
    struct CtrlIsrc { int op = -1, on = -1; int ctrl_row = -1; double gain = 0.0; };
    std::vector<CtrlIsrc> cccs_out;
    struct Vccs { int op = -1, on = -1, cp = -1, cn = -1; double g = 0.0; };
    std::vector<Vccs> vccs_src;

    // --- voltage-source / inductor branches (extra current unknowns) ---
    // Dependent sources share the branch machinery: a VCVS/amp adds a branch
    // whose KVL row is a constraint instead of a fixed voltage, and the
    // current-controlled kinds add a 0 V "sense short" whose branch current
    // is the control. dep_type: 0 = plain source/inductor sense short,
    // 1 = floating VCVS (v(a)-v(b) = gain*(v(cp)-v(cn))), 2 = amp to ground
    // (v(a) = gain*v(cp)), 3 = CCVS output (v(a)-v(b) = gain*i(sense)).
    struct Branch {
        std::string ref;
        int a, b;
        double value;
        int dep_type = 0;
        int cp = -1, cn = -1, sense_row = -1;
        double gain = 0.0;
    };
    std::vector<Branch> branches;
    bool seen_vdd = false;
    for (const auto& cc : c.comps) {
        if (cc.kind == Kind::V) {
            double v = 0.0;
            eng::parse_value(cc.dc_text, v);
            branches.push_back({cc.ref, N(cc.nodes[0]), N(cc.nodes[1]), v});
        } else if (cc.kind == Kind::VDD) {
            // The rail voltage is a DC-analysis setting (tech.vdd), not a
            // per-symbol value. VDD is a single anonymous supply net, so
            // several VDD symbols are electrically one source on the same
            // rail: stamping a branch per symbol adds identical rows and makes
            // the Jacobian singular. (build_mna collapses them for exactly this
            // reason; the numeric solver has to as well.)
            if (seen_vdd) continue;
            seen_vdd = true;
            branches.push_back({cc.ref, N(cc.nodes[0]), -1, vdd});
        } else if (cc.kind == Kind::L) {
            branches.push_back({cc.ref, N(cc.nodes[0]), N(cc.nodes[1]), 0.0});
        } else if (cc.kind == Kind::E || cc.kind == Kind::FDOPAMP) {
            // floating dependent voltage source: v(out+) - v(out-) =
            // gain*(v(ctrl+) - v(ctrl-))
            Branch br{cc.ref, N(cc.nodes[0]), N(cc.nodes[1]), 0.0};
            br.dep_type = 1;
            br.cp = N(cc.nodes[2]);
            br.cn = N(cc.nodes[3]);
            br.gain = cc.estimate();
            branches.push_back(br);
        } else if (cc.kind == Kind::OPAMP || cc.kind == Kind::AMP) {
            // amplifier: v(out) = gain*(v(in+) - v(in-)), output to ground.
            // (AMP is the single-ended block: v(out) = gain*v(in).)
            Branch br{cc.ref, N(cc.kind == Kind::OPAMP ? cc.nodes[2]
                                                       : cc.nodes[1]),
                      -1, 0.0};
            br.dep_type = 2;
            if (cc.kind == Kind::OPAMP) {
                br.cp = N(cc.nodes[0]);
                br.cn = N(cc.nodes[1]);
            } else {
                br.cp = N(cc.nodes[0]);
                br.cn = -1;
            }
            br.gain = cc.estimate();
            branches.push_back(br);
        } else if (cc.kind == Kind::CCVS || cc.kind == Kind::CCCS) {
            // The input port is a 0 V sense short carrying the control
            // current; the dependent output is stamped by the source loops
            // below (CCVS) or through the sense branch current (CCCS).
            Branch sens{cc.ref + "__sense", N(cc.nodes[0]), N(cc.nodes[1]),
                        0.0};
            branches.push_back(sens);
            if (cc.kind == Kind::CCVS) {
                Branch br{cc.ref, N(cc.nodes[2]), N(cc.nodes[3]), 0.0};
                br.dep_type = 3;
                br.gain = cc.estimate();
                br.sense_row = int(branches.size() - 1);
                branches.push_back(br);
            } else {
                // CCCS: output current gain*i_sense flows op -> on; handled
                // as a controlled current source, no branch row.
                cccs_out.push_back({N(cc.nodes[2]), N(cc.nodes[3]),
                                    int(branches.size() - 1), cc.estimate()});
            }
        } else if (cc.kind == Kind::G) {
            // VCCS: i = g*(v(cp)-v(cn)) flows op -> on.
            vccs_src.push_back({N(cc.nodes[0]), N(cc.nodes[1]),
                                N(cc.nodes[2]), N(cc.nodes[3]), cc.estimate()});
        }
    }
    int nb = int(branches.size());
    int nvars = int(nodes.size()) + nb;

    // --- current sources ---
    struct Isrc { int a, b; double value; };
    std::vector<Isrc> isrcs;
    for (const auto& cc : c.comps) {
        if (cc.kind == Kind::I) {
            double v = 0.0;
            eng::parse_value(cc.dc_text, v);
            isrcs.push_back({N(cc.nodes[0]), N(cc.nodes[1]), v});
        }
    }

    std::vector<std::pair<double, double>> mos_wl; // per MOSFET: W, L
    std::vector<const MosModel*> mos_model;
    for (const auto& cc : c.comps) {
        if (cc.kind != Kind::NMOS && cc.kind != Kind::PMOS) continue;
        mos_wl.push_back({cc.param_estimate("W"), cc.param_estimate("L")});
        mos_model.push_back(cc.kind == Kind::NMOS ? &nmos_model : &pmos_model);
    }
    // BJTs run on the large-signal exponential law here (the symbolic
    // hybrid-pi is a linearization around an operating point someone else
    // set); IS and BF come from the component's parameters, ro from its
    // output conductance.
    struct BjtRef {
        std::string ref;
        int C = -1, B = -1, E = -1;
        double is = 0.0, beta = 100.0, go = 0.0;
        bool pnp = false;
    };
    std::vector<BjtRef> bjts;
    for (const auto& cc : c.comps) {
        if (cc.kind != Kind::NPN && cc.kind != Kind::PNP) continue;
        BjtRef b;
        b.ref = cc.ref;
        b.C = N(cc.nodes[0]);
        b.B = N(cc.nodes[1]);
        b.E = N(cc.nodes[2]);
        // Component-explicit IS/BF win; otherwise the technology defaults
        // (a bundled model card) apply, then the historical engine defaults.
        b.pnp = (cc.kind == Kind::PNP);
        b.is = cc.param_text.count("IS") > 0
                   ? cc.param_estimate("IS")
                   : (b.pnp ? bjt->is_p : bjt->is_n);
        b.beta = cc.param_text.count("BF") > 0
                     ? std::fabs(cc.param_estimate("BF"))
                     : std::fabs(b.pnp ? bjt->bf_p : bjt->bf_n);
        if (cc.param_enabled("ro")) {
            const double ro = cc.param_estimate("ro");
            if (ro > 0.0) b.go = 1.0 / ro;
        }
        bjts.push_back(b);
    }
    // The Newton step cap applies only when devices can creep across their
    // region boundaries (or ride an exponential); a purely linear circuit
    // takes the exact step.
    const bool has_mos = !mos_wl.empty() || !bjts.empty();

    // Initial guess: all node voltages 0 (the standard SPICE start). A device
    // then starts off, but the gmin stepping below conditions every node, and
    // the Newton follows the physical branch up rather than a spurious one.
    std::vector<double> x(nvars, 0.0);
    const int kMaxIter = 300;
    // Node-voltage convergence. The absolute term is deliberately larger than
    // SPICE's VNTOL: a device biased right at the triode/saturation boundary
    // (Vds ~ 0, e.g. a mirror with equal input/output currents) leaves a node
    // there, and the device-voltage limiting then jitters by a few microvolts.
    // This solve only picks each device's region, so microvolts do not matter.
    const double kVTol = 1e-5;
    const double kResTol = 1e-9; // KCL/KVL residual convergence
    // Relative tolerances, SPICE style: an absolute 1e-9 on both volts and
    // amps is unreachable for a mA-scale bias (the device-voltage limiting
    // never settles the last few ppm), so a perfectly good operating point
    // would be reported as "did not converge". A term is converged when it is
    // within `kRelTol` of its own magnitude. (SPICE's RELTOL default is 1e-3;
    // 1e-4 is tighter and still far more than the region check needs.)
    const double kRelTol = 1e-4;
    double f_scale = 0.0; // first-iteration KCL residual: the current scale

    // --- SPICE device-voltage limiting (fetlim) ----------------------------
    // Limits how far vgs/vds may move between Newton iterations. This is what
    // makes a multi-device bias converge instead of oscillating across the
    // threshold; it is the core of a SPICE DC solve.
    auto fetlim = [](double vnew, double vold, double vto) {
        const double vtsthi = std::fabs(2.0 * (vold - vto)) + 2.0;
        const double vtstlo = vtsthi / 2.0 + 2.0;
        const double vtox = vto + 3.5;
        const double delv = vnew - vold;
        if (vold >= vto) {
            if (vold >= vtox) {
                if (delv <= 0.0) {
                    if (vnew >= vtox) {
                        if (-delv > vtstlo) vnew = vold - vtstlo;
                    } else {
                        vnew = std::max(vnew, vto + 2.0);
                    }
                } else if (delv >= vtsthi) {
                    vnew = vold + vtsthi;
                }
            } else {
                if (delv <= 0.0) vnew = std::max(vnew, vto - 0.5);
                else vnew = std::min(vnew, vto + 4.0);
            }
        } else {
            if (delv <= 0.0) {
                if (-delv > vtsthi) vnew = vold - vtsthi;
            } else {
                const double vtemp = vto + 0.5;
                if (vnew <= vtemp) {
                    if (delv > vtstlo) vnew = vold + vtstlo;
                } else {
                    vnew = vtemp;
                }
            }
        }
        return vnew;
    };
    auto fetlim_vds = [](double vnew, double vold) {
        const double vtsthi = std::fabs(2.0 * vold) + 2.0;
        const double vtstlo = vtsthi / 2.0 + 2.0;
        const double delv = vnew - vold;
        if (vold >= 0.0) {
            if (delv <= 0.0) {
                if (vold >= 3.5) {
                    if (-delv > vtstlo) vnew = vold - vtstlo;
                } else {
                    vnew = std::max(vnew, -0.5);
                }
            } else if (delv >= vtsthi) {
                vnew = vold + vtsthi;
            }
        } else {
            if (delv <= 0.0) {
                if (-delv > vtsthi) vnew = vold - vtsthi;
            } else if (vnew <= -0.5) {
                if (delv > vtstlo) vnew = vold + vtstlo;
            } else {
                vnew = -0.5;
            }
        }
        return vnew;
    };
    const int n_mos = int(mos_model.size());
    std::vector<double> lim_vgs(n_mos, 0.0), lim_vds(n_mos, 0.0);
    std::vector<double> lim_vbe(bjts.size(), 0.0);

    // `src_scale` scales every independent source for source stepping.
    double src_scale = 1.0;

    // Newton for one gmin. The device voltages are limited each iteration
    // (fetlim) so the iteration creeps up to the bias instead of jumping across
    // the threshold and oscillating.
    auto newton = [&](double gg_min, std::vector<double> xx,
                      std::vector<double>& xout) -> bool {
        for (int iter = 0; iter < kMaxIter; ++iter) {
            std::vector<std::vector<double>> J(nvars,
                                               std::vector<double>(nvars, 0.0));
            std::vector<double> F(nvars, 0.0);
            auto stamp_conductance = [&](int a, int b, double gg) {
                if (a >= 0) J[a][a] += gg;
                if (b >= 0) J[b][b] += gg;
                if (a >= 0 && b >= 0) { J[a][b] -= gg; J[b][a] -= gg; }
            };
            // gmin: a conductance from every node to ground, keeping a node
            // reached only through the drain of an off device well posed.
            for (size_t i = 0; i < nodes.size(); ++i) {
                J[i][i] += gg_min;
                F[i] += xx[i] * gg_min;
            }
            for (const auto& cc : c.comps) {
                if (cc.kind != Kind::R) continue;
                double r = cc.estimate();
                if (r <= 0.0) continue;
                int a = N(cc.nodes[0]), b = N(cc.nodes[1]);
                double gg = 1.0 / r;
                stamp_conductance(a, b, gg);
                if (a >= 0) F[a] += (xx[a] - (b >= 0 ? xx[b] : 0.0)) * gg;
                if (b >= 0) F[b] += (xx[b] - (a >= 0 ? xx[a] : 0.0)) * gg;
            }
            for (const auto& sq : isrcs) {
                double v = sq.value * src_scale;
                if (sq.a >= 0) F[sq.a] += v;
                if (sq.b >= 0) F[sq.b] -= v;
            }
            for (int k = 0; k < nb; ++k) {
                const Branch& br = branches[k];
                int row = int(nodes.size()) + k;
                if (br.a >= 0) { J[br.a][row] += 1; J[row][br.a] += 1; }
                if (br.b >= 0) { J[br.b][row] -= 1; J[row][br.b] -= 1; }
                if (br.a >= 0) F[br.a] += xx[row];
                if (br.b >= 0) F[br.b] -= xx[row];
                double vl = (br.a >= 0 ? xx[br.a] : 0.0) -
                            (br.b >= 0 ? xx[br.b] : 0.0);
                if (br.dep_type == 0) {
                    F[row] += vl - br.value * src_scale;
                } else if (br.dep_type == 1) {
                    // v(a) - v(b) = gain * (v(cp) - v(cn))
                    if (br.a >= 0) J[row][br.a] += 1;
                    if (br.b >= 0) J[row][br.b] -= 1;
                    if (br.cp >= 0) J[row][br.cp] -= br.gain;
                    if (br.cn >= 0) J[row][br.cn] += br.gain;
                    double vc = (br.cp >= 0 ? xx[br.cp] : 0.0) -
                                (br.cn >= 0 ? xx[br.cn] : 0.0);
                    F[row] += vl - br.gain * vc;
                } else if (br.dep_type == 2) {
                    // v(a) = gain * (v(cp) - v(cn)); the amplifier's output
                    // is referenced to ground (b < 0).
                    if (br.a >= 0) J[row][br.a] += 1;
                    if (br.cp >= 0) J[row][br.cp] -= br.gain;
                    if (br.cn >= 0) J[row][br.cn] += br.gain;
                    double vc = (br.cp >= 0 ? xx[br.cp] : 0.0) -
                                (br.cn >= 0 ? xx[br.cn] : 0.0);
                    F[row] += vl - br.gain * vc;
                } else {
                    // CCVS: v(a) - v(b) = gain * i(sense branch)
                    if (br.a >= 0) J[row][br.a] += 1;
                    if (br.b >= 0) J[row][br.b] -= 1;
                    if (br.sense_row >= 0) {
                        int srow = int(nodes.size()) + br.sense_row;
                        J[row][srow] -= br.gain;
                        F[row] += vl - br.gain * xx[srow];
                    } else {
                        F[row] += vl;
                    }
                }
            }
            // Controlled current sources: i = g*(v(cp)-v(cn)) (G) or
            // gain*i(sense) (CCCS) flows op -> on.
            for (const auto& v : vccs_src) {
                double cur = v.g * ((v.cp >= 0 ? xx[v.cp] : 0.0) -
                                    (v.cn >= 0 ? xx[v.cn] : 0.0));
                if (v.op >= 0) {
                    if (v.cp >= 0) J[v.op][v.cp] += v.g;
                    if (v.cn >= 0) J[v.op][v.cn] -= v.g;
                    F[v.op] += cur;
                }
                if (v.on >= 0) {
                    if (v.cp >= 0) J[v.on][v.cp] -= v.g;
                    if (v.cn >= 0) J[v.on][v.cn] += v.g;
                    F[v.on] -= cur;
                }
            }
            for (const auto& s : cccs_out) {
                int srow = int(nodes.size()) + s.ctrl_row;
                double cur = s.gain * xx[srow];
                if (s.op >= 0) {
                    J[s.op][srow] += s.gain;
                    F[s.op] += cur;
                }
                if (s.on >= 0) {
                    J[s.on][srow] -= s.gain;
                    F[s.on] -= cur;
                }
            }
            int mi = 0;
            for (const auto& cc : c.comps) {
                if (cc.kind != Kind::NMOS && cc.kind != Kind::PMOS) continue;
                int D = N(cc.nodes[0]), G = N(cc.nodes[1]), S = N(cc.nodes[2]);
                const MosModel& mm = *mos_model[mi];
                const double sgn = mm.pmos ? -1.0 : 1.0;
                double vgs = (G >= 0 ? xx[G] : 0.0) - (S >= 0 ? xx[S] : 0.0);
                double vds = (D >= 0 ? xx[D] : 0.0) - (S >= 0 ? xx[S] : 0.0);
                // Limit in magnitude (a PMOS is evaluated as |vgs|, |vds|).
                double lvgs_m =
                    fetlim(sgn * vgs, lim_vgs[mi], std::fabs(mm.vto));
                double lvds_m = fetlim_vds(sgn * vds, lim_vds[mi]);
                lim_vgs[mi] = lvgs_m;
                lim_vds[mi] = lvds_m;
                MosEval e = eval_mos(mm, mos_wl[mi].first, mos_wl[mi].second,
                                     sgn * lvgs_m, sgn * lvds_m);
                ++mi;
                // Id leaves D and enters S: Id = gm*(vG-vS) + gds*(vD-vS).
                // The transconductance is a VCCS (D<-G), NOT a conductance
                // between G and S (the gate draws no current).
                auto stamp_vccs = [&](int op, int on, int cp, int cn, double gg) {
                    if (op >= 0) {
                        if (cp >= 0) J[op][cp] += gg;
                        if (cn >= 0) J[op][cn] -= gg;
                    }
                    if (on >= 0) {
                        if (cp >= 0) J[on][cp] -= gg;
                        if (cn >= 0) J[on][cn] += gg;
                    }
                };
                auto stamp_pair = [&](int p, int q, double gg) {
                    if (p >= 0) J[p][p] += gg;
                    if (q >= 0) J[q][q] += gg;
                    if (p >= 0 && q >= 0) { J[p][q] -= gg; J[q][p] -= gg; }
                };
                stamp_vccs(D, S, G, S, e.gm);
                stamp_pair(D, S, e.gds);
                if (D >= 0) F[D] += e.id;
                if (S >= 0) F[S] -= e.id;
            }
            // BJTs: Ic = Is*exp(Vbe/VT) as a VCCS C<-E (or E<-C for a PNP),
            // the base current Ib = Ic/BF as the base-emitter conductance
            // gpi = gm/BF, and ro as a C-E conductance. Vbe is fetlim'd like
            // a MOSFET's vgs: the exponential is the stiffest relation in the
            // matrix, and an unconverged iterate must not fling it volts.
            {
                auto stamp_vccs_b = [&](int op, int on, int cp, int cn,
                                        double gg) {
                    if (op >= 0) {
                        if (cp >= 0) J[op][cp] += gg;
                        if (cn >= 0) J[op][cn] -= gg;
                    }
                    if (on >= 0) {
                        if (cp >= 0) J[on][cp] -= gg;
                        if (cn >= 0) J[on][cn] += gg;
                    }
                };
                auto stamp_pair_b = [&](int p, int q, double gg) {
                    if (p >= 0) J[p][p] += gg;
                    if (q >= 0) J[q][q] += gg;
                    if (p >= 0 && q >= 0) {
                        J[p][q] -= gg;
                        J[q][p] -= gg;
                    }
                };
                int bi = 0;
                for (const auto& b : bjts) {
                    const double vbx = b.B >= 0 ? xx[b.B] : 0.0;
                    const double vex = b.E >= 0 ? xx[b.E] : 0.0;
                    const double vcx = b.C >= 0 ? xx[b.C] : 0.0;
                    const double vbe = b.pnp ? vex - vbx : vbx - vex;
                    const double vce = b.pnp ? vex - vcx : vcx - vex;
                    lim_vbe[bi] = fetlim(vbe, lim_vbe[bi], 0.55);
                    BjtEval e = eval_bjt(lim_vbe[bi], vce, b.is, b.beta, b.go);
                    ++bi;
                    if (!b.pnp) {
                        stamp_vccs_b(b.C, b.E, b.B, b.E, e.gm);
                        if (b.C >= 0) F[b.C] += e.ic;
                        if (b.E >= 0) F[b.E] -= e.ic;
                    } else {
                        stamp_vccs_b(b.E, b.C, b.E, b.B, e.gm);
                        if (b.E >= 0) F[b.E] += e.ic;
                        if (b.C >= 0) F[b.C] -= e.ic;
                    }
                    // Base current Ib = Ic/BF enters the base for an NPN and
                    // leaves it for a PNP (full value in the residual, the
                    // gm/BF slope in the Jacobian -- a plain conductance
                    // gpi*vbe would be ~VT-scaled too large).
                    const double ib = e.ic / std::max(b.beta, 1.0);
                    const double sb = b.pnp ? -1.0 : 1.0;
                    if (b.B >= 0) F[b.B] += sb * ib;
                    if (b.E >= 0) F[b.E] -= sb * ib;
                    stamp_vccs_b(b.B, b.E, b.B, b.E, e.gpi);
                    if (b.go > 0.0) stamp_pair_b(b.C, b.E, b.go);
                }
            }

            double fmax = 0.0;
            for (double f : F) fmax = std::max(fmax, std::fabs(f));
            if (iter == 0) f_scale = fmax;
            std::vector<double> rhs(nvars, 0.0);
            for (int i = 0; i < nvars; ++i) rhs[i] = -F[i];
            std::vector<double> dx;
            if (nvars == 0) { xout = xx; return true; }
            if (!solve_linear(J, rhs, dx)) return false;
            // Cap the node-voltage step so a near-singular iterate cannot throw
            // a node 1e14 volts away; fetlim keeps the device model sane.
            // Only nonlinear (MOS) circuits need this: on a linear system the
            // Newton direction is exact, and a damped step then never converges
            // -- a 1e6-gain dependent source puts its output a million volts
            // from the start and the cap moves a fraction of it per iteration.
            double vstep = 0.0;
            for (size_t i = 0; i < nodes.size(); ++i)
                vstep = std::max(vstep, std::fabs(dx[i]));
            const double kStepLim = 1.0;
            if (vstep > kStepLim && has_mos) {
                double sc = kStepLim / vstep;
                for (int i = 0; i < nvars; ++i) dx[i] *= sc;
            }
            double vmax = 0.0;
            for (int i = 0; i < nvars; ++i) xx[i] += dx[i];
            for (size_t i = 0; i < nodes.size(); ++i)
                vmax = std::max(vmax, std::fabs(dx[i]));
            // A node is settled when its step is small in absolute terms or
            // small relative to the voltage already on it.
            bool vok = true;
            for (size_t i = 0; i < nodes.size(); ++i)
                if (std::fabs(dx[i]) > kVTol + kRelTol * std::fabs(xx[i]))
                    vok = false;
            if (vok && fmax < kResTol + kRelTol * f_scale) {
                xout = xx;
                return true;
            }
        }
        return false;
    };

    // gmin stepping: solve with an artificial node-to-ground leak, then shrink
    // it by decades, each time resuming from the previous solution. If that
    // fails, fall back to source stepping (ramp every source from 0).
    std::vector<double> best = x;
    bool converged = false;
    std::fill(lim_vgs.begin(), lim_vgs.end(), 0.0);
    std::fill(lim_vds.begin(), lim_vds.end(), 0.0);
    for (int dec = 3; dec <= 12; ++dec) {
        // Exact decades (0.1 multiplication drifts, which made a "is the last
        // gmin small enough" test fail on a rounding error).
        const double gg = std::pow(10.0, -dec);
        std::vector<double> xo;
        if (newton(gg, x, xo)) {
            x = xo;
            best = xo;
            converged = true;
        } else {
            converged = false;
            break;
        }
    }
    if (!converged) {
        std::vector<double> xs(nvars, 0.0);
        bool any = false;
        for (int step = 0; step <= 10; ++step) {
            src_scale = step / 10.0;
            std::vector<double> cur = xs;
            bool step_ok = false;
            for (int dec = 3; dec <= 12; ++dec) {
                const double gg = std::pow(10.0, -dec);
                std::vector<double> xo;
                if (newton(gg, cur, xo)) {
                    cur = xo;
                    step_ok = true;
                } else {
                    step_ok = false;
                    break;
                }
            }
            if (!step_ok) { any = false; break; }
            xs = cur;
            any = true;
        }
        if (any) {
            x = xs;
            best = xs;
            converged = true;
        }
    }
    if (!converged) {
        out.error = "DC (numeric): Newton iteration did not converge -- a "
                    "device biased right at the triode/saturation boundary "
                    "leaves a node that the iteration cannot settle";
        return out;
    }
    x = best;

    for (size_t i = 0; i < nodes.size(); ++i) out.node_v[nodes[i]] = x[i];
    for (int k = 0; k < nb; ++k) {
        if (!branches[k].ref.empty())
            out.branch_i[branches[k].ref] = x[nodes.size() + k];
    }
    // Operating points.
    int mi = 0;
    for (const auto& cc : c.comps) {
        if (cc.kind != Kind::NMOS && cc.kind != Kind::PMOS) continue;
        int D = N(cc.nodes[0]), G = N(cc.nodes[1]), S = N(cc.nodes[2]);
        double vgs = (G >= 0 ? x[G] : 0.0) - (S >= 0 ? x[S] : 0.0);
        double vds = (D >= 0 ? x[D] : 0.0) - (S >= 0 ? x[S] : 0.0);
        MosEval e = eval_mos(*mos_model[mi], mos_wl[mi].first,
                             mos_wl[mi].second, vgs, vds);
        MosOpPoint op;
        op.ref = cc.ref;
        op.vgs = vgs;
        op.vds = vds;
        op.vov = e.vov;
        op.id = e.id;
        op.gm = std::fabs(e.gm);
        op.gds = std::fabs(e.gds);
        op.saturated = e.saturated;
        op.region = e.region;
        op.in_triode = e.region == MosRegion::Triode;
        out.mos.push_back(op);
        ++mi;
    }
    for (const auto& b : bjts) {
        const double vbx = b.B >= 0 ? x[b.B] : 0.0;
        const double vex = b.E >= 0 ? x[b.E] : 0.0;
        const double vcx = b.C >= 0 ? x[b.C] : 0.0;
        const double vbe = b.pnp ? vex - vbx : vbx - vex;
        const double vce = b.pnp ? vex - vcx : vcx - vex;
        BjtEval e = eval_bjt(vbe, vce, b.is, b.beta, b.go);
        BjtOpPoint op;
        op.ref = b.ref;
        op.vbe = e.vbe;
        op.vce = e.vce;
        op.ic = e.ic;
        op.ib = e.ic / std::max(b.beta, 1.0);
        op.saturated = e.saturated;
        out.bjt.push_back(op);
    }
    out.ok = true;
    return out;
}

// ---------------------------------------------------------------------------
// Transient: fixed-step backward Euler with the same region-aware MOSFET
// evaluation as the DC solve. A capacitor is a conductance C/h plus a history
// current; an inductor is a branch with series resistance L/h plus a history
// voltage. The source value is read from value_text when it carries a
// waveform, otherwise from the source's DC value.
// ---------------------------------------------------------------------------
namespace {

std::string tr_trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace((unsigned char)s[b])) ++b;
    while (e > b && std::isspace((unsigned char)s[e - 1])) --e;
    return s.substr(b, e - b);
}

std::string tr_lower(std::string s) {
    for (auto& c : s) c = char(std::tolower((unsigned char)c));
    return s;
}

bool tr_prefix(const std::string& s, const std::string& p) {
    return s.size() >= p.size() && tr_lower(s.substr(0, p.size())) ==
                                      tr_lower(p);
}

std::vector<std::string> tr_args(const std::string& text) {
    size_t b = text.find('(');
    size_t e = text.rfind(')');
    std::string body = (b == std::string::npos)
                           ? text
                           : text.substr(b + 1, e == std::string::npos
                                                    ? std::string::npos
                                                    : e - b - 1);
    for (auto& c : body)
        if (c == ',') c = ' ';
    std::vector<std::string> out;
    std::istringstream in(body);
    std::string a;
    while (in >> a) out.push_back(a);
    return out;
}

double tr_num(const std::vector<std::string>& a, size_t i, double fallback) {
    if (i >= a.size()) return fallback;
    double v = fallback;
    return eng::parse_value(a[i], v) ? v : fallback;
}

double tr_source_value(const Component& c, double t, double tstop) {
    const std::string w = tr_trim(c.value_text);
    const std::string lw = tr_lower(w);
    if (w.empty()) {
        double v = 0.0;
        eng::parse_value(c.dc_text, v);
        return v;
    }
    if (tr_prefix(lw, "step")) {
        auto a = tr_args(w);
        const double v0 = tr_num(a, 0, 0.0), v1 = tr_num(a, 1, 1.0);
        const double td = tr_num(a, 2, 0.0);
        return t <= td ? v0 : v1;
    }
    if (tr_prefix(lw, "pulse")) {
        auto a = tr_args(w);
        const double v1 = tr_num(a, 0, 0.0), v2 = tr_num(a, 1, 0.0);
        const double td = tr_num(a, 2, 0.0), tr = tr_num(a, 3, 0.0);
        const double tf = tr_num(a, 4, 0.0), pw = tr_num(a, 5, 0.0);
        double per = tr_num(a, 6, 0.0);
        if (per <= 0.0) per = std::max(tstop, 1e-12);
        if (t < td) return v1;
        double ph = std::fmod(t - td, per);
        if (ph < tr && tr > 0.0) return v1 + (v2 - v1) * ph / tr;
        ph -= tr;
        if (ph < pw) return v2;
        ph -= pw;
        if (ph < tf && tf > 0.0) return v2 + (v1 - v2) * ph / tf;
        return v1;
    }
    if (tr_prefix(lw, "sin")) {
        auto a = tr_args(w);
        const double vo = tr_num(a, 0, 0.0), va = tr_num(a, 1, 0.0);
        const double f = tr_num(a, 2, 0.0), td = tr_num(a, 3, 0.0);
        const double theta = tr_num(a, 4, 0.0);
        if (t < td) return vo;
        const double tau = t - td;
        return vo + va * std::sin(2.0 * M_PI * f * tau) *
                        std::exp(-theta * tau);
    }
    if (tr_prefix(lw, "pwl")) {
        auto a = tr_args(w);
        if (a.size() < 2) return 0.0;
        double t0 = tr_num(a, 0, 0.0), v0 = tr_num(a, 1, 0.0);
        if (t <= t0) return v0;
        for (size_t i = 2; i + 1 < a.size(); i += 2) {
            const double t1 = tr_num(a, i, t0), v1 = tr_num(a, i + 1, v0);
            if (t <= t1) {
                if (t1 <= t0) return v1;
                return v0 + (v1 - v0) * (t - t0) / (t1 - t0);
            }
            t0 = t1;
            v0 = v1;
        }
        return v0;
    }
    if (tr_prefix(lw, "dc")) {
        auto a = tr_args(w);
        return tr_num(a, 0, 0.0);
    }
    if (tr_prefix(lw, "ac")) return 0.0;
    double v = 0.0;
    return eng::parse_value(w, v) ? v : 0.0;
}

} // namespace

SourceStep transient_step_info(const Component& c) {
    SourceStep s;
    const std::string w = tr_trim(c.value_text);
    if (!tr_prefix(w, "step")) return s;
    auto a = tr_args(w);
    s.is_step = true;
    s.before = tr_num(a, 0, 0.0);
    s.after = tr_num(a, 1, 1.0);
    s.delay = tr_num(a, 2, 0.0);
    return s;
}

SourceSine transient_sine_info(const Component& c) {
    SourceSine s;
    const std::string w = tr_trim(c.value_text);
    if (!tr_prefix(w, "sin")) return s;
    auto a = tr_args(w);
    s.is_sine = true;
    s.offset = tr_num(a, 0, 0.0);
    s.amplitude = tr_num(a, 1, 0.0);
    s.freq = tr_num(a, 2, 0.0);
    s.delay = tr_num(a, 3, 0.0);
    s.theta = tr_num(a, 4, 0.0);
    return s;
}

SourceTiming transient_source_timing(const Component& c) {
    SourceTiming t;
    const std::string w = tr_trim(c.value_text);
    const std::string lw = tr_lower(w);
    if (tr_prefix(lw, "sin")) {
        auto a = tr_args(w);
        const double f = tr_num(a, 2, 0.0);
        if (f > 0.0) {
            t.has_period = true;
            t.period = 1.0 / f;
        }
    } else if (tr_prefix(lw, "pulse")) {
        auto a = tr_args(w);
        double per = tr_num(a, 6, 0.0);
        if (per > 0.0) {
            t.has_period = true;
            t.period = per;
        }
    }
    return t;
}

double transient_source_value(const Component& c, double t, double t_stop) {
    return tr_source_value(c, t, t_stop);
}

TransientResult solve_transient_numeric(const Circuit& c,
                                        const MosModel& nmos_model,
                                        const MosModel& pmos_model, double vdd,
                                        const TransientOptions& options) {
    TransientResult out;
    const double h = options.t_step;
    if (!(h > 0.0) || !(options.t_stop > 0.0)) {
        out.error = "transient: tstep and tstop must be positive";
        return out;
    }
    const long steps = long(std::ceil(options.t_stop / h - 1e-12));
    if (steps <= 0 || steps > 200000) {
        out.error = "transient: too many time steps";
        return out;
    }

    std::vector<std::string> nodes;
    std::set<std::string> seen;
    auto add_node = [&](const std::string& raw) {
        std::string nd = (raw == "GND") ? "0" : raw;
        if (nd == "0") return;
        if (seen.insert(nd).second) nodes.push_back(nd);
    };
    for (const auto& cc : c.comps)
        for (const auto& n : cc.nodes) add_node(n);
    std::map<std::string, int> nidx;
    for (size_t i = 0; i < nodes.size(); ++i) nidx[nodes[i]] = int(i);
    auto N = [&](const std::string& raw) -> int {
        std::string nd = (raw == "GND") ? "0" : raw;
        if (nd == "0") return -1;
        auto it = nidx.find(nd);
        return it == nidx.end() ? -1 : it->second;
    };

    struct TBranch {
        std::string ref;
        int a = -1, b = -1;
        bool inductor = false;
        double inductance = 0.0;
        double iprev = 0.0;
        int dep_type = 0;
        int cp = -1, cn = -1, sense_row = -1;
        double gain = 0.0;
    };
    std::vector<TBranch> branches;
    // Controlled current sources (no branch row): CCCS and G.
    struct CtrlIsrc { int op = -1, on = -1; int ctrl_row = -1; double gain = 0.0; };
    std::vector<CtrlIsrc> cccs_out;
    struct Vccs { int op = -1, on = -1, cp = -1, cn = -1; double g = 0.0; };
    std::vector<Vccs> vccs_src;
    bool seen_vdd = false;
    for (const auto& cc : c.comps) {
        if (cc.kind == Kind::V) {
            branches.push_back({cc.ref, N(cc.nodes[0]), N(cc.nodes[1]), false,
                                0.0, 0.0});
        } else if (cc.kind == Kind::VDD) {
            if (seen_vdd) continue;
            seen_vdd = true;
            branches.push_back({cc.ref, N(cc.nodes[0]), -1, false, 0.0, 0.0});
        } else if (cc.kind == Kind::L) {
            branches.push_back({cc.ref, N(cc.nodes[0]), N(cc.nodes[1]), true,
                                cc.estimate(), 0.0});
        } else if (cc.kind == Kind::E || cc.kind == Kind::FDOPAMP) {
            TBranch br{cc.ref, N(cc.nodes[0]), N(cc.nodes[1]), false, 0.0, 0.0};
            br.dep_type = 1;
            br.cp = N(cc.nodes[2]);
            br.cn = N(cc.nodes[3]);
            br.gain = cc.estimate();
            branches.push_back(br);
        } else if (cc.kind == Kind::OPAMP || cc.kind == Kind::AMP) {
            TBranch br{cc.ref,
                       N(cc.kind == Kind::OPAMP ? cc.nodes[2] : cc.nodes[1]),
                       -1, false, 0.0, 0.0};
            br.dep_type = 2;
            br.cp = N(cc.nodes[0]);
            br.cn = cc.kind == Kind::OPAMP ? N(cc.nodes[1]) : -1;
            br.gain = cc.estimate();
            branches.push_back(br);
        } else if (cc.kind == Kind::CCVS || cc.kind == Kind::CCCS) {
            TBranch sens{cc.ref + "__sense", N(cc.nodes[0]), N(cc.nodes[1]),
                         false, 0.0, 0.0};
            branches.push_back(sens);
            if (cc.kind == Kind::CCVS) {
                TBranch br{cc.ref, N(cc.nodes[2]), N(cc.nodes[3]), false, 0.0,
                           0.0};
                br.dep_type = 3;
                br.gain = cc.estimate();
                br.sense_row = int(branches.size() - 1);
                branches.push_back(br);
            } else {
                cccs_out.push_back({N(cc.nodes[2]), N(cc.nodes[3]),
                                    int(branches.size() - 1), cc.estimate()});
            }
        } else if (cc.kind == Kind::G) {
            vccs_src.push_back({N(cc.nodes[0]), N(cc.nodes[1]), N(cc.nodes[2]),
                                N(cc.nodes[3]), cc.estimate()});
        }
    }
    const int nb = int(branches.size());
    const int nvars = int(nodes.size()) + nb;

    struct TCap {
        int a = -1, b = -1;
        double capacitance = 0.0;
        double vprev = 0.0;
    };
    std::vector<TCap> caps;
    for (const auto& cc : c.comps) {
        if (cc.kind == Kind::C) {
            const double cv = cc.estimate();
            if (cv > 0.0) caps.push_back({N(cc.nodes[0]), N(cc.nodes[1]), cv, 0.0});
        } else if (cc.kind == Kind::NMOS || cc.kind == Kind::PMOS) {
            const int D = N(cc.nodes[0]), G = N(cc.nodes[1]), S = N(cc.nodes[2]);
            auto add_cap = [&](const std::string& name, int x, int y) {
                if (!cc.param_enabled(name)) return;
                const double cv = cc.param_estimate(name);
                if (cv > 0.0) caps.push_back({x, y, cv, 0.0});
            };
            add_cap("Cgs", G, S);
            add_cap("Cgd", G, D);
            add_cap("Cds", D, S);
        }
    }

    // The DC operating point at t=0 gives the initial capacitor voltages and
    // inductor currents. Source waveforms are sampled at t=0 for that solve.
    Circuit c0 = c;
    for (auto& cc : c0.comps) {
        if (cc.kind == Kind::V || cc.kind == Kind::I)
            cc.dc_text = eng::format_eng(tr_source_value(cc, 0.0,
                                                         options.t_stop), 12);
    }
    NumericDcResult dc = solve_dc_numeric(c0, nmos_model, pmos_model, vdd);
    if (!dc.ok) {
        out.error = "transient initial DC: " + dc.error;
        return out;
    }
    // The per-step Newton cap applies only when devices can creep across
    // their region boundaries; a linear circuit takes the exact step.
    const bool has_mos = !dc.mos.empty() || !dc.bjt.empty();

    std::vector<double> x(nvars, 0.0);
    for (size_t i = 0; i < nodes.size(); ++i) {
        auto it = dc.node_v.find(nodes[i]);
        if (it != dc.node_v.end()) x[i] = it->second;
    }
    for (int k = 0; k < nb; ++k) {
        auto it = dc.branch_i.find(branches[k].ref);
        if (it != dc.branch_i.end()) {
            x[nodes.size() + k] = it->second;
            branches[k].iprev = it->second;
        }
    }
    auto node_v = [&](int ni, const std::vector<double>& xx) {
        return ni >= 0 ? xx[ni] : 0.0;
    };
    for (auto& cap : caps)
        cap.vprev = node_v(cap.a, x) - node_v(cap.b, x);

    // Region: selected from the instantaneous bias each Newton iteration,
    // exactly as the DC solve selects it. (An earlier revision locked each
    // device's region to its t=0 operating point; that left a switching
    // stage stuck in its pre-step region forever -- a step that turns a
    // device on could never reach the on state.) fetlim limits the
    // device-voltage creep per iteration, which is what keeps the region
    // choice from oscillating.
    auto make_point = [&](double t, const std::vector<double>& xx) {
        TransientPoint p;
        p.t = t;
        for (size_t i = 0; i < nodes.size(); ++i) p.node_v[nodes[i]] = xx[i];
        for (int k = 0; k < nb; ++k)
            p.branch_i[branches[k].ref] = xx[nodes.size() + k];
        for (const auto& cc : c.comps) {
            if (cc.kind != Kind::NMOS && cc.kind != Kind::PMOS) continue;
            const MosModel& mm = (cc.kind == Kind::NMOS) ? nmos_model
                                                         : pmos_model;
            const int D = N(cc.nodes[0]), G = N(cc.nodes[1]),
                      S = N(cc.nodes[2]);
            const double vgs = node_v(G, xx) - node_v(S, xx);
            const double vds = node_v(D, xx) - node_v(S, xx);
            MosEval e = eval_mos(mm, cc.param_estimate("W"),
                                 cc.param_estimate("L"), vgs, vds);
            p.mos_region[cc.ref] = e.region;
        }
        return p;
    };
    if (options.t_start <= 0.0) out.points.push_back(make_point(0.0, x));

    const double kVTol = 1e-6;
    const double kRelTol = 1e-4;
    const double kResTol = 1e-9;

    for (long step = 1; step <= steps; ++step) {
        const double t = std::min(options.t_stop, double(step) * h);
        std::vector<double> xx = x;
        bool converged = false;
        double fscale = 0.0;
        for (int iter = 0; iter < 80; ++iter) {
            std::vector<std::vector<double>> J(nvars,
                                               std::vector<double>(nvars, 0.0));
            std::vector<double> F(nvars, 0.0);
            auto stamp_pair = [&](int a, int b, double gg) {
                if (a >= 0) J[a][a] += gg;
                if (b >= 0) J[b][b] += gg;
                if (a >= 0 && b >= 0) { J[a][b] -= gg; J[b][a] -= gg; }
            };
            auto add_pair_current = [&](int a, int b, double cur) {
                if (a >= 0) F[a] += cur;
                if (b >= 0) F[b] -= cur;
            };
            // A tiny node-to-ground leak, as in the DC solve: it keeps a node
            // reached only through the off drain of a MOSFET well posed.
            for (size_t i = 0; i < nodes.size(); ++i) {
                J[i][i] += 1e-12;
                F[i] += xx[i] * 1e-12;
            }
            for (const auto& cc : c.comps) {
                if (cc.kind != Kind::R) continue;
                const double r = cc.estimate();
                if (!(r > 0.0)) continue;
                const int a = N(cc.nodes[0]), b = N(cc.nodes[1]);
                const double gg = 1.0 / r;
                stamp_pair(a, b, gg);
                add_pair_current(a, b, (node_v(a, xx) - node_v(b, xx)) * gg);
            }
            for (const auto& cap : caps) {
                const double gg = cap.capacitance / h;
                stamp_pair(cap.a, cap.b, gg);
                add_pair_current(cap.a, cap.b,
                                 (node_v(cap.a, xx) - node_v(cap.b, xx)) * gg -
                                     gg * cap.vprev);
            }
            for (const auto& cc : c.comps) {
                if (cc.kind != Kind::I) continue;
                const double val = tr_source_value(cc, t, options.t_stop);
                const int a = N(cc.nodes[0]), b = N(cc.nodes[1]);
                if (a >= 0) F[a] += val;
                if (b >= 0) F[b] -= val;
            }
            // Controlled current sources (G: voltage-controlled; CCCS:
            // sense-branch-current-controlled), i flows op -> on.
            for (const auto& v : vccs_src) {
                const double cur = v.g * (node_v(v.cp, xx) - node_v(v.cn, xx));
                if (v.op >= 0) {
                    if (v.cp >= 0) J[v.op][v.cp] += v.g;
                    if (v.cn >= 0) J[v.op][v.cn] -= v.g;
                    F[v.op] += cur;
                }
                if (v.on >= 0) {
                    if (v.cp >= 0) J[v.on][v.cp] -= v.g;
                    if (v.cn >= 0) J[v.on][v.cn] += v.g;
                    F[v.on] -= cur;
                }
            }
            for (const auto& s : cccs_out) {
                const int srow = int(nodes.size()) + s.ctrl_row;
                const double cur = s.gain * xx[srow];
                if (s.op >= 0) {
                    J[s.op][srow] += s.gain;
                    F[s.op] += cur;
                }
                if (s.on >= 0) {
                    J[s.on][srow] -= s.gain;
                    F[s.on] -= cur;
                }
            }
            for (int k = 0; k < nb; ++k) {
                const TBranch& br = branches[k];
                const int row = int(nodes.size()) + k;
                if (br.a >= 0) { J[br.a][row] += 1.0; F[br.a] += xx[row]; }
                if (br.b >= 0) { J[br.b][row] -= 1.0; F[br.b] -= xx[row]; }
                const double vl = node_v(br.a, xx) - node_v(br.b, xx);
                if (!br.inductor && br.dep_type == 0) {
                    const Component* src = c.find(br.ref);
                    const double val =
                        (src && src->kind == Kind::VDD)
                            ? vdd
                            : (src ? tr_source_value(*src, t, options.t_stop)
                                   : 0.0);
                    if (br.a >= 0) J[row][br.a] += 1.0;
                    if (br.b >= 0) J[row][br.b] -= 1.0;
                    F[row] += vl - val;
                } else if (!br.inductor && br.dep_type == 1) {
                    // v(a) - v(b) = gain * (v(cp) - v(cn))
                    if (br.a >= 0) J[row][br.a] += 1.0;
                    if (br.b >= 0) J[row][br.b] -= 1.0;
                    if (br.cp >= 0) J[row][br.cp] -= br.gain;
                    if (br.cn >= 0) J[row][br.cn] += br.gain;
                    const double vc = node_v(br.cp, xx) - node_v(br.cn, xx);
                    F[row] += vl - br.gain * vc;
                } else if (!br.inductor && br.dep_type == 2) {
                    // v(a) = gain * (v(cp) - v(cn)), output to ground.
                    if (br.a >= 0) J[row][br.a] += 1.0;
                    if (br.cp >= 0) J[row][br.cp] -= br.gain;
                    if (br.cn >= 0) J[row][br.cn] += br.gain;
                    const double vc = node_v(br.cp, xx) - node_v(br.cn, xx);
                    F[row] += vl - br.gain * vc;
                } else if (!br.inductor) {
                    // CCVS: v(a) - v(b) = gain * i(sense branch)
                    if (br.a >= 0) J[row][br.a] += 1.0;
                    if (br.b >= 0) J[row][br.b] -= 1.0;
                    if (br.sense_row >= 0) {
                        const int srow = int(nodes.size()) + br.sense_row;
                        J[row][srow] -= br.gain;
                        F[row] += vl - br.gain * xx[srow];
                    } else {
                        F[row] += vl;
                    }
                } else {
                    const double req = br.inductance / h;
                    if (br.a >= 0) J[row][br.a] += 1.0;
                    if (br.b >= 0) J[row][br.b] -= 1.0;
                    J[row][row] -= req;
                    F[row] += vl - req * xx[row] + req * br.iprev;
                }
            }
            int mi = 0;
            for (const auto& cc : c.comps) {
                if (cc.kind != Kind::NMOS && cc.kind != Kind::PMOS) continue;
                const MosModel& mm = (cc.kind == Kind::NMOS) ? nmos_model
                                                             : pmos_model;
                const int D = N(cc.nodes[0]), G = N(cc.nodes[1]),
                          S = N(cc.nodes[2]);
                const double vgs = node_v(G, xx) - node_v(S, xx);
                const double vds = node_v(D, xx) - node_v(S, xx);
                MosEval e = eval_mos(mm, cc.param_estimate("W"),
                                     cc.param_estimate("L"), vgs, vds);
                ++mi;
                auto stamp_vccs = [&](int op, int on, int cp, int cn,
                                      double gg) {
                    if (op >= 0) {
                        if (cp >= 0) J[op][cp] += gg;
                        if (cn >= 0) J[op][cn] -= gg;
                    }
                    if (on >= 0) {
                        if (cp >= 0) J[on][cp] -= gg;
                        if (cn >= 0) J[on][cn] += gg;
                    }
                };
                stamp_vccs(D, S, G, S, e.gm);
                stamp_pair(D, S, e.gds);
                if (D >= 0) F[D] += e.id;
                if (S >= 0) F[S] -= e.id;
            }
            double fmax = 0.0;
            for (double f : F) fmax = std::max(fmax, std::fabs(f));
            if (iter == 0) fscale = fmax;
            std::vector<double> rhs(nvars, 0.0);
            for (int i = 0; i < nvars; ++i) rhs[i] = -F[i];
            std::vector<double> dx;
            if (nvars == 0) {
                converged = true;
                break;
            }
            if (!solve_linear(J, rhs, dx)) break;
            // Same cap as the DC solve, and the same reason: only nonlinear
            // circuits need a damped Newton step.
            double vstep = 0.0;
            for (size_t i = 0; i < nodes.size(); ++i)
                vstep = std::max(vstep, std::fabs(dx[i]));
            if (vstep > 1.0 && has_mos) {
                const double s = 1.0 / vstep;
                for (double& d : dx) d *= s;
            }
            for (int i = 0; i < nvars; ++i) xx[i] += dx[i];
            bool vok = true;
            for (size_t i = 0; i < nodes.size(); ++i)
                if (std::fabs(dx[i]) > kVTol + kRelTol * std::fabs(xx[i]))
                    vok = false;
            if (vok && fmax < kResTol + kRelTol * fscale) {
                converged = true;
                break;
            }
        }
        if (!converged) {
            char b[96];
            std::snprintf(b, sizeof(b), "transient: Newton did not converge at t=%.6g s", t);
            out.error = b;
            return out;
        }
        x = xx;
        for (auto& cap : caps)
            cap.vprev = node_v(cap.a, x) - node_v(cap.b, x);
        for (int k = 0; k < nb; ++k)
            if (branches[k].inductor)
                branches[k].iprev = x[nodes.size() + k];
        if (t >= options.t_start) out.points.push_back(make_point(t, x));
    }
    out.ok = true;
    return out;
}

} // namespace syms


