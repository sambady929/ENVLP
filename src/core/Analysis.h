#pragma once
#include "core/DcNumeric.h"
#include "core/Engine.h"
#include "core/Netlist.h"
#include "core/Solver.h"
#include "core/SpiceModel.h"

#include <ginac/ginac.h>

// CLN's As() macro corrupts wxWidgets' wxAny::As<T>(); undo it.
#ifdef As
#undef As
#endif

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace syms {

// Which analysis card to run.
enum class AnalysisKind {
    TransferFunction, // H(s) = Vout/Vin (or Iout/Iin): the s-domain TF
    AC,               // AC node voltage / branch current (small-signal)
    DC,               // DC node voltages / branch currents
    PSRR,             // PSR = H(VDD->out); PSRR = H(Vin->out)/H(VDD->out)
    LoopGain,         // return ratio T(s) by nullor substitution
    ShortCircuitCurrent, // current when the node is shorted to gnd via 0 V
    InputImpedance,   // Zin seen by the input source
    OutputImpedance,  // Zout seen at the output node
    Noise,            // input/output referred noise
    Differential,     // Adm / Acm / CMRR from a differential input port
    Transient,        // time-domain waveform (numeric)
};

struct AnalysisSpec {
    AnalysisKind kind = AnalysisKind::TransferFunction;
    std::string input_ref;   // excitation source (Vin)
    std::string output;      // "V(node)", "I(ref)", or a port such as "V(a)-V(b)"
    // Differential input port (Differential only): the two nodes the input is
    // applied across. A differential drive puts +1 on `input_port_p` and -1 on
    // `input_port_n`.
    std::string input_port_p;
    std::string input_port_n;
    std::string probe_ref;   // reference element for loop gain
    double f0_hz = 1e3;      // legacy tuning frequency (kept for compatibility)
    // Pruning thresholds as *ratios* (10 = "10x and above" = 20 dB).
    // component_threshold_ratio: collapse series/parallel component pairs
    //   (a 10k in parallel with a 1k collapses to the 1k at 10x).
    // pole_zero_threshold_ratio: drop poles/zeros beyond this multiple of the
    //   reference frequency.
    double component_threshold_ratio = 10.0;
    double pole_zero_threshold_ratio = 1000.0;
    // Deprecated dB mirrors (kept for the .scx round-trip / old callers).
    double threshold_db = 20.0;
    double pole_zero_threshold_db = 60.0;
    // Pole/zero reference: the dominant pole/zero, or the unity-gain bandwidth.
    enum class PoleRef { Dominant, UgBw };
    PoleRef pole_ref = PoleRef::Dominant;
    bool global_ref = false;
    bool prune = true;
    bool use_parallel = true;
    bool approx_factor = true; // numeric factoring when exact factoring fails
    bool normalize = true; // normalize denominator DC term to 1 (TFs only)

    // Standard SPICE-style frequency sweep: start/stop, interval type
    // (decade / octave / linear) and points per interval. Used for the plots
    // and for term ranking.
    SweepSpec sweep;

    // Process values for the large-signal DC model (Vth, Is), set from the
    // toolbar's DC settings dialog. Continuous values, not the component
    // editor's fixed steps.
    TechParams tech;

    // DC model selection for MOSFETs.
    enum class MosDc { SquareLaw, GmOverId } mos_dc = MosDc::SquareLaw;

    // Numeric transient controls.
    double t_step = 1e-6;
    double t_stop = 1e-3;
    double t_start = 0.0;

    // "Bias devices from the DC operating point": seed the small-signal
    // gm/ro (and Cgs when the selected model carries the oxide data) from a
    // numeric DC solve, respecting each component's parameter switches. Off
    // by default; the square-law gm seeding keeps its older automatic
    // behaviour regardless of this flag.
    bool bias_from_dc = false;

    // BJT large-signal defaults for components that carry no explicit
    // IS/BF -- set from the selected bundled technology (the engine's
    // historical defaults are 1e-15 A / 100).
    BjtDefaults bjt;

    // The bundled model cards behind the technology selection, when the
    // caller selected one: bias_from_dc reads tox/cgso from these to build
    // the DC-derived Cgs.
    MosModel lib_nmos, lib_pmos;
    bool has_lib_models = false;
};

struct CardResult {
    AnalysisKind kind = AnalysisKind::TransferFunction;
    std::string title;
    std::string summary; // one-line description of the result
    std::string text;    // low-entropy form (or DC value)
    std::string latex;   // LaTeX
    std::string report;  // full multi-line report
    std::string latex_report; // LaTeX report for the Math tab (poles/zeros)
    // only meaningful for transfer-like analyses
    bool has_transfer = false;
    AnalysisResult transfer;
    // Numeric transient waveform (one saved expression).
    bool has_time = false;
    std::string time_label;
    std::vector<double> time;
    std::vector<double> time_values;
    std::vector<std::pair<std::string, std::string>> values; // name -> expr
    // Small-signal parameter overrides extracted from a numeric DC operating
    // point (Mode 3 with the override checkbox): ref -> {param -> value}. A
    // caller running several cards back-to-back applies these to the circuit
    // before the following cards, so later symbolic analyses reflect the real
    // bias (e.g. a device's Cds shrinks and gets pruned by the threshold rule).
    std::map<std::string, std::map<std::string, double>> ss_overrides;
};

// Runs one analysis card. Throws std::runtime_error on user-facing errors.
CardResult run_analysis(const Circuit& c, const AnalysisSpec& spec);

// Convenience wrappers (also used by tests).
CardResult analyze_dc(const Circuit& c, const AnalysisSpec& spec);
CardResult analyze_ac(const Circuit& c, const AnalysisSpec& spec);
CardResult analyze_tf(const Circuit& c, const AnalysisSpec& spec);
CardResult analyze_psrr(const Circuit& c, const AnalysisSpec& spec);
CardResult analyze_loop_gain(const Circuit& c, const AnalysisSpec& spec);
CardResult analyze_short_circuit(const Circuit& c, const AnalysisSpec& spec);
CardResult analyze_zin(const Circuit& c, const AnalysisSpec& spec);
CardResult analyze_zout(const Circuit& c, const AnalysisSpec& spec);
CardResult analyze_noise(const Circuit& c, const AnalysisSpec& spec);
CardResult analyze_transient(const Circuit& c, const AnalysisSpec& spec);

} // namespace syms
