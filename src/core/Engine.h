#pragma once
#include "core/Netlist.h"
#include "core/Prune.h"
#include "core/Solver.h"
#include <ginac/ginac.h>

// CLN's As() macro corrupts wxWidgets' wxAny::As<T>(); undo it.
#ifdef As
#undef As
#endif

#include <memory>
#include <string>
#include <vector>

namespace syms {

// Numeric + symbolic gain/bandwidth report values. Computed once per result
// and shared between the text and LaTeX report formatters.
struct Metrics {
    std::string dc_db, dc_sym;
    std::string bw3, bw3_sym;
    std::string ugbw, ugbw_sym;
    std::string dc_ENVLP_latex, bw3_ENVLP_latex, ugbw_ENVLP_latex;
    bool has_pm = false;
    std::string pm, pm_sym, pm_ENVLP_latex;
};

struct AnalysisResult {
    std::string input_desc;   // "V1"
    std::string output_desc;  // "V(out)"
    // The name the result is presented under: "H(s)" for a transfer function,
    // but "V(out)", "Zin(s)", "Isc(out)", "PSRR", ... for the other cards. A
    // voltage is not a transfer function, so it must not print as H(s).
    std::string label = "H(s)";
    GiNaC::ex num_raw, den_raw;
    Pruned pruned;
    ParamTable params;
    PruneOptions opts;
    SweepSpec sweep;          // plotting / ranking sweep
    std::string report;       // full human-readable report (results panel)

    // Zero-value (open-circuit) time constants of the network, one per
    // reactive element. Reported to the engineer as tau_i = R_i*C_i (or L_i/R_i)
    // -- the whiteboard time constants. Their *sum* is exactly the
    // denominator's first-order coefficient.
    std::vector<TimeConstant> octc;

    // Loop-gain extras (present only for the return-ratio analysis): the
    // unity-gain frequency and phase margin, in numeric and symbolic form.
    bool has_pm = false;
    std::string ugf_hz;       // formatted unity-gain frequency
    double pm_deg = 0.0;
    std::string pm_sym;       // text form, e.g. "180 - atan(w_ug/w_p0) ..."
    std::string pm_ENVLP_latex; // LaTeX form

    // Noise extras (present only for the noise analysis): the output-referred
    // voltage noise density spectrum (Hz -> V/sqrt(Hz)).
    bool has_noise = false;
    std::vector<double> noise_f_hz;
    std::vector<double> noise_vout;   // V/sqrt(Hz)
    bool noise_input_is_current = false;
    // Symbolic (low-entropy) form of the output noise density: the per-source
    // sum with named transfers (text and LaTeX).
    std::string noise_ENVLP_text, noise_ENVLP_latex;

    // The text and LaTeX report formatters both need the same metrics. Cache
    // them on the result so the sweep is evaluated only once.
    mutable std::shared_ptr<const Metrics> metrics_cache;
    // Lazy cache of the normalized H(s) for mag_db_at/phase_deg_at: normal()
    // is a full gcd over the dense rational, and the plot/export callers
    // loop over hundreds of sweep points -- normalizing per point turned
    // seconds of plotting into minutes. Filled on first use; a copied result
    // simply refills it.
    mutable GiNaC::ex h_norm;
    mutable bool h_norm_valid = false;
};

// Throws std::runtime_error with a user-facing message.
AnalysisResult analyze(const Circuit& c, const AnalysisRequest& req);

// Numeric response of the *unpruned* transfer function.
double mag_db_at(const AnalysisResult& r, double omega);
double phase_deg_at(const AnalysisResult& r, double omega);

// Log-spaced frequencies in Hz (legacy helper).
std::vector<double> sweep_hz(double f0, double f1, int npoints);

// Frequencies in Hz for a SPICE-style sweep (decade / octave / linear).
std::vector<double> sweep_points(const SweepSpec& s);

std::string format_report(const AnalysisResult& r);
// LaTeX report for the poles/zeros (typeset form for the Math tab): the
// time-constant and factor expressions rendered with \cdot and \parallel,
// with the numeric corner frequency kept as plain \mathrm{} text.
std::string format_report_latex(const AnalysisResult& r);

} // namespace syms
