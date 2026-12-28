#include "core/LowEntropy.h"
#include "core/Prune.h"
#include "core/Eng.h"
#include "core/Par.h"
#include "core/Print.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>

namespace syms {

using GiNaC::ex;
using GiNaC::exmap;
using GiNaC::is_a;
using GiNaC::numeric;

namespace {
// LaTeX printer with explicit \cdot between multiplied factors (defined
// below; forward-declared so the root-table builder can use it).
std::string to_latex_cdot(const ex& e);
}

// ---------------------------------------------------------------------------
// numeric evaluation
// ---------------------------------------------------------------------------
std::complex<double> eval_complex(const ex& e, const ParamTable& params,
                                  double omega) {
    exmap m;
    for (const auto& kv : params.est) {
        auto it = params.syms.find(kv.first);
        if (it != params.syms.end()) m[it->second] = ex(kv.second);
    }
    auto sit = params.syms.find("s");
    if (sit != params.syms.end())
        m[sit->second] = ex(GiNaC::I) * omega;

    ex v;
    try {
        v = e.subs(m).evalf();
    } catch (...) {
        // e.g. a pole at DC (1/s) evaluating at s=0 -> division by zero.
        return {std::numeric_limits<double>::quiet_NaN(),
                std::numeric_limits<double>::quiet_NaN()};
    }
    if (!is_a<numeric>(v))
        return {std::numeric_limits<double>::quiet_NaN(),
                std::numeric_limits<double>::quiet_NaN()};
    numeric n = GiNaC::ex_to<numeric>(v);
    return {n.real().to_double(), n.imag().to_double()};
}

double eval_mag_db(const ex& e, const ParamTable& params, double omega) {
    std::complex<double> z = eval_complex(e, params, omega);
    double mag = std::hypot(z.real(), z.imag());
    if (!(mag > 0.0)) return -std::numeric_limits<double>::infinity();
    return 20.0 * std::log10(mag);
}

double eval_phase_deg(const ex& e, const ParamTable& params, double omega) {
    std::complex<double> z = eval_complex(e, params, omega);
    return std::atan2(z.imag(), z.real()) * 180.0 / M_PI;
}

NumericEvaluator::NumericEvaluator(const ex& e, const ParamTable& params) {
    exmap m;
    for (const auto& kv : params.est) {
        auto it = params.syms.find(kv.first);
        if (it != params.syms.end() && kv.first != "s")
            m[it->second] = ex(kv.second);
    }
    expr_ = e.subs(m);
    auto it = params.syms.find("s");
    s_sym_ = it == params.syms.end() ? ex(0) : it->second;
}

std::complex<double> NumericEvaluator::operator()(double omega) const {
    try {
        exmap m;
        m[s_sym_] = ex(GiNaC::I) * omega;
        ex v = expr_.subs(m).evalf();
        if (!is_a<numeric>(v))
            return {std::numeric_limits<double>::quiet_NaN(),
                    std::numeric_limits<double>::quiet_NaN()};
        numeric n = GiNaC::ex_to<numeric>(v);
        return {n.real().to_double(), n.imag().to_double()};
    } catch (...) {
        return {std::numeric_limits<double>::quiet_NaN(),
                std::numeric_limits<double>::quiet_NaN()};
    }
}

namespace {
ex factor_common_impl(const ex& e);

// Exact polynomial divisibility of `num` (a polynomial in `s`) by `fac`.
// GiNaC's rem() fails when a coefficient is a held function (par(R1,ro)), so
// instead reduce the ratio with normal() and ask whether any power of `s`
// remains in the denominator. normal() cancels the gcd, so fac divides num
// exactly when the reduced denominator is free of `s`. (The candidates are
// monic 1 + tau*s, so a constant denominator cannot hide a non-divisor.)
bool poly_remainder_is_zero(const ex& num, const ex& fac, const ex& s) {
    if (fac.is_zero()) return false;
    ex q = (num / fac).normal();
    return !q.denom().has(s);
}
} // namespace

// ---------------------------------------------------------------------------
// polynomial roots (Durand-Kerner)
// ---------------------------------------------------------------------------
std::vector<std::complex<double>> poly_roots(std::vector<double> c) {
    while (!c.empty() && c.back() == 0.0) c.pop_back();
    std::vector<std::complex<double>> roots;
    int n = int(c.size()) - 1;
    if (n <= 0) return roots;

    // Quadratic: closed form (by far the most common case here).
    if (n == 2) {
        double a = c[2], b = c[1], cc = c[0];
        double disc = b * b - 4.0 * a * cc;
        if (disc >= 0.0) {
            double r = std::sqrt(disc);
            // numerically stable roots
            double q = -0.5 * (b + (b >= 0 ? r : -r));
            roots.push_back(std::complex<double>(q / a, 0.0));
            if (q != 0.0) roots.push_back(std::complex<double>(cc / q, 0.0));
            else roots.push_back(std::complex<double>(-b / a - q / a, 0.0));
        } else {
            std::complex<double> sq(0.0, std::sqrt(-disc));
            roots.push_back((-b + sq) / (2.0 * a));
            roots.push_back((-b - sq) / (2.0 * a));
        }
        std::sort(roots.begin(), roots.end(),
                  [](const std::complex<double>& x, const std::complex<double>& y) {
                      return x.real() < y.real();
                  });
        return roots;
    }

    // Higher orders: scale s so the roots are O(1), then Durand-Kerner.
    double scale = 0.0;
    for (int k = 0; k < n; ++k) {
        double r = std::fabs(c[k] / c[n]);
        if (r > 0.0) scale = std::max(scale, std::pow(r, 1.0 / (n - k)));
    }
    if (!(scale > 0.0) || !std::isfinite(scale)) scale = 1.0;
    std::vector<double> cs(n + 1);
    for (int k = 0; k <= n; ++k) cs[k] = c[k] * std::pow(scale, k);
    // Make the scaled polynomial monic. Durand-Kerner's step p(z)/prod(z-z_j)
    // is NOT invariant to a constant scaling of the coefficients (the
    // denominator is built from the roots alone), so a large leading
    // coefficient otherwise drives the first steps to infinity and the roots
    // come back as NaN -- which happens for a cubic whose coefficients span
    // many decades (a wide-bandwidth amplifier's denominator).
    double lc = cs[n];
    if (lc != 0.0)
        for (int k = 0; k <= n; ++k) cs[k] /= lc;

    for (int i = 0; i < n; ++i) {
        double a2 = 2.0 * M_PI * (i + 0.5) / n;
        roots.push_back(std::complex<double>(0.4 * std::cos(a2),
                                             0.9 * std::sin(a2)));
    }
    std::complex<double> lead(1.0, 0.0);
    for (int it = 0; it < 500; ++it) {
        double maxd = 0.0;
        for (int i = 0; i < n; ++i) {
            std::complex<double> z = roots[i];
            std::complex<double> p = lead;
            for (int k = n - 1; k >= 0; --k)
                p = p * z + std::complex<double>(cs[k], 0.0);
            std::complex<double> d(1.0, 0.0);
            for (int j = 0; j < n; ++j)
                if (j != i) d *= (z - roots[j]);
            if (std::abs(d) < 1e-300) d = std::complex<double>(1e-300, 0.0);
            std::complex<double> dz = p / d;
            roots[i] = z - dz;
            maxd = std::max(maxd, std::abs(dz));
        }
        if (maxd < 1e-13) break;
    }
    // Undo the scaling. With cs[k] = c[k]*scale^k the scaled polynomial is
    // P(scale*z), so its root z satisfies scale*z = (original root): recover
    // the original root by multiplying by scale.
    for (auto& r : roots) r *= scale;
    std::sort(roots.begin(), roots.end(),
              [](const std::complex<double>& a, const std::complex<double>& b) {
                  if (std::abs(a.real() - b.real()) > 1e-9)
                      return a.real() < b.real();
                  return a.imag() < b.imag();
              });
    return roots;
}

// ---------------------------------------------------------------------------
// term pruning
// ---------------------------------------------------------------------------
namespace {

struct Entry {
    int k;
    ex term;
    double db;
};

// Rank and drop negligible terms of `poly` (a polynomial in s). Mutates poly.
// Terms are ranked by their peak magnitude over the sweep band when a sweep is
// configured, otherwise at the single frequency f0. The ranking reference can
// be global (whole polynomial) or per s-coefficient.
void prune_poly(ex& poly, const ex& s, const ParamTable& pt,
                const LowEntropyOptions& o, double pz_threshold_db,
                const std::string& what, std::vector<Dropped>& dropped) {
    ex pe = poly.expand();
    int deg = 0;
    if (pe.has(s)) {
        try {
            deg = pe.degree(s);
        } catch (...) {
            return;
        }
        if (deg < 0 || deg > 64) return;
    }

    // Frequency band over which each term's contribution is taken to be its
    // worst case. For a term t*s^k the magnitude at w is |t|*w^k, which is
    // monotone in w for k >= 0, so the peak is at one end of the band.
    double w_lo, w_hi;
    if (o.band_hi_hz > 0 && o.band_hi_hz >= o.band_lo_hz) {
        w_lo = 2.0 * M_PI * std::max(o.band_lo_hz, 1e-9);
        w_hi = 2.0 * M_PI * std::max(o.band_hi_hz, 1e-9);
    } else {
        double f0 = o.f0_hz > 1e-12 ? o.f0_hz : 1e-12;
        w_lo = w_hi = 2.0 * M_PI * f0;
    }
    auto term_db = [&](const ex& t, int k) {
        std::complex<double> z = eval_complex(t, pt, 0.0);
        double mag = std::hypot(z.real(), z.imag());
        if (!(mag > 0.0) || !std::isfinite(mag))
            return std::numeric_limits<double>::quiet_NaN();
        double w = k == 0 ? w_lo : std::max(w_lo, w_hi);
        return 20.0 * std::log10(mag) + k * 20.0 * std::log10(w);
    };

    std::vector<Entry> entries;
    for (int k = 0; k <= deg; ++k) {
        ex c = pe.coeff(s, k);
        if (c.is_zero()) continue;
        std::vector<ex> terms;
        if (is_a<GiNaC::add>(c))
            for (size_t i = 0; i < c.nops(); ++i) terms.push_back(c.op(i));
        else
            terms.push_back(c);
        for (const ex& t : terms)
            entries.push_back({k, t, term_db(t, k)});
    }
    if (entries.empty()) return;

    auto finite_max = [&](const std::vector<Entry>& es) {
        double m = -std::numeric_limits<double>::infinity();
        for (const auto& e : es)
            if (!std::isnan(e.db)) m = std::max(m, e.db);
        return m;
    };

    std::vector<char> keep(entries.size(), 1);
    std::vector<double> refs(entries.size(), 0.0);
    // "At or beyond the threshold" (a 1000x frequency ratio == 60 dB) is
    // dropped, so a pole at 100 MHz is ignored against a 100 kHz pole while a
    // 10 MHz pole (100x, 40 dB) is kept. The +1e-9 tolerates the floating-point
    // error at an exact power-of-ten boundary.
    const double eps = 1e-9;
    if (o.global_ref) {
        double ref = finite_max(entries);
        for (size_t i = 0; i < entries.size(); ++i) {
            refs[i] = ref;
            if (std::isnan(entries[i].db)) continue;
            if (entries[i].db <= ref - pz_threshold_db + eps) keep[i] = 0;
        }
    } else {
        for (size_t i = 0; i < entries.size(); ++i) {
            std::vector<Entry> group;
            for (const auto& e : entries)
                if (e.k == entries[i].k) group.push_back(e);
            double ref = finite_max(group);
            refs[i] = ref;
            if (std::isnan(entries[i].db)) continue;
            if (entries[i].db <= ref - pz_threshold_db + eps) keep[i] = 0;
        }
    }
    bool any = false;
    for (char c : keep) any = any || (c != 0);
    if (!any) for (auto& c : keep) c = 1;

    ex acc = 0;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (!keep[i]) {
            std::string loc = what + ", ";
            loc += entries[i].k == 0 ? "constant"
                   : entries[i].k == 1 ? "s"
                                       : "s^" + std::to_string(entries[i].k);
            double rel = entries[i].db - refs[i];
            dropped.push_back({loc, pretty(entries[i].term),
                               std::isnan(rel) ? 0.0 : rel});
            continue;
        }
        acc += entries[i].term * GiNaC::pow(s, entries[i].k);
    }
    poly = acc;
}

// ---------------------------------------------------------------------------
// time-constant candidates for factor matching (TTC style)
// ---------------------------------------------------------------------------
struct Candidate {
    double value;
    ex expr;
};

std::vector<Candidate> build_tau_candidates(const ParamTable& pt) {
    struct Sym { double v; ex e; };
    std::vector<Sym> rs, cs, ls, gs;
    // Amplifier poles: an op-amp's dominant pole sits at w0 = 2*pi*GBW/A, so
    // its time constant is A/(2*pi*GBW). Collected by symbol-name prefix (the
    // A_* / GBW_* variables MNA registers for the amplifier-like blocks).
    std::vector<Sym> amps, gbws;
    for (const auto& kv : pt.est) {
        auto sit = pt.syms.find(kv.first);
        if (sit == pt.syms.end()) continue;
        if (kv.second <= 0.0 || !std::isfinite(kv.second)) continue;
        const std::string& name = kv.first;
        // A switched-off model parameter is not part of the circuit, so it
        // cannot explain a pole or zero. Keep it out of the candidate set.
        if (pt.off.count(name)) continue;
        if (name.rfind("A_", 0) == 0) amps.push_back({kv.second, sit->second});
        else if (name.rfind("GBW_", 0) == 0)
            gbws.push_back({kv.second, sit->second});
        auto cit = pt.cls.find(kv.first);
        if (cit == pt.cls.end()) continue;
        ex e = sit->second;
        switch (cit->second) {
            case UnitClass::Ohm: rs.push_back({kv.second, e}); break;
            case UnitClass::Siemens: gs.push_back({kv.second, e}); break;
            case UnitClass::Farad: cs.push_back({kv.second, e}); break;
            case UnitClass::Henry: ls.push_back({kv.second, e}); break;
            default: break;
        }
    }
    std::vector<Candidate> out;
    auto add = [&](double v, const ex& e) {
        if (out.size() > 8192) return;
        if (v > 0.0 && std::isfinite(v)) out.push_back({v, e});
    };
    for (const auto& r : rs)
        for (const auto& c : cs) add(r.v * c.v, r.e * c.e);
    for (const auto& l : ls)
        for (const auto& r : rs) add(l.v / r.v, l.e / r.e);
    for (const auto& c : cs)
        for (const auto& g : gs) add(c.v / g.v, c.e / g.e);
    // op-amp dominant pole: GBW_<ref> is registered in rad/s (the estimate is
    // the user's Hz value times 2*pi), so tau = A/GBW. The closed-loop
    // counterpart tau = 1/GBW applies when the loop crosses over at GBW.
    for (const auto& a : amps)
        for (const auto& g : gbws) {
            add(a.v / g.v, a.e / g.e);
            add(1.0 / g.v, 1 / g.e);
        }
    // parallel resistor pairs: (R1||R2)*C  -- the signature of a pole
    for (size_t i = 0; i < rs.size(); ++i)
        for (size_t j = i + 1; j < rs.size(); ++j) {
            double rp = rs[i].v * rs[j].v / (rs[i].v + rs[j].v);
            ex rex = par_ex(rs[i].e, rs[j].e);
            for (const auto& c : cs) add(rp * c.v, rex * c.e);
        }
    // sums of two capacitors sharing one effective resistance -- the signature
    // of a Miller / output pole: R*(Cgd + CL), (Rd||ro)*(Cgd + Cgs), ...
    for (size_t i = 0; i < rs.size(); ++i) {
        for (size_t a = 0; a < cs.size(); ++a)
            for (size_t b = a + 1; b < cs.size(); ++b)
                add(rs[i].v * (cs[a].v + cs[b].v),
                    rs[i].e * (cs[a].e + cs[b].e));
    }
    for (size_t i = 0; i < rs.size(); ++i)
        for (size_t j = i + 1; j < rs.size(); ++j) {
            double rp = rs[i].v * rs[j].v / (rs[i].v + rs[j].v);
            ex rex = par_ex(rs[i].e, rs[j].e);
            for (size_t a = 0; a < cs.size(); ++a)
                for (size_t b = a + 1; b < cs.size(); ++b)
                    add(rp * (cs[a].v + cs[b].v),
                        rex * (cs[a].e + cs[b].e));
        }
    return out;
}

// ---------------------------------------------------------------------------
// approximate (numeric) factoring
// ---------------------------------------------------------------------------
// Exact symbolic factoring of a real MNA denominator is frequently impossible
// (the poles are not products of a single R and a single C). This helper
// estimates every coefficient numerically, roots the resulting real polynomial
// with Durand-Kerner, then rebuilds real first-order factors -- matching each
// root to a physically meaningful time constant when one is numerically close,
// and falling back to the numeric 1/|w| otherwise. Complex-conjugate pairs
// become second-order factors (1 + s/(Q*w) + s^2/w^2). The reconstruction is
// verified numerically before the factors are accepted, so a failure leaves
// the exact polynomial untouched.
//
// Reconstructed coefficients are rounded to six significant figures on the
// way into the display form: the factors are rebuilt from double-precision
// roots, and carrying the full 17-digit binary representation into the
// headline expression ("5.6319999999999984185E-8") is exactly the entropy
// this project exists to remove. The verification above compares the
// *unrounded* polynomial, so this only cleans what the user reads.
static ex numeric_coeff(double v) {
    if (!std::isfinite(v) || v == 0.0) return GiNaC::numeric(v);
    const double mag = std::floor(std::log10(std::fabs(v)));
    const double scale = std::pow(10.0, 5.0 - mag);
    return GiNaC::numeric(std::round(v * scale) / scale);
}

bool approx_factor(ex& poly, ParamTable& pt, const ex& s,
                   const std::vector<Candidate>& cands,
                   std::vector<Factor>& factors, bool& any_numeric) {
    int deg = 0;
    try {
        if (!poly.is_polynomial(s)) return false;
        deg = poly.has(s) ? poly.degree(s) : 0;
    } catch (...) {
        return false;
    }
    if (deg < 2 || deg > 16) return false;

    std::vector<double> coeffs;
    for (int k = 0; k <= deg; ++k) {
        ex v = pt.eval_real(poly.coeff(s, k)).evalf();
        if (!is_a<numeric>(v)) return false;
        double d = GiNaC::ex_to<numeric>(v).to_double();
        if (!std::isfinite(d)) return false;
        coeffs.push_back(d);
    }
    if (coeffs[deg] == 0.0 || coeffs[0] == 0.0) return false;

    std::vector<std::complex<double>> roots = poly_roots(coeffs);
    if (int(roots.size()) != deg) return false;

    // 1. numeric factors (used for the verification)
    struct NumFac { bool complex_pair; double a, b; };
    std::vector<NumFac> nf;
    std::vector<char> used(roots.size(), 0);
    // The factors are normalized to a constant term of 1; the polynomial's own
    // constant term (which may not be 1 when it could not be normalized) is
    // carried out as a leading numeric constant.
    double lead_const = coeffs[0];
    if (!(lead_const > 0.0) || !std::isfinite(lead_const)) return false;
    for (size_t i = 0; i < roots.size(); ++i) {
        if (used[i]) continue;
        double re = roots[i].real(), im = roots[i].imag();
        if (std::fabs(im) > 1e-6 * (1.0 + std::fabs(re))) continue;
        used[i] = 1;
        double tau = -1.0 / re;
        if (!(tau > 0.0) || !std::isfinite(tau)) return false;
        nf.push_back({false, tau, 0.0});
    }
    for (size_t i = 0; i < roots.size(); ++i) {
        if (used[i]) continue;
        if (roots[i].imag() < 0.0) continue;
        used[i] = 1;
        double re = roots[i].real(), im = roots[i].imag();
        double wn = std::hypot(re, im);
        // For poles re ± j*im the normalized quadratic factor is
        // 1 - (2*re/wn^2)*s + s^2/wn^2, i.e. Q = wn/(2*|re|). (wn/(2*im)
        // holds only at Q = 0.707; using the imaginary part made the
        // numeric verification below reject every complex-root polynomial,
        // silently killing the documented second-order factorization.)
        double q = wn / (2.0 * std::fabs(re));
        if (!(wn > 0.0) || !std::isfinite(q)) return false;
        nf.push_back({true, 1.0 / (q * wn), 1.0 / (wn * wn)});
    }

    // 2. verify the numeric reconstruction against the (numeric) polynomial
    {
        std::vector<double> recon(coeffs.size(), 0.0);
        recon[0] = lead_const;
        int rdeg = 0;
        for (const auto& f : nf) {
            std::vector<double> nxt(coeffs.size(), 0.0);
            int nd = rdeg;
            for (int k = 0; k <= rdeg; ++k) {
                nxt[k] += recon[k];                    // * 1
                nxt[k + 1] += recon[k] * f.a;          // * a*s
                if (f.complex_pair) nxt[k + 2] += recon[k] * f.b; // * b*s^2
            }
            nd += f.complex_pair ? 2 : 1;
            recon = nxt;
            rdeg = nd;
        }
        for (int k = 0; k <= deg; ++k) {
            double tol = 1e-6 * std::fabs(coeffs[k]) + 1e-300;
            if (std::fabs(recon[k] - coeffs[k]) > tol) return false;
        }
    }

    // 3. display factors: swap a numeric tau for a matched time constant
    auto close_candidate = [&](double tau) -> const Candidate* {
        if (!(tau > 0.0) || !std::isfinite(tau)) return nullptr;
        const Candidate* best = nullptr;
        double bestd = std::log(1.02); // accept a ~2% numeric match
        for (const auto& c : cands) {
            if (!(c.value > 0.0)) continue;
            double d = std::fabs(std::log(c.value / tau));
            if (d < bestd) { bestd = d; best = &c; }
        }
        return best;
    };
    // the residual constant term (1 when the polynomial was normalized)
    if (std::fabs(lead_const - 1.0) > 1e-12) {
        ex cf = numeric_coeff(lead_const);
        factors.push_back({cf, pretty(cf), false});
    }
    for (const auto& f : nf) {
        ex fe;
        if (!f.complex_pair) {
            double tau = f.a;
            const Candidate* c = close_candidate(tau);
            if (c) {
                fe = ex(1) + s * c->expr;
            } else {
                fe = ex(1) + s * numeric_coeff(tau);
            }
        } else {
            fe = ex(1) + s * numeric_coeff(f.a) +
                 GiNaC::pow(s, 2) * numeric_coeff(f.b);
        }
        factors.push_back({fe, pretty_in_s(fe, s), false});
    }
    poly = ex(1);
    any_numeric = true; // approximate by construction, even when the time
                        // constant matched a named candidate
    return true;
}

// ---------------------------------------------------------------------------
// symbolic factor peeling
// ---------------------------------------------------------------------------
void peel_factors(ex& poly, const std::vector<Candidate>& cands,
                  ParamTable& pt, const ex& s, std::vector<Factor>& factors,
                  bool approx_ok, bool& any_numeric) {
    while (true) {
        int deg;
        try {
            deg = poly.degree(s);
        } catch (...) {
            return;
        }
        if (deg <= 0) return;
        if (deg == 1) {
            factors.push_back({poly, pretty_in_s(poly, s), false});
            poly = ex(1);
            return;
        }
        // numeric roots for candidate ordering
        std::vector<double> coeffs;
        bool all_real = true;
        for (int k = 0; k <= deg; ++k) {
            ex v = pt.eval_real(poly.coeff(s, k));
            if (is_a<numeric>(v))
                coeffs.push_back(GiNaC::ex_to<numeric>(v).to_double());
            else
                all_real = false;
        }
        std::vector<std::complex<double>> roots =
            all_real ? poly_roots(coeffs) : std::vector<std::complex<double>>{};

        struct Ranked { double score; const Candidate* c; };
        std::vector<Ranked> ranked;
        for (const auto& cand : cands) {
            double best = std::numeric_limits<double>::infinity();
            for (const auto& r : roots) {
                if (std::abs(r.imag()) > 1e-6 * (1.0 + std::abs(r.real()))) continue;
                double target = -1.0 / r.real();
                if (target <= 0.0 || cand.value <= 0.0) continue;
                best = std::min(best, std::fabs(std::log(cand.value / target)));
            }
            if (best <= std::log(1.15)) ranked.push_back({best, &cand});
        }
        std::sort(ranked.begin(), ranked.end(),
                  [](const Ranked& a, const Ranked& b) { return a.score < b.score; });

        bool peeled = false;
        size_t tried = 0;
        for (const Ranked& rk : ranked) {
            if (++tried > 8 && rk.score > std::log(1.02)) break;
            ex f = ex(1) + rk.c->expr * s;
            // Exact symbolic division only: the factor must actually divide.
            if (!poly_remainder_is_zero(poly, f, s)) continue;
            ex q = (poly / f).normal();
            if (q.denom().has(s)) continue; // not a polynomial quotient
            factors.push_back({f, pretty_in_s(f, s), false});
            poly = q.expand();
            peeled = true;
            break;
        }
        if (peeled) continue;

        // Dominant-pole (whiteboard) factorization: for a well-separated pair
        // 1 + c1*s + c2*s^2 with c2/c1^2 << 1 the roots are ~ -1/c1 and
        // ~ -c1/c2, so factor symbolically as (1 + c1*s)*(1 + (c2/c1)*s).
        // This keeps the *symbolic* time constants -- the TTC construction
        // makes them R*C products, and this exposes them factored instead of
        // collapsing to numeric roots. A near-double pole (c2/c1^2 ~ 1) is not
        // well separated, so it is left for the numeric path / kept whole.
        if (deg == 2) {
            ex c0 = poly.coeff(s, 0);
            ex c1 = poly.coeff(s, 1);
            ex c2 = poly.coeff(s, 2);
            if (!c0.is_zero() && !c1.is_zero() && !c2.is_zero()) {
                ex p1 = c1 / c0;      // dominant tau
                ex p2 = (c2 / c0) / p1; // fast tau = c2/(c0*p1)
                ex ratio = p2 / p1;   // = c0*c2/c1^2
                ex rn = pt.eval_real(ratio);
                double rel;
                if (is_a<numeric>(rn))
                    rel = std::fabs(GiNaC::ex_to<numeric>(rn).to_double());
                else
                    rel = 1.0; // unknown separation: do not guess
                if (rel < 0.1) {
                    ex f1 = ex(1) + s * p1;
                    ex f2 = ex(1) + s * p2;
                    factors.push_back({f1, pretty_in_s(f1, s), false});
                    factors.push_back({f2, pretty_in_s(f2, s), false});
                    poly = ex(1);
                    continue;
                }
            }
        }

        // No exact factor: attempt approximate (numeric) factoring so a
        // multi-pole denominator still comes out as (1+s*tau1)(1+s*tau2).
        if (approx_ok) {
            int before = int(factors.size());
            if (approx_factor(poly, pt, s, cands, factors, any_numeric))
                continue;
            factors.resize(before);
        }
        // Not factorable: keep the whole polynomial as one factor so the
        // printed denominator is never a fabricated product.
        factors.push_back({poly, pretty_in_s(poly, s), false});
        poly = ex(1);
        return;
    }
}

void roots_from_factors(const std::vector<Factor>& factors, ParamTable& pt,
                        const ex& s, std::vector<Root>& out) {
    for (const auto& f : factors) {
        if (f.origin) {
            Root r;
            r.label = "origin";
            r.factor = f.text;
            r.latex_factor = to_latex_cdot(f.expr);
            r.latex_label = "s";
            r.factor_expr = f.expr;
            r.omega_expr = 0;
            out.push_back(r);
            continue;
        }
        // A factor from approximate factoring may itself be a product of
        // first-order factors. GiNaC's coeff() does not distribute over an
        // unexpanded product, so expand it before reading coefficients --
        // otherwise the coefficients still contain s and the root table
        // reports "none" for a perfectly real pole.
        ex fe = f.expr.expand();
        int deg = 0;
        try { deg = fe.degree(s); } catch (...) { continue; }
        if (deg == 1) {
            ex c1 = fe.coeff(s, 1);
            ex c0 = fe.coeff(s, 0);
            ex tau_ex = (c1 / c0).normal();
            ex tau_n = pt.eval_real(tau_ex);
            Root r;
            r.factor = f.text;
            r.latex_factor = to_latex_cdot(f.expr);
            r.factor_expr = f.expr;
            if (is_a<numeric>(tau_n)) r.tau = GiNaC::ex_to<numeric>(tau_n).to_double();
            if (r.tau != 0.0) {
                r.omega = 1.0 / r.tau;
                r.f_hz = r.omega / (2.0 * M_PI);
            }
            // The pole expression carries the SAME factoring as its label:
            // a single-pole RC constant reads R1*(Cds + C1), never the
            // expanded Cds*R1 + R1*C1 -- showing the time constant is the
            // whole point of printing the pole symbolically at all.
            ex tau_f = factor_common_impl(tau_ex);
            if (!tau_f.is_zero()) r.omega_expr = (ex(1) / tau_f).normal();
            else                  r.omega_expr = (c0 / c1).normal();
            if (is_a<GiNaC::mul>(tau_ex) || is_a<GiNaC::add>(tau_ex) ||
                is_parallel(tau_ex)) {
                // factor common terms so a pole reads as "(Rd||ro)*(Cgd+CL)"
                r.label = pretty(tau_f);
                r.latex_label = to_latex_cdot(tau_f);
            }
            out.push_back(r);
        } else if (deg >= 2) {
            std::vector<double> coeffs;
            bool ok = true;
            for (int k = 0; k <= deg; ++k) {
                ex v = pt.eval_real(fe.coeff(s, k));
                if (!is_a<numeric>(v)) { ok = false; break; }
                coeffs.push_back(GiNaC::ex_to<numeric>(v).to_double());
            }
            if (!ok) continue;
            for (const auto& z : poly_roots(coeffs)) {
                Root r;
                r.factor = f.text;
                r.latex_factor = to_latex_cdot(f.expr);
                r.factor_expr = f.expr;
                if (std::abs(z.imag()) < 1e-6 * (1.0 + std::abs(z.real()))) {
                    r.real = true;
                    r.tau = -1.0 / z.real();
                    r.omega = r.tau != 0.0 ? 1.0 / r.tau : 0.0;
                    r.f_hz = r.omega / (2.0 * M_PI);
                } else {
                    r.real = false;
                    r.omega = std::abs(z);
                    r.f_hz = r.omega / (2.0 * M_PI);
                    // Q = wn/(2*|re|) for poles re ± j*im -- the same
                    // relation the factoring above uses. (Dividing by the
                    // imaginary part is only correct at Q = 0.707.)
                    r.q = std::abs(z) / (2.0 * std::abs(z.real()));
                }
                out.push_back(r);
            }
        }
    }
}

// Numeric roots of a factor polynomial with c0 normalized to 1, or false when
// the coefficients are not all numeric. `taus` receives one time constant per
// root: -1/re for a real root, 1/|root| for a complex pair (its natural
// frequency). The slowest (largest tau) is the dominant one.
static bool factor_root_taus(const ex& poly, ParamTable& pt, const ex& s,
                             std::vector<double>& taus) {
    ex pe = poly.expand();
    int deg = 0;
    try { deg = pe.degree(s); } catch (...) { return false; }
    if (deg < 1) return false;
    std::vector<double> c;
    for (int k = 0; k <= deg; ++k) {
        ex v = pt.eval_real(pe.coeff(s, k));
        if (!is_a<numeric>(v)) return false;
        c.push_back(GiNaC::ex_to<numeric>(v).to_double());
    }
    if (c.empty() || !(std::fabs(c[0]) > 0.0)) return false;
    for (auto& v : c) v /= c[0];
    for (const auto& r : poly_roots(c)) {
        double re = r.real(), im = r.imag();
        double tau;
        if (std::fabs(im) < 1e-6 * (1.0 + std::fabs(re)))
            tau = re != 0.0 ? -1.0 / re : 0.0;
        else
            tau = 1.0 / std::abs(r);
        taus.push_back(tau);
    }
    return true;
}

// The time constant of a factor: for (1 + s*tau) the tau, for a higher-degree
// factor the slowest of its numeric roots' time constants. 0 when unknown.
static double factor_tau(const Factor& f, ParamTable& pt, const ex& s) {
    if (f.origin) return 0.0;
    ex fe = f.expr.expand();
    int deg = 0;
    try { deg = fe.degree(s); } catch (...) { return 0.0; }
    if (deg == 1) {
        ex c1 = fe.coeff(s, 1);
        ex c0 = fe.coeff(s, 0);
        if (c0.is_zero()) return 0.0;
        ex tv = pt.eval_real((c1 / c0).normal());
        if (!is_a<numeric>(tv)) return 0.0;
        double v = GiNaC::ex_to<numeric>(tv).to_double();
        return (v > 0.0 && std::isfinite(v)) ? v : 0.0;
    }
    std::vector<double> taus;
    if (!factor_root_taus(fe, pt, s, taus)) return 0.0;
    double mt = 0.0;
    for (double t : taus)
        if (t > 0.0 && std::isfinite(t)) mt = std::max(mt, t);
    return mt;
}

// The dominant (slowest, lowest-frequency) pole's time constant across the
// denominator factors: the reference the whole response is judged against.
static double dominant_tau(const std::vector<Factor>& den, ParamTable& pt,
                           const ex& s) {
    double mt = 0.0;
    for (const auto& f : den) mt = std::max(mt, factor_tau(f, pt, s));
    return mt;
}

// Unity-gain angular frequency (rad/s) of the assembled response: the smallest
// omega where |H| crosses 0 dB, found by scanning on a log grid and refining by
// bisection. 0 when the response never crosses (e.g. a differentiator or an
// impedance that is always above/below unity). Used as the pole/zero pruning
// reference when the user selects "from UGBW".
static double ugbw_rads_of(const LowEntropy& R, ParamTable& pt, const ex& s) {
    auto mag_db = [&](double w) {
        ex H = R.gain;
        for (const auto& f : R.num_factors) H = H * f.expr;
        for (const auto& f : R.den_factors) H = H / f.expr;
        return eval_mag_db(H, pt, w);
    };
    // Scan 1 rad/s .. 1 Grad/s (10 decades), 40 points per decade.
    double prev_w = 1.0, prev_db = mag_db(prev_w);
    if (!std::isfinite(prev_db)) return 0.0;
    for (int i = 1; i <= 400; ++i) {
        double w = std::pow(10.0, i / 40.0); // 10^(i/40)
        double db = mag_db(w);
        if (!std::isfinite(db)) { prev_w = w; prev_db = db; continue; }
        if ((prev_db > 0.0) != (db > 0.0)) {
            // Bisect between prev_w and w for the 0 dB crossing.
            double lo = prev_w, hi = w, lo_db = prev_db;
            for (int k = 0; k < 60; ++k) {
                double mid = std::sqrt(lo * hi);
                double md = mag_db(mid);
                if (!std::isfinite(md)) break;
                if ((lo_db > 0.0) == (md > 0.0)) { lo = mid; lo_db = md; }
                else hi = mid;
            }
            return std::sqrt(lo * hi);
        }
        prev_w = w;
        prev_db = db;
    }
    return 0.0;
}

// Rebuild a factor from only its *near* roots, dropping the far ones. Used for
// a degree>=2 factor (a quadratic that did not factor symbolically): without
// this the whole quadratic is opaque to the dominant-pole rule, so a fast pole
// sitting beside the dominant one -- or a pair of fast zeros -- would never be
// pruned unless the user separately enabled approximate factoring. Returns true
// and rewrites `f` when at least one root was dropped.
static bool reduce_far_roots(Factor& f, ParamTable& pt, const ex& s,
                             double ref_tau, double lim, double band_tau,
                             const std::vector<Candidate>& cands,
                             const std::string& where,
                             std::vector<Dropped>& dropped) {
    ex fe = f.expr.expand();
    int deg = 0;
    try { deg = fe.degree(s); } catch (...) { return false; }
    if (deg < 2) return false;
    std::vector<double> c;
    for (int k = 0; k <= deg; ++k) {
        ex v = pt.eval_real(fe.coeff(s, k));
        if (!is_a<numeric>(v)) return false;
        c.push_back(GiNaC::ex_to<numeric>(v).to_double());
    }
    if (c.empty() || !(std::fabs(c[0]) > 0.0)) return false;
    for (auto& v : c) v /= c[0];
    std::vector<std::complex<double>> roots = poly_roots(c);

    ex near_factor = ex(1);
    bool changed = false;
    for (const auto& r : roots) {
        double re = r.real(), im = r.imag();
        bool real_root = std::fabs(im) < 1e-6 * (1.0 + std::fabs(re));
        // A complex root comes with its conjugate; handle the pair once.
        if (!real_root && im < 0.0) continue;
        double tau = real_root ? (re != 0.0 ? -1.0 / re : 0.0)
                               : 1.0 / std::abs(r);
        // Use the magnitude: a right-half-plane zero has a negative
        // time constant, but it is just as far above the sweep as a positive
        // one and must not sneak through the band rule.
        const double atau = std::fabs(tau);
        bool by_ratio = ref_tau > 0.0 && atau > 0.0 && std::isfinite(tau) &&
                        atau <= ref_tau / lim * 1.000001;
        // A corner only just above the top of the sweep is still part of the
        // circuit's passband (a band-pass's upper pole, say). Drop by band
        // only when it is two orders of magnitude beyond the sweep, so a pole
        // at 17x the stop frequency survives instead of vanishing and leaving
        // a one-sided transfer function.
        bool by_band =
            band_tau > 0.0 && atau > 0.0 && std::isfinite(tau) &&
            atau < band_tau / 100.0;
        if (by_ratio || by_band) {
            double ref = by_ratio ? ref_tau : band_tau;
            dropped.push_back({where + ", factor", f.text,
                               20.0 * std::log10(tau / ref)});
            changed = true;
            continue;
        }
        if (real_root) {
            // Prefer a named time-constant candidate so a surviving pole reads
            // symbolically -- (ro_M2||ro_M1)*C1 -- not as a bare number.
            const Candidate* best = nullptr;
            double bestd = std::log(1.02);
            for (const auto& c : cands) {
                if (!(c.value > 0.0)) continue;
                double d = std::fabs(std::log(c.value / tau));
                if (d < bestd) { bestd = d; best = &c; }
            }
            near_factor = near_factor *
                          (best ? (ex(1) + s * best->expr)
                                : (ex(1) + s * GiNaC::numeric(tau)));
        } else {
            // (s - r)(s - r*) = s^2 - 2*Re*r s + |r|^2, normalized by |r|^2.
            double wn2 = re * re + im * im;
            near_factor = near_factor *
                          (ex(1) + s * GiNaC::numeric(-2.0 * re / wn2) +
                           GiNaC::pow(s, 2) * GiNaC::numeric(1.0 / wn2));
        }
    }
    if (!changed) return false;
    f.expr = near_factor.normal();
    f.text = pretty_in_s(f.expr, s);
    f.origin = false;
    return true;
}

// Drop poles/zeros that lie more than threshold_db (60 dB) along the frequency
// axis from the *dominant pole* (the slowest denominator time constant). A pole
// or zero a thousand times (60 dB) faster than the dominant pole barely moves
// the passband, so it is dropped; one at 100x (40 dB) is kept. Comparing
// against the dominant pole -- not merely against the other factors in the same
// numerator/denominator -- is what drops a cluster of fast zeros that are close
// to *each other* but all far beyond the dominant pole. A degree>=2 factor
// (a quadratic that did not factor symbolically) is reduced root-by-root.
void drop_far_factors(std::vector<Factor>& factors, ParamTable& pt,
                      const ex& s, double ref_tau, double threshold_db,
                      double band_tau, const std::vector<Candidate>& cands,
                      bool allow_numeric, bool keep_all,
                      const std::string& where,
                      std::vector<Dropped>& dropped) {
    // A band-pass (zero at DC, two or more poles) must keep its upper corner
    // even when it lies beyond the sweep: dropping it leaves a one-sided
    // transfer function and a meaningless -3 dB figure.
    if (keep_all) return;
    if (ref_tau <= 0.0 && band_tau <= 0.0) return;
    double lim = std::pow(10.0, threshold_db / 20.0);
    std::vector<Factor> kept;
    for (auto f : factors) {
        int deg = 0;
        try { deg = f.expr.degree(s); } catch (...) { deg = 0; }
        if (!f.origin && deg >= 2) {
            // Dropping individual roots of an unfactored polynomial requires
            // numeric roots, and those rewrite the factor with numeric
            // coefficients. That is exactly what "approx roots" opts into;
            // with it off, keep the symbolic factor whole rather than silently
            // replacing its coefficients with estimates.
            if (allow_numeric) {
                reduce_far_roots(f, pt, s, ref_tau, lim, band_tau, cands, where,
                                 dropped);
                if (!f.expr.is_equal(ex(1))) kept.push_back(f);
            } else {
                kept.push_back(f);
            }
            continue;
        }
        double tau = factor_tau(f, pt, s);
        // "At or beyond" the threshold is dropped (60 dB == 1000x). The
        // *1.000001 tolerates floating-point error at an exact power-of-ten.
        // A pole/zero above the top of the sweep is outside the analysed band
        // altogether, so it is dropped whatever the threshold says.
        const double atau = std::fabs(tau);
        bool by_ratio =
            ref_tau > 0.0 && atau > 0.0 && atau <= ref_tau / lim * 1.000001;
        bool by_band = band_tau > 0.0 && atau > 0.0 && atau < band_tau / 100.0;
        if (by_ratio || by_band) {
            // Report against whichever reference did the dropping, so a
            // band-dropped pole reads relative to the top of the sweep.
            double ref = by_ratio ? ref_tau : band_tau;
            dropped.push_back({where + ", factor", f.text,
                               20.0 * std::log10(tau / ref)});
        } else {
            kept.push_back(f);
        }
    }
    factors = kept;
}

// Magnitude helper: |e| at s = 0 with the user's parameter estimates, with a
// floor to keep log10 sane when a summand has zero numeric value (a bare
// parameter or a term that simplifies to 0).
static double num_mag(const ex& e, const ParamTable& pt) {
    std::complex<double> z = eval_complex(e, pt, 0.0);
    double mag = std::hypot(z.real(), z.imag());
    return mag > 0.0 ? mag : 1e-30;
}

// Pull a common factor out of a sum of products: a*x + a*y -> a*(x+y).
// Used to make pole labels readable ("(Rd||ro)*(Cgd+CL)").
// Only a *polynomial* common factor is pulled out: pulling out a factor that
// itself sits in a denominator would turn the sum into (a/x + b) inside a
// product, which is not a valid factor and prints as garbage.
ex factor_common_impl(const ex& e) {
    if (!is_a<GiNaC::add>(e)) return e;
    // collect the multiplicative factor lists of each term
    std::vector<std::vector<ex>> terms;
    for (size_t i = 0; i < e.nops(); ++i) {
        std::vector<ex> fs;
        const ex& t = e.op(i);
        if (is_a<GiNaC::mul>(t)) {
            for (size_t j = 0; j < t.nops(); ++j) fs.push_back(t.op(j));
        } else {
            fs.push_back(t);
        }
        terms.push_back(fs);
    }
    if (terms.empty() || terms.front().empty()) return e;
    // common factors: present in every term (compare structurally). Only
    // polynomial factors (non-negative powers) are extracted -- pulling out a
    // factor that lives in a denominator would turn the sum into a nested
    // fraction such as (a/x + b)*x, which is not low-entropy and reads badly.
    auto is_polynomial_factor = [](const ex& f) {
        if (is_a<GiNaC::power>(f)) {
            const ex& xp = f.op(1);
            if (is_a<numeric>(xp) && GiNaC::ex_to<numeric>(xp).is_negative())
                return false;
        }
        return true;
    };
    std::vector<ex> common;
    for (const ex& f : terms[0]) {
        if (!is_polynomial_factor(f)) continue;
        bool inall = true;
        for (size_t i = 1; i < terms.size() && inall; ++i) {
            bool found = false;
            for (const ex& g : terms[i])
                if (g.is_equal(f)) { found = true; break; }
            if (!found) inall = false;
        }
        if (inall) common.push_back(f);
    }
    if (common.empty()) return e;
    // divide each term by the common part
    ex cpart = ex(1);
    for (const ex& f : common) cpart = cpart * f;
    ex rest = (e / cpart).normal();
    if (!is_a<GiNaC::add>(rest)) return e;
    return cpart * rest;
}

// Factor each s-coefficient of a polynomial separately. factor_common_impl
// only pulls a factor common to *every* term of the whole polynomial, so for
// an impedance whose constant term is a sum (e.g. R1 + ro + s*R1*ro*Cds +
// s*C1*R1*ro) it leaves the s^1 coefficient un-factored. Factoring per power
// of s turns that into R1 + ro + s*R1*ro*(Cds + C1), which is the compact
// form the pole/time-constant labels also use.
ex factor_coeffs(const ex& poly, const ex& s) {
    int deg = 0;
    try { deg = poly.has(s) ? poly.degree(s) : 0; } catch (...) { return poly; }
    if (deg < 0 || deg > 64) return poly;
    ex acc = 0;
    for (int k = 0; k <= deg; ++k) {
        ex c = poly.coeff(s, k);
        if (c.is_zero()) continue;
        ex fc = factor_common_impl(c);
        acc += (fc.is_zero() ? c : fc) * GiNaC::pow(s, k);
    }
    return acc;
}

// Collapse a parallel combination to its dominant argument when the other is
// negligible. par(a,b) = a*b/(a+b); if b >> a then par -> a (the smaller
// resistance wins in parallel -- the big resistor is negligible), and if
// a >> b then par -> b. This is the "ignore negligible for parallel terms"
// rule the user asked for, and the capacitor dual falls out naturally: a
// parallel combination of *capacitances* never appears as par() (they sum),
// while a series combination of resistors never appears as par() either, so
// this only ever fires on genuine parallel resistor pairs.
ex prune_parallel(const ex& e, const ParamTable& pt, double threshold_db) {
    if (is_parallel(e)) {
        std::vector<ex> args = parallel_args(e);
        if (args.size() == 2) {
            double ma = num_mag(args[0], pt);
            double mb = num_mag(args[1], pt);
            double lim = std::pow(10.0, threshold_db / 20.0);
            if (ma > 0.0 && mb > 0.0) {
                // par(a,b) = a*b/(a+b): the SMALLER resistance carries the
                // current, so the bigger one is negligible. When b is at least
                // `lim` times a the combination tends to a (the threshold is
                // inclusive: "10x and above"), and vice versa.
                if (mb >= ma * lim * (1.0 - 1e-12))
                    return prune_parallel(args[0], pt, threshold_db);
                if (ma >= mb * lim * (1.0 - 1e-12))
                    return prune_parallel(args[1], pt, threshold_db);
            }
        }
        GiNaC::exvector a2;
        for (const auto& a : args)
            a2.push_back(prune_parallel(a, pt, threshold_db));
        return make_parallel(a2);
    }
    if (is_a<GiNaC::add>(e) || is_a<GiNaC::mul>(e)) {
        GiNaC::exvector ops;
        for (size_t i = 0; i < e.nops(); ++i)
            ops.push_back(prune_parallel(e.op(i), pt, threshold_db));
        if (is_a<GiNaC::add>(e)) return ex(GiNaC::add(ops));
        return ex(GiNaC::mul(ops));
    }
    if (is_a<GiNaC::power>(e)) {
        return GiNaC::pow(prune_parallel(e.op(0), pt, threshold_db), e.op(1));
    }
    return e;
}

// Does an expression contain a negative (inverse) power, e.g. R1^(-1) or
// (R1+ro)^(-1)? An inverse of an Ohm expression is a *conductance*, not a
// resistance, so it must never be mistaken for a series resistor.
static bool has_negative_power(const ex& e) {
    if (is_a<GiNaC::power>(e)) {
        if (is_a<numeric>(e.op(1)) && GiNaC::ex_to<numeric>(e.op(1)).is_negative())
            return true;
        return has_negative_power(e.op(0));
    }
    if (is_a<GiNaC::add>(e) || is_a<GiNaC::mul>(e)) {
        for (size_t i = 0; i < e.nops(); ++i)
            if (has_negative_power(e.op(i))) return true;
    }
    return false;
}

// Classify a sum whose every term is a single passive element of the SAME
// physical class: R1 + R2 (all Ohm), C1 + C2 (all Farad), L1 + L2 (all Henry).
// Such a sum is either a series combination (R, L) or a parallel combination
// (C), always with the "keep the largest term" semantics. A mixed sum, or one
// containing a conductance 1/R, is not uniform. Returns false when not uniform.
static bool uniform_passive_sum(const ex& e, const ParamTable& pt,
                                UnitClass& cls) {
    if (!is_a<GiNaC::add>(e)) return false;
    cls = UnitClass::Plain;
    for (size_t i = 0; i < e.nops(); ++i) {
        const ex& t = e.op(i);
        if (has_negative_power(t)) return false;
        // the term's class: which unit-class symbol does it contain?
        UnitClass tc = UnitClass::Plain;
        int seen = 0;
        for (const auto& kv : pt.cls) {
            auto sit = pt.syms.find(kv.first);
            if (sit == pt.syms.end()) continue;
            if (!t.has(sit->second)) continue;
            if (kv.second != UnitClass::Ohm && kv.second != UnitClass::Farad &&
                kv.second != UnitClass::Henry)
                return false; // a gm / dimensionless symbol: not a passive sum
            tc = kv.second;
            ++seen;
        }
        // Exactly one passive symbol: a bare element (R1, C3, L2). A product
        // like C1*C2 has units F^2 and is NOT a capacitor, so it must not be
        // treated as one here (that magnitude pruning handles it, and records
        // it in `dropped`).
        if (seen != 1) return false;
        if (i == 0) cls = tc;
        else if (tc != cls) return false; // mixed classes
    }
    return cls != UnitClass::Plain;
}

// The series/parallel "keep the largest" rule, for a uniform passive sum.
// R1 + R2 -> R1 (series R), C1 + C2 -> C1 (parallel C), L1 + L2 -> L1 (series
// L): in all three the larger term dominates and a term more than threshold_db
// below it falls away.
static ex drop_small_terms(const ex& sum, const ParamTable& pt,
                           double threshold_db) {
    double lim = std::pow(10.0, threshold_db / 20.0);
    double best = -1e300;
    for (size_t i = 0; i < sum.nops(); ++i)
        best = std::max(best, num_mag(sum.op(i), pt));
    ex acc = 0;
    for (size_t i = 0; i < sum.nops(); ++i)
        if (num_mag(sum.op(i), pt) >= best / lim) acc += sum.op(i);
    return acc.is_zero() ? sum : acc;
}

// Reduce a *held* series atom ser(a,b) with the 20 dB "keep the largest" rule:
// ser(R1,R2) -> R1 when R2 is more than threshold_db below R1. Returns true and
// sets `out` when the atom changed. A held series group is the structural form
// the MNA fold produces, so this is where the "ignore negligible" series rule
// is applied to it (the expanded-sum path below handles the non-held case).
static bool reduce_held_series(const ex& e, const ParamTable& pt,
                              double threshold_db, ex& out) {
    if (!is_series(e)) return false;
    std::vector<ex> args = series_args(e);
    if (args.size() < 2) return false;
    double lim = std::pow(10.0, threshold_db / 20.0);
    double best = -1e300;
    for (const ex& a : args) best = std::max(best, num_mag(a, pt));
    std::vector<ex> keep;
    for (const ex& a : args)
        if (num_mag(a, pt) >= best / lim) keep.push_back(a);
    if (keep.size() == args.size()) return false;   // nothing dropped
    out = keep.empty() ? e : make_series(keep);
    return true;
}

// Collapse a series combination of resistors to the dominant one (20 dB):
// R1 + R2 -> R1 when R2 << R1, and R1*C + R2*C -> R1*C. This is the series
// dual of prune_parallel, and it runs at the same (20 dB) structural threshold
// -- distinct from the 60 dB pole/zero reduction applied after factoring.
ex prune_series(const ex& e, const ParamTable& pt, double threshold_db) {
    // A held series atom (from the structural MNA fold): reduce its operands
    // first, then apply the "keep the largest" rule to the held sum itself.
    if (is_series(e)) {
        std::vector<ex> args = series_args(e);
        std::vector<ex> rargs;
        for (const ex& a : args) rargs.push_back(prune_series(a, pt, threshold_db));
        ex built = make_series(rargs);
        ex out;
        if (reduce_held_series(built, pt, threshold_db, out)) return out;
        return built;
    }
    // Recurse into a held parallel atom's operands so a ser() nested inside it
    // is reduced too, then rebuild the atom.
    if (is_parallel(e)) {
        std::vector<ex> args = parallel_args(e);
        if (args.size() != 2) return e;
        ex a = prune_series(args[0], pt, threshold_db);
        ex b = prune_series(args[1], pt, threshold_db);
        return make_parallel({a, b});
    }
    if (is_a<GiNaC::add>(e)) {
        GiNaC::exvector ops;
        for (size_t i = 0; i < e.nops(); ++i)
            ops.push_back(prune_series(e.op(i), pt, threshold_db));
        ex sum = GiNaC::add(ops);
        if (!is_a<GiNaC::add>(sum)) return sum;
        UnitClass cls;
        if (uniform_passive_sum(sum, pt, cls))
            return drop_small_terms(sum, pt, threshold_db);
        // R1*C + R2*C factors to C*(R1 + R2) (or (R1+R2)*C -- GiNaC's operand
        // order depends on symbol serial numbers, so scan for the residual add
        // rather than assuming it is the last factor). Reduce the residual sum.
        ex fc = factor_common_impl(sum);
        if (is_a<GiNaC::mul>(fc) && fc.nops() >= 2) {
            ex inner = 0, common = 1;
            for (size_t i = 0; i < fc.nops(); ++i) {
                if (is_a<GiNaC::add>(fc.op(i))) inner = fc.op(i);
                else common = common * fc.op(i);
            }
            UnitClass icls;
            if (!inner.is_zero() && uniform_passive_sum(inner, pt, icls)) {
                ex reduced = drop_small_terms(inner, pt, threshold_db);
                if (!reduced.is_equal(inner))
                    return common * reduced;
            }
        }
        return sum;
    }
    if (is_a<GiNaC::mul>(e)) {
        GiNaC::exvector ops;
        for (size_t i = 0; i < e.nops(); ++i)
            ops.push_back(prune_series(e.op(i), pt, threshold_db));
        return ex(GiNaC::mul(ops));
    }
    // NOTE: do NOT recurse into power(). A negative power like (R1+ro)^(-1) is
    // the denominator of a *parallel* combination R1||ro = R1*ro/(R1+ro); the
    // sum R1+ro there must stay intact (collapsing it to ro would corrupt the
    // parallel resistance). Only genuine series sums -- R1 + R2 at the top of a
    // coefficient, or R1*C + R2*C -- are series-reduced.
    return e;
}

// Reduce a gain expression by dropping negligible terms inside its sums, using
// the same 20 dB structural rule as the series/parallel pass. A/(A+1) with
// A = 1e9 collapses to 1 (the "+1" is 180 dB down); with A = 1 it stays.
ex simplify_gain(const ex& e, const ParamTable& pt, double threshold_db) {
    if (is_a<GiNaC::add>(e)) {
        GiNaC::exvector ops;
        for (size_t i = 0; i < e.nops(); ++i)
            ops.push_back(simplify_gain(e.op(i), pt, threshold_db));
        ex sum = GiNaC::add(ops);
        if (!is_a<GiNaC::add>(sum)) return sum;
        double best = -1e300;
        for (size_t i = 0; i < sum.nops(); ++i)
            best = std::max(best, num_mag(sum.op(i), pt));
        double lim = std::pow(10.0, threshold_db / 20.0);
        ex acc = 0;
        for (size_t i = 0; i < sum.nops(); ++i)
            if (num_mag(sum.op(i), pt) >= best / lim) acc += sum.op(i);
        return acc.is_zero() ? sum : acc;
    }
    if (is_a<GiNaC::mul>(e)) {
        GiNaC::exvector ops;
        for (size_t i = 0; i < e.nops(); ++i)
            ops.push_back(simplify_gain(e.op(i), pt, threshold_db));
        return ex(GiNaC::mul(ops));
    }
    if (is_a<GiNaC::power>(e)) {
        // A negative power is a denominator: simplify the base, then try the
        // ratio rule against a numerator that may sit outside this node.
        ex base = simplify_gain(e.op(0), pt, threshold_db);
        return GiNaC::pow(base, e.op(1));
    }
    return e;
}

// Reduce a coefficient all the way: recurse the structural rules, then let
// GiNaC cancel the result. This is what turns A/(GBW*(1+A)) into 1/GBW when A
// is large: the (1+A) inside the denominator reduces to A, so the A cancels.
ex simplify_coeff(const ex& e, const ParamTable& pt, double threshold_db) {
    return simplify_gain(e, pt, threshold_db).normal();
}

// Wrap a factor's text in parentheses when it is a sum or a ratio, so a
// product of factors prints unambiguously: "(a+b)" not "a+b". The text path
// uses an ASCII `*` (see core/Print.cpp); `pruned.latex` is built separately
// with real LaTeX.
std::string paren_factor(const std::string& t) {
    if (t == "1") return t;
    bool sum = t.find('+') != std::string::npos ||
               t.find(" - ") != std::string::npos;
    bool ratio = t.find('/') != std::string::npos;
    bool product = t.find('*') != std::string::npos;
    if (sum || ratio || product) return "(" + t + ")";
    return t;
}

// Already enclosed by one matching outer pair of parentheses?
bool already_wrapped(const std::string& t) {
    if (t.size() < 2 || t.front() != '(' || t.back() != ')') return false;
    int depth = 0;
    for (size_t i = 0; i < t.size(); ++i) {
        if (t[i] == '(') ++depth;
        else if (t[i] == ')') {
            --depth;
            if (depth == 0) return i == t.size() - 1;
        }
    }
    return false;
}

std::string join_factors_pretty(const std::vector<Factor>& fs) {
    std::string out;
    for (const auto& f : fs) {
        if (f.text == "1" && !out.empty()) continue;
        std::string t = f.text;
        // the origin factor s^k needs no parentheses
        if (!f.origin && !already_wrapped(t)) t = paren_factor(t);
        if (out.empty())
            out = t;
        else
            out += "*" + t;
    }
    return out.empty() ? "1" : out;
}

std::string wrap_compound(const std::string& t) {
    if (t == "1") return t;
    if (already_wrapped(t)) return t;
    bool compound = t.find('*') != std::string::npos ||
                    t.find('+') != std::string::npos ||
                    t.find('-') != std::string::npos ||
                    t.find('/') != std::string::npos ||
                    t.find('|') != std::string::npos;
    return compound ? "(" + t + ")" : t;
}

} // namespace

// ---------------------------------------------------------------------------
namespace {
// A polynomial in s, printed the same way as the plain-text printer in
// Print.cpp: the terms in decreasing order of the power, and the coefficient
// before the power ("C1*s^2 + R1*s", and "R1*C1*s", not "R1*s*C1"). The
// terms are split without expanding, so an authored grouping stays grouped.
std::string poly_in_s_latex(const ex& e, const ex& s) {
    if (!e.has(s)) return to_latex_cdot(e);

    std::vector<STerm> terms = split_in_s(e, s);
    std::stable_sort(terms.begin(), terms.end(),
                     [](const STerm& a, const STerm& b) { return a.k > b.k; });

    std::string out;
    bool first = true;
    for (const STerm& t : terms) {
        if (t.coeff.is_zero()) continue;
        // The SAME per-coefficient factoring the text printer applies
        // (pretty_in_s runs factor_sum here; factor_common_impl below is
        // its mirror): Cds*R1 + R1*C1 becomes R1*(Cds + C1), so the Math
        // tab and the Report tab show the one factored time constant
        // instead of disagreeing about it.
        ex c = factor_common_impl(t.coeff);
        std::string cs = to_latex_cdot(c);
        // A coefficient that is itself a sum has to be parenthesised, or the
        // power of s would bind to its last term only.
        if (is_a<GiNaC::add>(c) || is_a<GiNaC::add>(c.expand()))
            cs = "\\left(" + cs + "\\right)";
        bool neg = !cs.empty() && cs[0] == '-';
        if (neg) cs.erase(0, 1);
        std::string body;
        if (t.k == 0) {
            body = cs;
        } else {
            const std::string spow =
                (t.k == 1) ? "s" : ("s^{" + std::to_string(t.k) + "}");
            body = (cs == "1") ? spow : (cs + "\\cdot " + spow);
        }
        if (body.empty()) continue;
        if (first) {
            out += (neg ? "-" : "") + body;
            first = false;
        } else {
            out += (neg ? " - " : " + ") + body;
        }
    }
    return out.empty() ? "0" : out;
}

// LaTeX printer that inserts an explicit `\cdot` between every multiplied
// factor, so `Cds_M1 ro_M1` (juxtaposition) becomes `Cds_M1\cdot ro_M1` and
// never reads as a single term. Fractions and everything GiNaC already
// handles well (subscripts, \left..\right, \frac, \parallel) are delegated to
// GiNaC's own print_latex; we only special-case the plain product / sum
// nodes. A `mul` that contains a negative-power factor (a ratio) is left to
// print_latex so it renders as \frac{..}{..} rather than a\cdot b^{-1}.
// LaTeX for one numeric value, with the same digit discipline as Print.cpp's
// fmt_number: exact integers stay exact, small exact rationals print as
// \frac, and everything else (double-constructed values -- coefficients
// rebuilt from numeric roots -- and floating point) prints with six
// significant digits. GiNaC's own print_latex would print the full exact
// binary rational of a double-derived value ("5.631999999999999742 \cdot
// 10^{-8}"), which is exactly the noise this project exists to remove.
static std::string latex_num(const numeric& n) {
    if (n.is_integer()) {
        std::ostringstream os;
        os << n;
        return os.str();
    }
    if (n.is_rational() && !n.is_integer()) {
        std::ostringstream on, od;
        on << n.numer();
        od << n.denom();
        const std::string ns = on.str(), ds = od.str();
        if (ns.size() <= 7 && ds.size() <= 7)
            return "\\frac{" + ns + "}{" + ds + "}";
    }
    double d = n.to_double();
    char buf[64];
    if (d == std::floor(d) && std::fabs(d) < 1e15) {
        std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(d));
        return buf;
    }
    std::snprintf(buf, sizeof(buf), "%.6g", d);
    std::string g = buf;
    const size_t ep = g.find_first_of("eE");
    if (ep == std::string::npos) return g;
    const std::string mant = g.substr(0, ep);
    const long e = std::stol(g.substr(ep + 1));
    if (e == 0) return g;
    return mant + "\\cdot 10^{" + std::to_string(e) + "}";
}

std::string to_latex_cdot(const ex& e) {
    if (is_a<GiNaC::mul>(e)) {
        // Merge square roots into one: GiNaC splits a radical of a
        // product/quotient into sqrt(..)\cdot sqrt(..) factors (or a negative
        // half-power), which renders as a chain of separate roots and reads
        // ambiguously. Group them back under one \sqrt (or \frac{1}{\sqrt{..}}).
        {
            ex numpart = 1, numrad = 1, denrad = 1;
            bool all_sqrt = true;
            for (size_t i = 0; i < e.nops() && all_sqrt; ++i) {
                const ex& f = e.op(i);
                if (is_a<numeric>(f)) { numpart = numpart * f; continue; }
                if (is_a<GiNaC::power>(f) && is_a<numeric>(f.op(1))) {
                    double x = GiNaC::ex_to<numeric>(f.op(1)).to_double();
                    if (x == 0.5) { numrad = numrad * f.op(0); continue; }
                    if (x == -0.5) { denrad = denrad * f.op(0); continue; }
                }
                all_sqrt = false;
            }
            if (all_sqrt && (!numrad.is_equal(ex(1)) ||
                             !denrad.is_equal(ex(1)))) {
                // Keep a negative numeric factor as a leading sign: folding
                // it into the radicand as a square would flip the sign.
                bool neg = false;
                ex nabs = numpart;
                if (is_a<numeric>(numpart) &&
                    GiNaC::ex_to<numeric>(numpart).to_double() < 0.0) {
                    neg = true;
                    nabs = -numpart;
                }
                ex merged = (nabs * nabs * numrad / denrad).normal();
                ex outside, inside;
                split_radical(merged, outside, inside);
                std::string root;
                if (inside.is_equal(ex(1))) {
                    root = to_latex_cdot(outside);
                } else {
                    root = "\\sqrt{" + to_latex_cdot(inside) + "}";
                    if (!outside.is_equal(ex(1)))
                        root = to_latex_cdot(outside) + "\\cdot " + root;
                }
                if (neg) root = "-" + root;
                return root;
            }
        }
        bool has_denominator = false;
        for (size_t i = 0; i < e.nops(); ++i) {
            const ex& op = e.op(i);
            if (is_a<GiNaC::power>(op)) {
                const ex& xp = op.op(1);
                if (is_a<numeric>(xp) &&
                    GiNaC::ex_to<numeric>(xp).is_negative())
                    has_denominator = true;
            }
        }
        if (has_denominator) {
            // Print as \frac{numerator}{denominator} with every product dotted,
            // rather than letting GiNaC juxtapose the factors (which read as one
            // term: "4 \sqrt{2} I2" instead of "4\cdot\sqrt{2}\cdot I_2").
            std::vector<ex> nfac, dfac;
            for (size_t i = 0; i < e.nops(); ++i) {
                const ex& op = e.op(i);
                if (is_a<GiNaC::power>(op) && is_a<numeric>(op.op(1)) &&
                    GiNaC::ex_to<numeric>(op.op(1)).is_negative())
                    dfac.push_back(GiNaC::pow(op.op(0), -op.op(1)));
                else
                    nfac.push_back(op);
            }
            // A rational coefficient reads better hoisted out in front of the
            // fraction (1/2\cdot\frac{..}{..}) than nested inside it.
            ex coeff = 1;
            std::vector<ex> keep;
            for (size_t i = 0; i < nfac.size(); ++i) {
                if (is_a<numeric>(nfac[i])) coeff = coeff * nfac[i];
                else keep.push_back(nfac[i]);
            }
            auto join = [](const std::vector<ex>& v) {
                std::string s;
                for (size_t i = 0; i < v.size(); ++i) {
                    if (i) s += "\\cdot ";
                    std::string f = to_latex_cdot(v[i]);
                    if (is_a<GiNaC::add>(v[i]) ||
                        is_a<GiNaC::add>(v[i].expand()))
                        f = "\\left(" + f + "\\right)";
                    s += f;
                }
                return s;
            };
            std::string num = join(keep);
            const std::string den = join(dfac);
            const bool unit = coeff.is_equal(ex(1));
            if (num.empty()) {
                std::string c = unit ? std::string("1") : to_latex_cdot(coeff);
                return "\\frac{" + c + "}{" + den + "}";
            }
            std::string frac = "\\frac{" + num + "}{" + den + "}";
            if (unit) return frac;
            std::string c = to_latex_cdot(coeff);
            if (!c.empty() && c[0] == '-')
                return "-" + c.substr(1) + "\\cdot " + frac;
            return c + "\\cdot " + frac;
        }
        // Separate the numeric coefficient from the symbolic factors.
        ex coeff = 1;
        std::vector<ex> sym;
        for (size_t i = 0; i < e.nops(); ++i) {
            const ex& op = e.op(i);
            if (is_a<numeric>(op)) coeff = coeff * op;
            else sym.push_back(op);
        }
        bool neg = false;
        if (is_a<numeric>(coeff)) {
            numeric nc = GiNaC::ex_to<numeric>(coeff);
            if (nc.is_negative()) { neg = true; coeff = -coeff; }
        }
        std::string body;
        if (!coeff.is_equal(ex(1))) body += to_latex_cdot(coeff);
        for (size_t i = 0; i < sym.size(); ++i) {
            if (i > 0 || !body.empty()) body += "\\cdot ";
            // A factor that is itself a sum (e.g. (Cds_M1 + C1) inside
            // s*(Cds_M1 + C1)*R1) must be parenthesised, or the printed form
            // loses its grouping and no longer matches the text result.
            std::string ft = to_latex_cdot(sym[i]);
            if (is_a<GiNaC::add>(sym[i]) || is_a<GiNaC::add>(sym[i].expand()))
                ft = "\\left(" + ft + "\\right)";
            body += ft;
        }
        return (neg ? "-" : "") + body;
    }
    if (is_a<GiNaC::power>(e)) {
        const ex& base = e.op(0);
        const ex& xp = e.op(1);
        if (is_a<numeric>(xp)) {
            const numeric n = GiNaC::ex_to<numeric>(xp);
            // A radical: recurse so the radicand's products keep their \cdot.
            if (n.is_equal(numeric(1, 2)))
                return "\\sqrt{" + to_latex_cdot(base) + "}";
            if (n.is_equal(numeric(-1, 2)))
                return "\\frac{1}{\\sqrt{" + to_latex_cdot(base) + "}}";
            if (n.is_integer() && n.is_negative()) {
                std::string d = to_latex_cdot(GiNaC::pow(base, -xp));
                return "\\frac{1}{" + d + "}";
            }
        }
    }
    if (is_a<GiNaC::add>(e)) {
        std::string out;
        for (size_t i = 0; i < e.nops(); ++i) {
            std::string t = to_latex_cdot(e.op(i));
            bool tneg = !t.empty() && t[0] == '-';
            if (tneg) t = t.substr(1);
            if (i == 0) out += (tneg ? "-" : "") + t;
            else out += (tneg ? " - " : " + ") + t;
        }
        return out;
    }
    if (is_a<numeric>(e))
        return latex_num(GiNaC::ex_to<numeric>(e));
    std::ostringstream os;
    e.print(GiNaC::print_latex(os));
    return os.str();
}
} // namespace

std::string to_latex(const ex& e) { return to_latex_cdot(e); }

// The right-hand side of the low-entropy LaTeX (no "H(s) = " prefix), so
// callers can attach it to whatever left-hand side they need (e.g. the loop
// gain uses H_inf, T, beta, H).
std::string low_entropy_latex_rhs(const LowEntropy& le) {
    std::ostringstream os;
    // A gain of exactly 1 is not printed at all: emitting it as "1\cdot ..."
    // in the numerator is noise (the text path already special-cases it).
    bool unit_gain = le.gain.is_equal(GiNaC::ex(1));
    std::string K = unit_gain ? std::string() : to_latex_cdot(le.gain);
    // A factor is wrapped in \left(...\right) when it's a sum (so an additive
    // group stays visually distinct from the product around it). Products get
    // an explicit \cdot between factors (to_latex_cdot) so `Cds_M1 ro_M1`
    // never reads as one term.
    auto is_sum = [](const GiNaC::ex& f) {
        return GiNaC::is_a<GiNaC::add>(f) ||
               GiNaC::is_a<GiNaC::add>(f.expand());
    };
    auto factor_tex = [&](const GiNaC::ex& f) {
        // A factor that is a polynomial in s gets the polynomial printer, so
        // its terms are in decreasing order and the coefficient comes before
        // the power of s.
        std::string tex;
        if (f.has(le.s))
            tex = poly_in_s_latex(f, le.s);
        else
            tex = to_latex_cdot(f);
        if (is_sum(f)) return "\\left(" + tex + "\\right)";
        return tex;
    };
    std::string N, D;
    for (const auto& f : le.num_factors) {
        if (!N.empty()) N += "\\cdot ";
        N += factor_tex(f.expr);
    }
    for (const auto& f : le.den_factors) {
        if (!D.empty()) D += "\\cdot ";
        D += factor_tex(f.expr);
    }
    std::string num = K;
    if (!N.empty()) num += (num.empty() ? "" : "\\cdot ") + N;
    if (num.empty()) num = "1";
    // A gain that is itself a single fraction is folded into the denominator:
    // \frac{P}{Q} / D  ->  \frac{P}{Q\cdot D}. Printing it as a fraction of a
    // fraction is the reciprocal output-resistance gain, which reads badly.
    if (N.empty() && !D.empty() && num.rfind("\\frac{", 0) == 0) {
        size_t i = 6;
        int depth = 1;
        size_t p1 = 0;
        for (; i < num.size(); ++i) {
            if (num[i] == '{') ++depth;
            else if (num[i] == '}' && --depth == 0) { p1 = i; break; }
        }
        if (p1 > 6 && i + 1 < num.size() && num[i + 1] == '{') {
            const size_t q0 = i + 2;
            depth = 1;
            size_t q1 = 0;
            for (size_t j = q0; j < num.size(); ++j) {
                if (num[j] == '{') ++depth;
                else if (num[j] == '}' && --depth == 0) { q1 = j; break; }
            }
            // Only when the gain *is* exactly that fraction (nothing after).
            if (q1 > q0 && q1 + 1 == num.size()) {
                os << "\\frac{" << num.substr(6, p1 - 6) << "}{"
                   << num.substr(q0, q1 - q0) << "\\cdot " << D << "}";
                return os.str();
            }
        }
    }
    if (D.empty())
        os << num;
    else
        os << "\\frac{" << num << "}{" << D << "}";
    return os.str();
}

std::string low_entropy_latex(const LowEntropy& le) {
    return "H(s) = " + low_entropy_latex_rhs(le);
}

// ---------------------------------------------------------------------------
// main entry
// ---------------------------------------------------------------------------
LowEntropy low_entropy(const ex& num, const ex& den, ParamTable& params,
                       const LowEntropyOptions& opts) {
    LowEntropy R;
    ex s = params.get("s");
    R.s = s;
    R.gain = ex(1);

    // Resolve the pruning thresholds. The public interface expresses them as
    // *ratios* (10 = "10x and above"), but the engine works in dB. The
    // component ratio collapses series/parallel pairs; the pole/zero ratio
    // bounds which poles and zeros survive. A ratio of 0 falls back to the
    // legacy dB field so old callers keep working.
    const double comp_db =
        opts.component_threshold_ratio > 0.0
            ? 20.0 * std::log10(opts.component_threshold_ratio)
            : opts.threshold_db;
    const double pz_ratio = opts.pole_zero_threshold_ratio > 0.0
                                ? opts.pole_zero_threshold_ratio
                                : std::pow(10.0,
                                           opts.pole_zero_threshold_db / 20.0);
    const double pz_db = 20.0 * std::log10(pz_ratio);

    // Normalise the *ratio* into one reduced fraction (num and den from MNA
    // carry arbitrary common factors; reducing cancels them).
    ex Hrat = (num / den).normal();
    ex n = Hrat.numer().expand();
    ex d = Hrat.denom().expand();
    if (n.is_zero()) {
        R.gain = ex(0);
        R.text = "0";
        R.text_poly = "0";
        R.latex = "H(s) = 0";
        return R;
    }

    // 1. cancel common s^k
    auto ldeg = [&](const ex& e) -> int {
        if (!e.has(s)) return 0;
        try { return e.ldegree(s); } catch (...) { return 0; }
    };
    int kn = ldeg(n), kd = ldeg(d);
    int common = std::min(kn, kd);
    if (common > 0) {
        n = (n / GiNaC::pow(s, common)).normal();
        d = (d / GiNaC::pow(s, common)).normal();
        kn -= common;
        kd -= common;
    }
    int s_zeros = 0, s_poles = 0;
    bool den_origin_pole = false;
    // The coefficient left on the denominator's s^k term (the C1 in 1/(s*C1)).
    // It is carried into the origin factor so the constant is never lost: the
    // factor prints as `s*C1` and the whole thing as 1/(s*C1).
    ex origin_scale = ex(1);
    if (kn > 0) {
        s_zeros = kn;
        n = (n / GiNaC::pow(s, kn)).normal();
    }
    if (kd > 0) {
        s_poles = kd;
        den_origin_pole = true;
        ex cs = d.coeff(s, kd);
        if (!cs.is_zero() && !cs.is_equal(ex(1))) {
            origin_scale = cs;
            d = (d / cs).normal();
        }
        d = (d / GiNaC::pow(s, kd)).normal();
    }

    // 2. Normalize by the denominator constant term so den(0) == 1. This is
    //    what lets the factored output read as (1 + s*tau1)(1 + s*tau2): the
    //    s-coefficients of the polynomial are not multiplied by the (in
    //    general symbolic) DC gain, and a genuine parallel combination
    //    C1*R1*R2/(R1+R2) collapses to a single (R1||R2)*C1.
    ex c0d = d.coeff(s, 0);
    if (c0d.is_zero()) c0d = d.coeff(s, std::min(kd, 1));
    if (c0d.is_zero()) c0d = ex(1);
    // A denominator with a pole at the origin is an impedance / admittance,
    // not a DC-scaled transfer function: the residual constant is the
    // coefficient of the s^k term (e.g. the C1 in 1/(s*C1)) and dividing
    // through by it would drag that constant up into the numerator, turning
    //     (1 + s*C1*R1) / (s*C1)
    // into the nested-fraction mess
    //     1/C1*(1 + s*C1*R1) / s
    // So leave the constant where it belongs when an origin pole was pulled.
    if (opts.normalize && !den_origin_pole && !c0d.is_equal(ex(1))) {
        n = (n / c0d).normal();
        d = (d / c0d).normal();
    }

    // 3. parallel rewrite (moved before magnitude pruning), applied per
    //    s-coefficient, followed by a parallel-aware collapse. The parallel
    //    structure must be recovered BEFORE magnitude pruning: pruning a
    //    series-form `R1 + ro` would drop the small resistor, but that same
    //    expression is the denominator of a parallel `R1||ro = R1*ro/(R1+ro)`,
    //    where the BIG resistor is the negligible one. Recovering `R1||ro`
    //    first lets prune_parallel drop the right term.
    if (opts.use_parallel) {
        auto poly_par = [&](const ex& poly) -> ex {
            int deg = 0;
            try { deg = poly.has(s) ? poly.degree(s) : 0; } catch (...) { deg = 0; }
            if (deg < 0 || deg > 64) return poly;
            ex acc = 0;
            for (int k = 0; k <= deg; ++k) {
                ex c = poly.coeff(s, k);
                if (c.is_zero()) continue;
                c = c.expand();
                // Factor the coefficient so a product denominator such as
                // (R1+R2)*(1+A) is exposed: this lets to_parallel recover an
                // embedded (R1||R2) that an expanded coefficient would hide.
                // The negative power may be nested inside the operands of a sum
                // of rationals (the mirror denominator's s^2/s^3 terms), so the
                // check recurses; a plain polynomial coefficient has none and is
                // left untouched (factoring it would be slow and can split a
                // grouped (C1 + Cds) factor).
                std::function<bool(const ex&)> has_neg = [&](const ex& e) {
                    if (is_a<GiNaC::power>(e) && is_a<numeric>(e.op(1)) &&
                        GiNaC::ex_to<numeric>(e.op(1)).is_negative())
                        return true;
                    for (size_t i = 0; i < e.nops(); ++i)
                        if (has_neg(e.op(i))) return true;
                    return false;
                };
                if (has_neg(c)) {
                    // Normalize over a common denominator, then pull out the
                    // common factors structurally. A full GiNaC factor() on a
                    // large symbolic rational is very expensive (tens of
                    // seconds on an output impedance); the structural pass
                    // exposes the same (ro_M1 + ro_M4)-style factor for the
                    // parallel match without the polynomial factorization.
                    c = c.normal();
                    ex fc = factor_common_impl(c);
                    if (!fc.is_zero()) c = fc;
                }
                if (is_a<GiNaC::add>(c)) {
                    ex cc = 0;
                    for (size_t i = 0; i < c.nops(); ++i)
                        cc += to_parallel(c.op(i));
                    try { c = cc.normal(); } catch (const std::exception&) { c = cc; }
                } else {
                    c = to_parallel(c);
                }
                acc += c * GiNaC::pow(s, k);
            }
            return acc;
        };
        n = poly_par(n);
        d = poly_par(d);
        if (opts.prune) {
            n = prune_parallel(n, params, comp_db);
            d = prune_parallel(d, params, comp_db);
            // series reduction is per s-coefficient: the DC "1" term otherwise
            // blocks factoring the common C out of R1*C + R2*C.
            auto poly_series = [&](const ex& poly) -> ex {
                int deg = 0;
                try { deg = poly.has(s) ? poly.degree(s) : 0; } catch (...) { return poly; }
                if (deg < 0 || deg > 64) return poly;
                ex acc = 0;
                for (int k = 0; k <= deg; ++k) {
                    ex c = poly.coeff(s, k);
                    if (c.is_zero()) continue;
                    c = prune_series(c, params, comp_db);
                    acc += c * GiNaC::pow(s, k);
                }
                return acc;
            };
            n = poly_series(n);
            d = poly_series(d);
        }
    }

    // 4. higher-order term pruning (band ranking). Terms whose magnitude is
    //    far below the dominant one across the sweep are dropped here, but the
    //    pole/zero reduction itself happens later on the factored time
    //    constants (drop_far_factors), so a genuine pole 40 dB away survives.
    if (opts.prune) {
        ex np = n, dp = d;
        prune_poly(np, s, params, opts, pz_db, "numerator", R.dropped);
        prune_poly(dp, s, params, opts, pz_db, "denominator", R.dropped);
        if (!dp.expand().is_zero()) {
            n = np;
            d = dp;
        }
    }

    // 5. normalize the denominator again (the rewrite can reintroduce a scale)
    if (opts.normalize && !den_origin_pole) {
        ex c0 = d.coeff(s, 0);
        if (!c0.is_zero() && !c0.is_equal(ex(1))) {
            n = (n / c0).normal();
            d = (d / c0).normal();
        }
    }

    // 5b. Re-reduce the ratio so any common factor the pruning / parallel
    //     rewrite left behind cancels to 1. E.g. an output impedance
    //     R1*ro / (ro + s*R1*ro*Cds) has `ro` in both numerator and
    //     denominator; dividing both by ro yields the simplest form
    //     R1 / (1 + s*R1*Cds). The par() function is a held atom, so this
    //     reduction never expands R1||R2 back out. Reducing a rational ratio
    //     can pull the DC scale back into the denominator, so re-normalize
    //     straight after when normalization is on.
    {
        ex Hred = (n / d).normal();
        ex nr = Hred.numer().expand();
        ex dr = Hred.denom().expand();
        if (!nr.is_zero() && !dr.is_zero()) {
            n = nr;
            d = dr;
        }
        if (opts.normalize && !den_origin_pole) {
            ex c0 = d.coeff(s, 0);
            if (!c0.is_zero() && !c0.is_equal(ex(1))) {
                n = (n / c0).normal();
                d = (d / c0).normal();
            }
        }
    }

    // 5c. Pull common factors out of the numerator/denominator so the printed
    //     form is as compact as possible. Done AFTER the ratio reduction (so
    //     the reduction's .expand() doesn't immediately undo it): the whole-
    //     polynomial factor (x*a + x*b -> x*(a+b)) plus a per-s-coefficient
    //     factor (s*R1*ro*Cds + s*C1*R1*ro -> s*R1*ro*(Cds + C1)).
    //     Each s-coefficient also gets the structural gain reduction, so
    //     A/(GBW*(1 + A)) collapses to 1/GBW when A >> 1 (the "A/(A+1)" rule).
    auto simplify_coeffs = [&](const ex& poly) -> ex {
        int deg = 0;
        try { deg = poly.has(s) ? poly.degree(s) : 0; } catch (...) { return poly; }
        if (deg < 0 || deg > 64) return poly;
        ex acc = 0;
        for (int k = 0; k <= deg; ++k) {
            ex c = poly.coeff(s, k);
            if (c.is_zero()) continue;
            c = simplify_coeff(c, params, comp_db);
            acc += c * GiNaC::pow(s, k);
        }
        return acc;
    };
    if (opts.prune) {
        ex nf = factor_common_impl(n);
        ex df = factor_common_impl(d);
        if (!nf.is_zero()) n = nf;
        if (!df.is_zero()) d = df;
        n = factor_coeffs(n, s);
        d = factor_coeffs(d, s);
        n = simplify_coeffs(n);
        d = simplify_coeffs(d);
    }

    // 5d. Final parallel recovery, per s-coefficient, on the *unexpanded*
    //     coefficient. The passes above (ratio reduction, coefficient
    //     factoring) can reintroduce an expanded R1*R2/(R1+R2), so recover the
    //     held (R1||R2) atom once more here. This does NOT expand, so a grouped
    //     factor such as (C1 + Cds_M1)*R1 is left intact.
    if (opts.use_parallel) {
        auto recover_par = [&](const ex& poly) -> ex {
            int deg = 0;
            try { deg = poly.has(s) ? poly.degree(s) : 0; } catch (...) { return poly; }
            if (deg < 0 || deg > 64) return poly;
            ex acc = 0;
            for (int k = 0; k <= deg; ++k) {
                ex c = poly.coeff(s, k);
                if (c.is_zero()) continue;
                ex cp = is_a<GiNaC::add>(c)
                            ? [&] { ex t = 0;
                                    for (size_t i = 0; i < c.nops(); ++i)
                                        t += to_parallel(c.op(i));
                                    return t; }()
                            : to_parallel(c);
                acc += cp * GiNaC::pow(s, k);
            }
            return acc;
        };
        n = recover_par(n);
        d = recover_par(d);
    }

    R.num_poly = n;
    R.den_poly = d;

    // 6. pull out the overall gain K = n(0) so the factors normalize to 1
    ex K = n.coeff(s, 0);
    if (!K.is_equal(ex(1)) && !K.is_zero()) n = (n / K).normal();
    // Reduce the gain's own sums with the structural threshold: A/(A+1) with
    // A = 1e9 becomes 1, but A/(A+1) with A = 1 stays exact.
    if (opts.prune && !K.is_zero())
        K = simplify_gain(K, params, comp_db);
    // Fold a "one minus a small term" gain back into the denominator:
    //     A/(A + B)  ->  1/(1 + B/A)
    // which is the low-entropy form whenever B/A is the small quantity (a
    // supply-rejection ratio, a resistive divider, ...). `A/(A+B)` hides the
    // small term in a long numerator+denominator pair; `1/(1+B/A)` shows it
    // once, and the parallel rewrite below then turns B/A into R1||R2. Only
    // fold when the denominator is exactly the numerator plus *one* term, and
    // only when it prints shorter.
    if (opts.prune && !K.is_zero()) {
        ex kn = K.numer(), kd = K.denom();
        ex diff = (kd - kn).normal();
        if (!kn.is_zero() && !diff.is_zero() &&
            !GiNaC::is_a<GiNaC::add>(diff.expand())) {
            ex inner = to_parallel(GiNaC::factor((diff / kn).normal()));
            ex folded = (ex(1) / (ex(1) + inner)).normal();
            if (pretty(folded).size() < pretty(K).size()) K = folded;
        }
    }
    // Recover parallel structure in the gain too: -R1*R2*A/(A*(R1+R2)) is
    // -(R1||R2). This is what makes a TIA's gain read -(R1||R2) rather than
    // an expanded resistor ratio.
    if (opts.use_parallel && !K.is_zero()) K = to_parallel(K.normal());
    R.gain = K;

    // 7. origin factors. A denominator origin pole carries the numeric scale
    //    that was factored out (the C1 in 1/(s*C1)) so it prints as `s*C1`
    //    and the constant is never lost.
    if (s_zeros > 0)
        R.num_factors.push_back({GiNaC::pow(s, s_zeros),
                                 pretty_in_s(GiNaC::pow(s, s_zeros), s),
                                 true});
    if (s_poles > 0) {
        ex of = GiNaC::pow(s, s_poles) * origin_scale;
        R.den_factors.push_back({of, pretty_in_s(of, s), true});
    }

    // 8. factor extraction by time-constant matching (TTC style). The
    //    zero-value (open-circuit) time constants computed from the topology
    //    are the physically-correct R*C / L/R products, so they are tried
    //    first: this is what makes a pole read as its actual element (Cgs*R2,
    //    not a numerically-equal C1*R2).
    std::vector<Candidate> cands = build_tau_candidates(params);
    for (auto it = opts.octc.rbegin(); it != opts.octc.rend(); ++it) {
        if (it->tau_value > 0.0 && !it->tau.is_zero())
            cands.insert(cands.begin(),
                         {std::fabs(it->tau_value), it->tau});
    }
    ex dd = d, nn = n;
    bool any_numeric = false;
    peel_factors(dd, cands, params, s, R.den_factors, opts.approx_factor,
                 any_numeric);
    peel_factors(nn, cands, params, s, R.num_factors, opts.approx_factor,
                 any_numeric);
    R.numeric_factors = any_numeric;

    // 8b. drop poles/zeros that are more than 60 dB away in frequency. This is
    //     the pole/zero reduction, done on the time constants (factors) -- not
    //     by chopping terms out of the expanded polynomial, which would leave
    //     an inconsistent polynomial whose numeric re-factoring mis-attributes
    //     the surviving pole (Cgs*R2 -> C1*R2).
    if (opts.prune) {
        // Poles are judged against the reference (the dominant pole, or the
        // unity-gain bandwidth); zeros against the dominant *zero*, so a fast
        // zero survives when it is near the slowest zero. With the UGBW
        // reference both are judged against omega_ug.
        double pole_ref_tau = dominant_tau(R.den_factors, params, s);
        double zero_ref_tau = dominant_tau(R.num_factors, params, s);
        // A zero at DC with at least two poles is a band-pass: its upper
        // corner must survive, even out of band.
        bool bandpass = (s_zeros > 0 && d.degree(s) >= 2);
        if (opts.pole_ref == LowEntropyOptions::PoleRef::UgBw) {
            double wug = opts.ugbw_rads;
            if (!(wug > 0.0)) wug = ugbw_rads_of(R, params, s);
            if (wug > 0.0) pole_ref_tau = zero_ref_tau = 1.0 / wug;
        }
        // A constant numerator has no zero to reference: fall back to the pole
        // reference so the numerator is not kept wholesale.
        if (!(zero_ref_tau > 0.0)) zero_ref_tau = pole_ref_tau;
        // A pole/zero above the top of the sweep is outside the analysed band:
        // the in-band response never sees it, so it is dropped whatever the
        // threshold says. Without this a circuit whose corners all sit above
        // the sweep still carries every one of them, which is the opposite of a
        // low-entropy result.
        double band_tau = opts.band_hi_hz > 0.0
                              ? 1.0 / (2.0 * M_PI * opts.band_hi_hz)
                              : 0.0;
        drop_far_factors(R.den_factors, params, s, pole_ref_tau, pz_db, band_tau,
                         cands, opts.approx_factor, bandpass, "denominator",
                         R.dropped);
        drop_far_factors(R.num_factors, params, s, zero_ref_tau, pz_db, band_tau,
                         cands, opts.approx_factor, false, "numerator",
                         R.dropped);
        // One final parallel recovery on the actual gain and factors. The
        // earlier passes work per polynomial coefficient; a ratio of factored
        // subexpressions (e.g. a PSRR ratio) can still expose a reciprocal
        // parallel form such as (R1+R5)/(R1*R5) -> 1/(R1||R5).
        R.gain = to_parallel(R.gain);
        // pretty_in_s, not pretty: the final factor text must be ordered by
        // the power of s, not by whatever order GiNaC's normal()/to_parallel
        // happened to leave the add's operands in -- that internal order is
        // implementation-defined and differs between GiNaC builds (the native
        // and WebAssembly engines printed the same quadratic in different
        // term orders). pretty_in_s falls back to plain pretty() for s-free
        // factors, so parallel forms (R1||R5) and origin factors (s*C1) are
        // unaffected.
        for (auto& f : R.num_factors) {
            f.expr = to_parallel(f.expr);
            f.text = pretty_in_s(f.expr, s);
        }
        for (auto& f : R.den_factors) {
            f.expr = to_parallel(f.expr);
            f.text = pretty_in_s(f.expr, s);
        }
        // Rebuild the pruned polynomials from the kept factors so text_poly
        // stays consistent with the dropped (factored) text.
        ex den_poly = ex(1);
        for (const auto& f : R.den_factors)
            if (!f.origin) den_poly = den_poly * f.expr;
        R.den_poly = den_poly.expand();
        ex num_poly = R.gain;
        for (const auto& f : R.num_factors)
            if (!f.origin) num_poly = num_poly * f.expr;
        R.num_poly = num_poly.expand();
    }

    // 9. root tables
    roots_from_factors(R.den_factors, params, s, R.poles);
    roots_from_factors(R.num_factors, params, s, R.zeros);
    // List poles/zeros lowest corner frequency first (the origin, then
    // ascending omega), so a 1e6 pole sorts before a 1e8 pole.
    auto sort_roots = [](std::vector<Root>& v) {
        std::sort(v.begin(), v.end(), [](const Root& a, const Root& b) {
            return a.omega < b.omega;
        });
    };
    sort_roots(R.poles);
    sort_roots(R.zeros);

    // 9. display text (compound numerator/denominator get parentheses)
    std::string Kt = pretty(R.gain);
    std::string Nt = join_factors_pretty(R.num_factors);
    std::string Dt = join_factors_pretty(R.den_factors);
    std::string base;
    if (Kt == "1")
        base = wrap_compound(Nt);
    else if (Nt == "1")
        base = Kt;
    else
        base = Kt + "*" + wrap_compound(Nt);
    std::string den_txt = (Dt == "1") ? std::string() : wrap_compound(Dt);
    // A division at depth 0 (i.e. not inside parentheses).
    auto top_slash = [](const std::string& t) -> size_t {
        int depth = 0;
        for (size_t i = 0; i < t.size(); ++i) {
            if (t[i] == '(') ++depth;
            else if (t[i] == ')') { if (depth > 0) --depth; }
            else if (t[i] == '/' && depth == 0) return i;
        }
        return std::string::npos;
    };
    auto has_toplevel_sign = [](const std::string& t) {
        int depth = 0;
        for (size_t i = 0; i < t.size(); ++i) {
            if (t[i] == '(') ++depth;
            else if (t[i] == ')') { if (depth > 0) --depth; }
            else if ((t[i] == '+' || t[i] == '-') && depth == 0) return true;
        }
        return false;
    };
    const size_t sl = top_slash(Kt);
    if (!den_txt.empty() && sl != std::string::npos) {
        if (Nt == "1") {
            // A gain that is itself a reciprocal must not print as a fraction
            // of a fraction: "(1/A) / B" has to read as one fraction,
            // "1/(A*B)".
            std::string p = Kt.substr(0, sl);
            std::string q = Kt.substr(sl + 1);
            if (q.size() >= 2 && q.front() == '(' && q.back() == ')' &&
                !has_toplevel_sign(q.substr(1, q.size() - 2)))
                q = q.substr(1, q.size() - 2);
            R.text = p + "/(" + q + "*" + den_txt + ")";
        } else {
            // The gain is a fraction *and* the numerator carries its own
            // factors (typically an origin zero s). Those factors multiply the
            // gain's numerator, not its denominator: (A/B)*s/(...) -- not
            // A/(B*s*(...)).
            std::string gn = Kt.substr(0, sl);
            std::string gd = Kt.substr(sl + 1);
            if (gd.size() >= 2 && gd.front() == '(' && gd.back() == ')' &&
                !has_toplevel_sign(gd.substr(1, gd.size() - 2)))
                gd = gd.substr(1, gd.size() - 2);
            R.text = gn + "*" + wrap_compound(Nt) + "/(" + gd + "*" +
                     den_txt + ")";
        }
    } else {
        R.text = den_txt.empty() ? base : base + " / " + den_txt;
    }
    R.text_poly = pretty_ratio(R.num_poly, R.den_poly, s);

    // 10. LaTeX (factored form)
    R.latex = low_entropy_latex(R);
    return R;
}

} // namespace syms

