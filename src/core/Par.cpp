#include "core/Par.h"
#include "core/ParamTable.h"

#include <algorithm>
#include <functional>
#include <sstream>

namespace syms {

using GiNaC::ex;
using GiNaC::is_a;
using GiNaC::numeric;

namespace {

DECLARE_FUNCTION_2P(par)
DECLARE_FUNCTION_2P(ser)

// Split `e` into a numeric coefficient and a residual: e == coeff * rest.
// A bare symbol -> (1, sym); 2*R1 -> (2, R1); R1/R2 -> (1, R1/R2). This is
// used to fold combinations of *proportional* operands (same symbol, different
// coefficients), which is exactly what a "copy of" produces: with R2 = R3 = R1
// the series group is (R1+R1) and the parallel partner reads R1||(R1+R1).
void prop_split(const ex& e, numeric& coeff, ex& rest) {
    coeff = numeric(1);
    rest = e;
    if (is_a<numeric>(e)) {
        coeff = GiNaC::ex_to<numeric>(e);
        rest = ex(1);
        return;
    }
    if (is_a<GiNaC::mul>(e)) {
        numeric c(1);
        ex r = 1;
        for (size_t i = 0; i < e.nops(); ++i) {
            const ex& f = e.op(i);
            if (is_a<numeric>(f))
                c *= GiNaC::ex_to<numeric>(f);
            else
                r *= f;
        }
        coeff = c;
        rest = r;
    }
}

// If `a` and `b` are numerical multiples of the same atom, combine them
// exactly: series (a sum) gives (ca+cb)*rest, parallel gives
// ca*cb/(ca+cb)*rest. Returns false when the operands are unrelated, or when
// `rest` is itself a sum (kept verbatim so the drawn order survives).
bool prop_combine(const ex& a, const ex& b, bool series, ex& out) {
    numeric ca(1), cb(1);
    ex ra, rb;
    prop_split(a, ca, ra);
    prop_split(b, cb, rb);
    if (!ra.is_equal(rb)) return false;
    if (is_a<GiNaC::add>(ra)) return false; // don't rewrite drawn sums
    if (ra.is_equal(ex(1))) return false;   // purely numeric: handled above
    if (series) {
        numeric s = ca + cb;
        if (s.is_zero()) return false;
        out = s.is_equal(numeric(1)) ? ra : ex(s) * ra;
    } else {
        numeric den = ca + cb;
        if (den.is_zero()) return false;
        out = ex(ca * cb / den) * ra;
    }
    out = out.normal();
    return true;
}

// ser_eval: a *held sum*. A series combination of two same-class passives is
// printed and kept as (a+b) -- never expanded -- so that a parallel partner can
// bind to it as one operand (R1||(R2+R3)). Folds to a number when both
// arguments are numeric, and to a scaled atom when they are proportional
// (ser(R1,R1) -> 2*R1, i.e. a "copy of" series). Unlike par(), the operand
// order is preserved for unrelated operands so the sum reads in the order the
// user drew the chain (R2+R3, not R3+R2).
ex ser_eval(const ex& a, const ex& b) {
    if (is_a<numeric>(a) && is_a<numeric>(b)) return a + b;
    ex out;
    if (prop_combine(a, b, true, out)) return out;
    return ser(a, b).hold();
}

ex ser_evalf(const ex& a, const ex& b) {
    ex va = a.evalf(), vb = b.evalf();
    if (is_a<numeric>(va) && is_a<numeric>(vb)) return va + vb;
    ex out;
    if (prop_combine(va, vb, true, out)) return out;
    return ser(va, vb).hold();
}

// The plain printer prints the held sum with its parentheses; the LaTeX printer
// likewise, so `R1||(R3+R2)` is unambiguous in both views.
void ser_print(const ex& a, const ex& b, const GiNaC::print_context& c) {
    c.s << "(";
    a.print(c);
    c.s << "+";
    b.print(c);
    c.s << ")";
}

void ser_print_latex(const ex& a, const ex& b, const GiNaC::print_context& c) {
    c.s << "\\left(";
    a.print(c);
    c.s << "+";
    b.print(c);
    c.s << "\\right)";
}

// par_eval: fold when both arguments are numeric (or equal), otherwise stay
// symbolic so that R1||R2 survives into the output. The arguments are
// canonicalised (ordered) so that par(a,b) and par(b,a) are the *same* held
// atom: this matters both for display consistency and for expression
// comparison (e.g. grouping noise sources that share a transfer).
ex par_eval(const ex& a, const ex& b) {
    if (a.is_equal(b)) return a / 2;
    if (is_a<numeric>(a) && is_a<numeric>(b)) {
        numeric na = GiNaC::ex_to<numeric>(a), nb = GiNaC::ex_to<numeric>(b);
        if (na.is_zero() || nb.is_zero()) return ex(0);
        return (a * b) / (a + b);
    }
    // Proportional operands collapse exactly: par(R1, 2*R1) = 2/3*R1. This is
    // how a "copy of" chain reduces -- with R2 = R3 = R1 the series group is
    // already ser(R1,R1) = 2*R1, so the partner reads par(R1, 2*R1) = 2/3*R1.
    ex pc;
    if (prop_combine(a, b, false, pc)) return pc;
    // Order the two arguments by GiNaC's canonical comparison so the atom is
    // commutative. compare() is the ordering GiNaC itself uses for sums.
    if (a.compare(b) > 0) return par(b, a).hold();
    return par(a, b).hold();
}

ex par_evalf(const ex& a, const ex& b) {
    ex va = a.evalf(), vb = b.evalf();
    if (is_a<numeric>(va) && is_a<numeric>(vb)) return (va * vb) / (va + vb);
    ex out;
    if (prop_combine(va, vb, false, out)) return out;
    return par(va, vb).hold();
}

void par_print(const ex& a, const ex& b, const GiNaC::print_context& c) {
    // Parenthesise an operand that is itself a sum: `R1||R3+R2` reads as
    // `(R1||R3)+R2`, so a held series group like R2+R3 must print as
    // `R1||(R3+R2)`.
    auto op_pr = [&](const ex& o) {
        if (is_a<GiNaC::add>(o)) {
            c.s << "(";
            o.print(c);
            c.s << ")";
        } else {
            o.print(c);
        }
    };
    c.s << "(";
    op_pr(a);
    c.s << "||";
    op_pr(b);
    c.s << ")";
}

// LaTeX form of the parallel operator. The parentheses matter: a bare
// `a\parallel b` sitting inside a product like `Cgd_M1 R1\parallel ro_M1 s`
// reads ambiguously (is it (R1∥ro_M1), or Cgd_M1·R1 ∥ ro_M1·s?). The
// plain-text printer has always parenthesised (`(R1||ro_M1)`); the LaTeX
// printer must do the same so the two views agree. A sum operand is also
// wrapped, so `R1\parallel (R3+R2)` does not read as `(R1\parallel R3)+R2`.
void par_print_latex(const ex& a, const ex& b, const GiNaC::print_context& c) {
    auto op_pr = [&](const ex& o) {
        if (is_a<GiNaC::add>(o)) {
            c.s << "\\left(";
            o.print(c);
            c.s << "\\right)";
        } else {
            o.print(c);
        }
    };
    c.s << "\\left(";
    op_pr(a);
    c.s << "\\parallel ";
    op_pr(b);
    c.s << "\\right)";
}

// ---------------------------------------------------------------------------
// Pattern extraction:  k * a * b / (a + b)  ->  k * par(a, b)
// ---------------------------------------------------------------------------
// Given a product's numerator factor list and denominator factors, return
// par(a,b) when some additive denominator factor (a+b) has both its operands
// present among the numerator factors: k*a*b/[(a+b)*rest] -> k*par(a,b)/rest.
// The `rest` handles the common case where the a+b sits inside a larger
// product such as (R1+R2)*(1+A) (a TIA's closed-loop pole).
//
// NOTE: this only ever fires on an atom that is *already* split; the primary
// low-entropy guarantee is that a series group is formed and held upstream (at
// the MNA stamp), so a parallel partner like R1 combines with (R2+R3) and is
// never expanded in the first place.
bool extract_from_product(const ex& prod, ex& out_gain) {
    // collect multiplicative factors (flattening)
    std::vector<ex> nums, dens;
    ex lead = ex(1);
    std::function<void(const ex&)> walk = [&](const ex& f) {
        if (is_a<GiNaC::mul>(f)) {
            for (size_t i = 0; i < f.nops(); ++i) walk(f.op(i));
            return;
        }
        if (is_a<GiNaC::power>(f)) {
            const ex& base = f.op(0);
            const ex& xp = f.op(1);
            if (is_a<numeric>(xp)) {
                numeric xn = GiNaC::ex_to<numeric>(xp);
                if (xn.is_negative()) {
                    // Flatten the denominator's own product so an additive
                    // factor nested inside it is examined directly: a
                    // denominator such as gm_M4*gm_M1*(ro_M1+ro_M4) is one
                    // `mul`, and without this its (ro_M1+ro_M4) pair is unseen.
                    if (is_a<GiNaC::mul>(base))
                        for (size_t i = 0; i < base.nops(); ++i)
                            dens.push_back(GiNaC::pow(base.op(i), -xp));
                    else
                        dens.push_back(GiNaC::pow(base, -xp));
                    return;
                }
                // A positive integer power in the numerator (ro_M4^2) must be
                // split into its repeated factors, or a parallel partner like
                // ro_M4 is not seen among the numerator's factors.
                if (xn.is_integer()) {
                    long kk = 0;
                    try { kk = xn.to_long(); } catch (...) { kk = 0; }
                    if (kk >= 2 && kk <= 32) {
                        for (long j = 0; j < kk; ++j) nums.push_back(base);
                        return;
                    }
                }
            }
        }
        if (is_a<numeric>(f)) {
            lead = lead * f;
            return;
        }
        nums.push_back(f);
    };
    walk(prod);

    // Try each additive denominator factor for a parallel match. The factor
    // may have more than two terms, in which case we split it into a two-way
    // partition and accept when BOTH halves appear literally as numerator
    // factors: R1*(R2+R3)/(R1+R2+R3) -> R1||(R2+R3). (A 2-term factor is the
    // m==2 case of the same loop.)
    for (size_t di = 0; di < dens.size(); ++di) {
        const ex& den = dens[di];
        if (!is_a<GiNaC::add>(den)) continue;
        int m = int(den.nops());
        if (m < 2 || m > 12) continue;
        for (int mask = 1; mask < (1 << m) - 1; ++mask) {
            ex a = 0, b = 0;
            for (int i = 0; i < m; ++i) {
                if (mask & (1 << i)) a += den.op(i);
                else b += den.op(i);
            }
            auto has = [&](const ex& want) {
                for (const ex& n : nums)
                    if (n.is_equal(want)) return true;
                return false;
            };
            if (!has(a) || !has(b)) continue;
            // remove one a and one b from the numerator factors
            ex rest = lead;
            bool ra = false, rb = false;
            for (const ex& n : nums) {
                if (!ra && n.is_equal(a)) { ra = true; continue; }
                if (!rb && n.is_equal(b)) { rb = true; continue; }
                rest = rest * n;
            }
            ex out = rest * par(a, b);
            for (size_t dj = 0; dj < dens.size(); ++dj)
                if (dj != di) out = out / dens[dj];
            out_gain = out.normal();
            return true;
        }
    }

    // Three components in parallel: a*b*c/(a*b + b*c + c*a) -> par(a, par(b,c)).
    // The two-way loop above cannot see this -- neither half of the denominator
    // is a numerator factor (each half is a sum of two products) -- yet the
    // whole thing is three parallel components, which is exactly a
    // single-stage amplifier's gain gm*(ro1 || ro2 || RL). Accept only when the
    // denominator is *precisely* the three pairwise products of three numerator
    // factors.
    for (size_t di = 0; di < dens.size(); ++di) {
        const ex& den = dens[di];
        if (!is_a<GiNaC::add>(den) || den.nops() != 3) continue;
        const int nn = int(nums.size());
        for (int i = 0; i < nn; ++i) {
            for (int j = i + 1; j < nn; ++j) {
                for (int k = j + 1; k < nn; ++k) {
                    const ex a = nums[i], b = nums[j], c = nums[k];
                    const ex want[3] = {(a * b).expand(), (b * c).expand(),
                                        (c * a).expand()};
                    ex got[3] = {den.op(0).expand(), den.op(1).expand(),
                                 den.op(2).expand()};
                    bool used[3] = {false, false, false};
                    bool ok = true;
                    for (int t = 0; t < 3 && ok; ++t) {
                        bool found = false;
                        for (int s = 0; s < 3; ++s)
                            if (!used[s] && got[s].is_equal(want[t])) {
                                used[s] = true;
                                found = true;
                                break;
                            }
                        if (!found) ok = false;
                    }
                    if (!ok) continue;
                    ex rest = lead;
                    for (int s = 0; s < nn; ++s)
                        if (s != i && s != j && s != k) rest = rest * nums[s];
                    ex out = rest * par(a, par(b, c));
                    for (size_t dj = 0; dj < dens.size(); ++dj)
                        if (dj != di) out = out / dens[dj];
                    out_gain = out.normal();
                    return true;
                }
            }
        }
    }

    // Reciprocal parallel: (a + b)/(a*b*rest) -> 1/(rest*par(a,b)). A gain such
    // as (ro_M1 + ro_M4)/(gm_M1*ro_M1*ro_M4) is 1/(gm_M1*par(ro_M1,ro_M4)) --
    // the output-resistance term of a single-stage amplifier. Without this the
    // whole sum stays expanded in the numerator (the pattern the two-way
    // product loop cannot see, because here the *sum* is a numerator factor and
    // its two operands are denominator factors).
    for (size_t ni = 0; ni < nums.size(); ++ni) {
        const ex& s = nums[ni];
        if (!is_a<GiNaC::add>(s) || s.nops() != 2) continue;
        const ex a = s.op(0), b = s.op(1);
        int ia = -1, ib = -1;
        for (size_t dd = 0; dd < dens.size(); ++dd) {
            if (ia < 0 && dens[dd].is_equal(a)) { ia = int(dd); continue; }
            if (ib < 0 && dens[dd].is_equal(b)) { ib = int(dd); continue; }
        }
        if (ia < 0 || ib < 0) continue;
        ex num_rest = lead;
        for (size_t k = 0; k < nums.size(); ++k)
            if (k != ni) num_rest = num_rest * nums[k];
        ex den_rest = ex(1);
        for (size_t dd = 0; dd < dens.size(); ++dd)
            if (int(dd) != ia && int(dd) != ib) den_rest = den_rest * dens[dd];
        out_gain = (num_rest / (den_rest * par(a, b))).normal();
        return true;
    }
    return false;
}

ex rewrite(const ex& e) {
    if (is_parallel(e)) return e;

    if (is_a<GiNaC::mul>(e)) {
        // recurse into factors, then try to pull a parallel factor out
        GiNaC::exvector ops;
        for (size_t i = 0; i < e.nops(); ++i) ops.push_back(rewrite(e.op(i)));
        ex prod = ex(GiNaC::mul(ops)).normal();
        ex gain;
        if (extract_from_product(prod, gain)) return rewrite(gain);
        return prod;
    }
    if (is_a<GiNaC::add>(e)) {
        GiNaC::exvector ops;
        for (size_t i = 0; i < e.nops(); ++i) ops.push_back(rewrite(e.op(i)));
        return GiNaC::add(ops);
    }
    if (is_a<GiNaC::power>(e)) {
        ex b = rewrite(e.op(0));
        return GiNaC::pow(b, e.op(1));
    }
    return e;
}

} // namespace

REGISTER_FUNCTION(par, eval_func(par_eval)
                           .evalf_func(par_evalf)
                           .print_func<GiNaC::print_context>(par_print)
                           .print_func<GiNaC::print_latex>(par_print_latex)
                           .latex_name("\\parallel"));

REGISTER_FUNCTION(ser, eval_func(ser_eval)
                           .evalf_func(ser_evalf)
                           .print_func<GiNaC::print_context>(ser_print)
                           .print_func<GiNaC::print_latex>(ser_print_latex)
                           .latex_name("+"));

GiNaC::ex par_ex(const ex& a, const ex& b) { return par(a, b); }

GiNaC::ex ser_ex(const ex& a, const ex& b) { return ser(a, b); }

bool is_parallel(const ex& e) {
    return is_a<GiNaC::function>(e) &&
           GiNaC::ex_to<GiNaC::function>(e).get_name() == "par";
}

bool is_series(const ex& e) {
    return is_a<GiNaC::function>(e) &&
           GiNaC::ex_to<GiNaC::function>(e).get_name() == "ser";
}

std::vector<ex> series_args(const ex& e) {
    std::vector<ex> out;
    if (!is_series(e)) return out;
    for (size_t i = 0; i < e.nops(); ++i) out.push_back(e.op(i));
    return out;
}

ex make_series(const std::vector<ex>& args) {
    if (args.empty()) return ex(0);
    if (args.size() == 1) return args[0];
    ex acc = args[0];
    for (size_t i = 1; i < args.size(); ++i) acc = ser_ex(acc, args[i]);
    return acc;
}

std::vector<ex> parallel_args(const ex& e) {
    std::vector<ex> out;
    if (!is_parallel(e)) return out;
    for (size_t i = 0; i < e.nops(); ++i) out.push_back(e.op(i));
    return out;
}

ex make_parallel(const std::vector<ex>& args) {
    if (args.empty()) return ex(0);
    if (args.size() == 1) return args[0];
    ex acc = args[0];
    for (size_t i = 1; i < args.size(); ++i) acc = par_ex(acc, args[i]);
    return acc;
}

ex to_parallel(const ex& e) { return rewrite(e); }

// Numerical value of a parallel expression, substituting the estimates given
// by the ParamTable.
double par_value(const ex& e, const ParamTable& pt) {
    if (is_parallel(e)) {
        std::vector<ex> a = parallel_args(e);
        if (a.size() != 2) return 0.0;
        double x = par_value(a[0], pt), y = par_value(a[1], pt);
        if (x == 0.0 || y == 0.0) return 0.0;
        return x * y / (x + y);
    }
    ex v = pt.eval_real(e);
    if (is_a<numeric>(v)) return GiNaC::ex_to<numeric>(v).to_double();
    return 0.0;
}

} // namespace syms
