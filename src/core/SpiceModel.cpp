#include "core/SpiceModel.h"
#include "core/Eng.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <regex>
#include <sstream>

namespace syms {

namespace {

std::string lower(std::string s) {
    for (char& c : s) c = char(std::tolower((unsigned char)c));
    return s;
}

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

// Read a numeric value that may carry a SPICE scale suffix (e.g. "1.8u",
// "3.3p", "0.5", "1e-7"). SPICE also allows trailing unit letters which we
// strip. Returns false when the token is not numeric.
bool spice_number(const std::string& tok, double& out) {
    std::string t = trim(tok);
    if (t.empty()) return false;
    // strip a trailing non-suffix unit like "V", "F" beyond the first letter
    // group; eng::parse_value already tolerates a leading number + suffix.
    return eng::parse_value(t, out);
}

// PDK model cards often quote an expression instead of a number, e.g.
// is = '4.5584e-018*dkisnpn1x1 + ...mismatch...'. The nominal value is the
// leading number; everything after is corner/mismatch scaling we ignore.
double spice_leading_number(const std::string& tok) {
    std::string t = trim(tok);
    if (!t.empty() && (t.front() == '\'' || t.front() == '"')) {
        const char q = t.front();
        const size_t end = t.find(q, 1);
        t = end == std::string::npos ? t.substr(1) : t.substr(1, end - 1);
    }
    size_t i = 0;
    if (i < t.size() && (t[i] == '+' || t[i] == '-')) ++i;
    const size_t start = i;
    while (i < t.size() && (std::isdigit((unsigned char)t[i]) || t[i] == '.' ||
                            t[i] == 'e' || t[i] == 'E' ||
                            ((t[i] == '+' || t[i] == '-') && i > start &&
                             (t[i - 1] == 'e' || t[i - 1] == 'E'))))
        ++i;
    double v = 0.0;
    return eng::parse_value(t.substr(0, i), v) ? v : 0.0;
}

} // namespace

std::vector<MosModel> parse_spice_models_text(const std::string& text,
                                              std::string& err,
                                              std::vector<BjtModel>* bjts) {
    err.clear();
    std::vector<MosModel> out;
    std::istringstream f(text);
    // Join continuation lines ('+') into logical cards.
    std::vector<std::string> cards;
    std::string line;
    while (std::getline(f, line)) {
        std::string t = trim(line);
        if (t.empty()) continue;
        if (t[0] == '*') continue; // comment
        if (t[0] == '+') {
            if (!cards.empty()) cards.back() += " " + trim(t.substr(1));
            continue;
        }
        cards.push_back(t);
    }
    for (const auto& card0 : cards) {
        // "key = value" (spaced) is how PDK cards are written; the tokenizer
        // below only understands the attached form, so close the spaces
        // around '=' first. Without this, "is = 1e-15" parses the '=' as the
        // value and every real card's parameters land on their defaults.
        std::string card =
            std::regex_replace(card0, std::regex("\\s+=\\s*"), "=");
        std::istringstream ss(card);
        std::string kw;
        ss >> kw;
        if (lower(kw) != ".model") continue;
        MosModel m;
        ss >> m.name;
        std::string type;
        ss >> type;
        std::string tl = lower(type);
        const bool is_bjt = (tl == "npn" || tl == "pnp");
        BjtModel bm;
        if (is_bjt) {
            bm.name = m.name;
            bm.pnp = (tl == "pnp");
        } else if (tl == "pmos") m.pmos = true;
        else if (tl == "nmos") m.pmos = false;
        else continue; // not a MOSFET/BJT model
        // key=value pairs (possibly key = value with spaces)
        std::string key;
        bool vto_set = false, kp_set = false, gamma_set = false, eta_set = false;
        // BSIM (level >= 8) parameters, mapped to the closest level-1/3
        // counterparts below. A BSIM card has no KP: the transconductance
        // coefficient is reconstructed from the mobility and the oxide,
        // kp ~= |U0| * eps0*epsrox / Tox, which is the square-law reading of
        // the same physics (U0 in cm^2/V/s -> m^2/V/s).
        double b_vth0 = 0.0, b_u0 = 0.0, b_tox = 0.0, b_eta0 = 0.0, b_k1 = 0.0;
        bool has_vth0 = false, has_u0 = false, has_tox = false,
             has_eta0 = false, has_k1 = false;
        while (ss >> key) {
            std::string val;
            if (key.find('=') != std::string::npos) {
                size_t eq = key.find('=');
                if (eq + 1 < key.size()) {
                    val = key.substr(eq + 1); // value was attached
                } else {
                    ss >> val;
                }
                key = key.substr(0, eq);
            } else {
                ss >> val; // "-- value" form
            }
            std::string k = lower(key);
            double v = 0.0;
            const bool num = spice_number(val, v);
            if (k == "level") { m.level = num ? int(v) : 1; }
            else if (k == "vto" || k == "vt0") { if (num) { m.vto = v; vto_set = true; } }
            else if (k == "kp") { if (num) { m.kp = v; kp_set = true; } }
            else if (k == "lambda") { if (num) m.lambda = v; }
            else if (k == "gamma") { if (num) { m.gamma = v; gamma_set = true; } }
            else if (k == "phi") { if (num) m.phi = v; }
            else if (k == "theta") { if (num) m.theta = v; }
            else if (k == "eta") { if (num) { m.eta = v; eta_set = true; } }
            else if (k == "vmax") { if (num) m.vmax = v; }
            else if (k == "cgso") { if (num) m.cgso = v; }
            else if (k == "cgdo") { if (num) m.cgdo = v; }
            else if (k == "cj") { if (num) m.cj = v; }
            else if (k == "cjsw") { if (num) m.cjsw = v; }
            else if (k == "tox") { if (num) m.tox = v; }
            // BSIM parameter names (any level >= 8 card collects these).
            else if (k == "vth0") { if (num) { b_vth0 = v; has_vth0 = true; } }
            else if (k == "u0") { if (num) { b_u0 = v; has_u0 = true; } }
            else if (k == "toxe" || k == "toxp" || k == "eot") {
                if (num && !has_tox) { b_tox = v; has_tox = true; }
            }
            else if (k == "eta0") { if (num) { b_eta0 = v; has_eta0 = true; } }
            else if (k == "k1") { if (num) { b_k1 = v; has_k1 = true; } }
            // BJT cards: IS and BF. A quoted expression (PDK mismatch or
            // corner scaling) contributes its leading nominal number.
            else if (is_bjt && k == "is") {
                const double iv = spice_number(val, v) ? v : spice_leading_number(val);
                if (iv > 0.0) bm.is = iv;
            }
            else if (is_bjt && k == "bf") {
                const double bv = spice_number(val, v) ? v : spice_leading_number(val);
                if (bv != 0.0) bm.bf = bv;
            }
        }
        if (is_bjt) {
            // A PNP card may store BF with the sign of the currents; the
            // large-signal model works in magnitudes.
            if (bm.pnp) bm.bf = std::fabs(bm.bf);
            if (bjts) bjts->push_back(bm);
            continue;
        }
        // Fold the BSIM readings in, without ever overriding an explicit
        // level-1/3 parameter the card also carried.
        if (!vto_set && has_vth0) { m.vto = b_vth0; }
        if (!kp_set && has_u0 && has_tox && b_tox > 0.0) {
            const double eps_ox = 8.854e-12 * 3.9; // F/m
            m.kp = std::fabs(b_u0) * 1e-4 * eps_ox / b_tox;
        }
        if (!eta_set && has_eta0) { m.eta = b_eta0; }
        if (!gamma_set && has_k1) { m.gamma = b_k1; }
        if (has_vth0 || has_u0 || has_eta0 || has_k1) m.bsim_approx = true;
        out.push_back(m);
    }
    if (out.empty() && (bjts == nullptr || bjts->empty()))
        err = "no .model NMOS/PMOS/NPN/PNP cards found in model library";
    return out;
}

std::vector<MosModel> parse_spice_models(const std::string& path,
                                         std::string& err,
                                         std::vector<BjtModel>* bjts) {
    std::ifstream f(path);
    if (!f) {
        err = "cannot open model file: " + path;
        return {};
    }
    std::ostringstream text;
    text << f.rdbuf();
    return parse_spice_models_text(text.str(), err, bjts);
}

const MosModel* find_model(const std::vector<MosModel>& models,
                           const std::string& name) {
    std::string want = lower(name);
    for (const auto& m : models)
        if (lower(m.name) == want) return &m;
    return nullptr;
}

const BjtModel* find_bjt_model(const std::vector<BjtModel>& models,
                               const std::string& name) {
    std::string want = lower(name);
    for (const auto& m : models)
        if (lower(m.name) == want) return &m;
    return nullptr;
}

} // namespace syms
