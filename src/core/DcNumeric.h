#pragma once
#include "core/Netlist.h"
#include "core/SpiceModel.h"

#include <map>
#include <string>
#include <vector>

namespace syms {

enum class MosRegion { Subthreshold, Triode, Saturation };
const char* mos_region_name(MosRegion r);

// One MOSFET evaluated at a bias. The same equations feed the DC solve and
// the transient Newton iteration; `region` is the region that produced the
// current/derivatives at this iterate.
struct MosEval {
    double id = 0.0;   // signed D->S current
    double gm = 0.0;   // dId/dVgs (signed)
    double gds = 0.0;  // dId/dVds (signed)
    bool saturated = true;
    double vov = 0.0;  // signed overdrive
    MosRegion region = MosRegion::Subthreshold;
};

MosEval eval_mos(const MosModel& m, double w, double l, double vgs,
                 double vds);

// A BJT's large-signal operating point: the exponential collector law
// Ic = Is*exp(Vbe/VT) with the base current Ib = Ic/BF. Voltages are
// magnitudes in the forward sense (Vbe > 0, Vce > 0); `go` is the output
// conductance 1/ro (0 = ideal). The saturation flag follows Vce: below
// ~Vbe-0.45 V the collector junction is forward-biased enough to matter.
struct BjtEval {
    double ic = 0.0, gm = 0.0, gds = 0.0, gpi = 0.0;
    double vbe = 0.0, vce = 0.0;
    bool saturated = false;
};
BjtEval eval_bjt(double vbe, double vce, double isat, double beta, double go);

// One MOSFET's numeric operating point from the DC solve.
struct MosOpPoint {
    std::string ref;
    double vgs = 0.0, vds = 0.0, vov = 0.0, id = 0.0;
    double gm = 0.0, gds = 0.0;   // small-signal transconductance / output cond.
    bool saturated = false;
    bool in_triode = false;
    MosRegion region = MosRegion::Subthreshold;
};

// One BJT's numeric operating point: forward magnitudes (Vbe, Vce) and the
// resulting currents. `ib` is the base current (Ic/BF).
struct BjtOpPoint {
    std::string ref;
    double vbe = 0.0, vce = 0.0;
    double ic = 0.0, ib = 0.0;
    bool saturated = false;
};

struct NumericDcResult {
    std::map<std::string, double> node_v;   // node -> volts
    // Voltage-source and inductor branch currents, ref -> amps. These are the
    // initial state for a transient run.
    std::map<std::string, double> branch_i;
    std::vector<MosOpPoint> mos;            // one per MOSFET, circuit order
    std::vector<BjtOpPoint> bjt;            // one per BJT, circuit order
    bool ok = false;
    std::string error;                      // set when !ok
};

// BJT large-signal defaults for the numeric solve: the IS/BF a component
// uses when it carries no explicit IS/BF of its own. The historical engine
// defaults (1e-15 A, beta 100) apply when no pointer is given.
struct BjtDefaults {
    double is_n = 1e-15, bf_n = 100.0;
    double is_p = 1e-15, bf_p = 100.0;
};

// Solve the large-signal DC operating point numerically with Newton iteration.
// Every independent source uses its DC value; capacitors open, inductors short.
// Each MOSFET uses the given level-1/-3 model with its per-device W/L. `vdd` is
// the supply voltage for a VDD rail (a DC-analysis setting, not a symbol value).
// `bjt` overrides the IS/BF defaults for components without explicit ones.
// Throws nothing -- errors are reported in the result.
NumericDcResult solve_dc_numeric(const Circuit& c, const MosModel& nmos_model,
                                 const MosModel& pmos_model, double vdd = 5.0,
                                 const BjtDefaults* bjt = nullptr);

struct TransientOptions {
    double t_step = 1e-6;
    double t_stop = 1e-3;
    double t_start = 0.0;
};

struct TransientPoint {
    double t = 0.0;
    std::map<std::string, double> node_v;
    std::map<std::string, double> branch_i;
    std::map<std::string, MosRegion> mos_region;
};

struct TransientResult {
    bool ok = false;
    std::string error;
    std::vector<TransientPoint> points;
};

// A STEP source's ideal edge. Used by the transient report to put the left and
// right limits at the edge into the plotted waveform; the fixed-step solver
// only has samples on its uniform grid.
struct SourceStep {
    bool is_step = false;
    double delay = 0.0;
    double before = 0.0;
    double after = 0.0;
};
struct SourceSine {
    bool is_sine = false;
    double offset = 0.0;
    double amplitude = 0.0;
    double freq = 0.0;
    double delay = 0.0;
    double theta = 0.0;
};
struct SourceTiming {
    bool has_period = false;
    double period = 0.0;
};
SourceStep transient_step_info(const Component& c);
SourceSine transient_sine_info(const Component& c);
SourceTiming transient_source_timing(const Component& c);
double transient_source_value(const Component& c, double t, double t_stop);

// Fixed-step backward-Euler transient solve. The DC operating point at t=0
// supplies the capacitor voltages and inductor currents; each time step then
// performs a Newton solve using the same region-aware MOSFET equations as the
// DC solver. Source waveforms are read from an independent source's value_text
// and may be PULSE(...), SIN(...), PWL(...), DC <value>, or a plain number.
TransientResult solve_transient_numeric(const Circuit& c,
                                        const MosModel& nmos_model,
                                        const MosModel& pmos_model, double vdd,
                                        const TransientOptions& options);

} // namespace syms
