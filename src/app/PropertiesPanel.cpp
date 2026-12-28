#include "PropertiesPanel.h"
#include "Style.h"
#include "Theme.h"
#include "core/Eng.h"

#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/combobox.h>
#include <wx/spinctrl.h>

namespace envlp {

using syms::Kind;

wxBEGIN_EVENT_TABLE(PropertiesPanel, wxScrolledWindow)
wxEND_EVENT_TABLE()

PropertiesPanel::PropertiesPanel(wxWindow* parent)
    : wxScrolledWindow(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                       wxVSCROLL) {
    SetScrollRate(FromDIP(10), FromDIP(10));
    SetBackgroundColour(theme::chrome_bg);
}

void PropertiesPanel::add_header(const wxString& text) {
    auto* sizer = GetSizer();
    auto* h = new wxStaticText(this, wxID_ANY, text);
    wxFont f = h->GetFont();
    f.SetWeight(wxFONTWEIGHT_BOLD);
    h->SetFont(f);
    sizer->Add(h, 0, wxALL | wxTOP, 8);
}

wxTextCtrl* PropertiesPanel::add_text(const wxString& label,
                                      const wxString& value,
                                      std::function<void(const wxString&)> on_change) {
    auto* sizer = GetSizer();
    sizer->Add(new wxStaticText(this, wxID_ANY, label), 0, wxALIGN_CENTER_VERTICAL,
               4);
    auto* tc = new wxTextCtrl(this, wxID_ANY, value);
    sizer->Add(tc, 1, wxEXPAND | wxRIGHT, 6);
    tc->Bind(wxEVT_TEXT, [this, on_change](wxCommandEvent& e) {
        if (rebuilding_) return;
        on_change(e.GetString());
        if (on_edited) on_edited();
    });
    bind_edit_session(tc);
    return tc;
}

namespace {
// A small bordered "card" panel (title + one row of controls), used to build
// the tiled parameter grid in the properties pane.
wxPanel* new_card(wxWindow* parent, const wxString& title) {
    auto* p = new wxPanel(parent);
    p->SetBackgroundColour(*wxWHITE);
    auto* s = new wxBoxSizer(wxVERTICAL);
    auto* t = new wxStaticText(p, wxID_ANY, title);
    wxFont f = t->GetFont();
    f.SetPointSize(std::max(7, f.GetPointSize() - 1));
    f.SetWeight(wxFONTWEIGHT_BOLD);
    t->SetFont(f);
    t->SetForegroundColour(wxColour(70, 78, 92));
    s->Add(t, 0, wxLEFT | wxRIGHT | wxTOP, parent->FromDIP(4));
    p->SetSizer(s);
    return p;
}
} // namespace

// The wrapping container the parameter cards tile into. Created once per
// refresh, right after the header, so device parameters read as a compact
// grid rather than a single vertical list.
wxWrapSizer* PropertiesPanel::cards_host() {
    if (cards_) return cards_;
    auto* sizer = GetSizer();
    cards_ = new wxWrapSizer(wxHORIZONTAL);
    sizer->Add(cards_, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);
    return cards_;
}

// SI suffix dropdown: top = largest, descending to smallest, with "(none)"
// in its true position (between milli and kilo). The µ prefix uses the Greek
// mu. The value shows as e.g. "m  milli (e-3)".
struct SiSuffix { const char* suffix; const char* label; };
const SiSuffix kSiSuffixes[] = {
    {"T", "T  tera  (e+12)"},  {"G", "G  giga  (e+9)"},
    {"M", "M  mega  (e+6)"},   {"k", "k  kilo  (e+3)"},
    {"",  "(none)  (e0)"},     {"m", "m  milli (e-3)"},
    {"\xC2\xB5", "\xC2\xB5  micro (e-6)"}, {"n", "n  nano  (e-9)"},
    {"p", "p  pico  (e-12)"},  {"f", "f  femto (e-15)"},
};
constexpr int kSiCount = int(sizeof(kSiSuffixes) / sizeof(kSiSuffixes[0]));
constexpr int kSiNone = 4; // index of the "(none)" entry

wxArrayString si_suffix_labels() {
    wxArrayString a;
    for (const auto& s : kSiSuffixes) a.Add(wxString::FromUTF8(s.label));
    return a;
}

// Map a parsed suffix ("k", "Meg", "µ", ...) to its index in kSiSuffixes.
int si_suffix_index(const std::string& suf) {
    if (suf.empty()) return kSiNone;
    if (suf == "\xC2\xB5") return 6; // µ
    if (suf == "meg" || suf == "MEG" || suf == "Meg" || suf == "mega" ||
        suf == "MEGA") return 2;
    for (int i = 0; i < kSiCount; ++i)
        if (suf == kSiSuffixes[i].suffix) return i;
    if (suf == "K") return 3;
    if (suf == "u") return 6;
    return kSiNone;
}

// Split "4.7k"/"100f"/"1e-3" into a number text and a suffix index.
void si_split(const std::string& txt, std::string& num, int& idx) {
    num.clear();
    size_t i = 0;
    while (i < txt.size() &&
           ((txt[i] >= '0' && txt[i] <= '9') || txt[i] == '.' ||
            txt[i] == '-' || txt[i] == '+' || txt[i] == 'e' ||
            txt[i] == 'E'))
        num += txt[i++];
    std::string suf = txt.substr(i);
    if (!num.empty() && (num.back() == 'e' || num.back() == 'E')) {
        num.pop_back();
        suf = txt.substr(num.size());
    }
    idx = si_suffix_index(suf);
}

// One parameter field: a number plus an SI-suffix dropdown (so the prefix is
// unambiguous), matching the component value editor.
void PropertiesPanel::add_mantissa_exp(syms::Component* comp,
                                       const std::string& name, bool parasitic,
                                       const wxString& default_text,
                                       const wxString& unit) {
    auto* host = cards_host();
    auto* card = new_card(this, wxString::FromUTF8(name));

    wxString cur = default_text;
    if (comp->param_text.count(name) && !comp->param_text.at(name).empty())
        cur = wxString::FromUTF8(comp->param_text.at(name));

    std::string num;
    int sel = kSiNone;
    si_split(cur.ToStdString(), num, sel);

    auto* row = new wxBoxSizer(wxHORIZONTAL);
    wxCheckBox* cb = nullptr;
    if (parasitic) {
        cb = new wxCheckBox(card, wxID_ANY, wxEmptyString);
        cb->SetValue(comp->param_enabled(name));
        row->Add(cb, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(2));
    }
    auto* tc = new wxTextCtrl(card, wxID_ANY, wxString::FromUTF8(num),
                              wxDefaultPosition, wxSize(FromDIP(56), -1));
    if (cb) tc->Enable(cb->GetValue());
    row->Add(tc, 0, wxALIGN_CENTER_VERTICAL);
    auto* ch = new wxChoice(card, wxID_ANY, wxDefaultPosition,
                            wxSize(FromDIP(108), -1), si_suffix_labels());
    ch->SetSelection(sel);
    if (cb) ch->Enable(cb->GetValue());
    row->Add(ch, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(2));
    if (!unit.empty())
        row->Add(new wxStaticText(card, wxID_ANY, unit), 0,
                 wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(4));
    card->GetSizer()->Add(row, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(4));
    host->Add(card, 0, wxALL, FromDIP(4));
    card->Fit();

    auto commit = [this, comp, name, tc, ch]() {
        start_edit_undo();
        int s = ch->GetSelection();
        std::string pre = (s >= 0 && s < kSiCount) ? kSiSuffixes[s].suffix : "";
        comp->param_text[name] = tc->GetValue().ToStdString() + pre;
        doc_->dirty = true;
        if (on_edited) on_edited();
    };
    if (cb)
        cb->Bind(wxEVT_CHECKBOX, [this, comp, name, tc, ch](wxCommandEvent& e) {
            start_edit_undo();
            comp->param_on[name] = e.IsChecked();
            tc->Enable(e.IsChecked());
            ch->Enable(e.IsChecked());
            doc_->dirty = true;
            if (on_edited) on_edited();
        });
    tc->Bind(wxEVT_TEXT, [this, commit](wxCommandEvent&) {
        if (rebuilding_) return;
        commit();
    });
    ch->Bind(wxEVT_CHOICE, [this, commit](wxCommandEvent&) {
        if (rebuilding_) return;
        commit();
    });
    bind_edit_session(tc);
    bind_edit_session(ch);
    if (cb) bind_edit_session(cb);
}

void PropertiesPanel::add_param_row(syms::Component* comp,
                                    const std::string& name,
                                    const std::string& unit, bool parasitic,
                                    const std::string& default_text) {
    // The coupling coefficient is a plain number between -1 and +1: no unit
    // and no SI suffix, and a value outside the range snaps to the nearer end.
    if (comp->kind == syms::Kind::K && name == "K") {
        auto* host = cards_host();
        auto* card = new_card(this, wxString::FromUTF8(name));
        wxString cur = wxString::FromUTF8(default_text);
        if (comp->param_text.count(name) && !comp->param_text.at(name).empty())
            cur = wxString::FromUTF8(comp->param_text.at(name));
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        auto* tc = new wxTextCtrl(card, wxID_ANY, cur, wxDefaultPosition,
                                  wxSize(FromDIP(70), -1));
        row->Add(tc, 0, wxALIGN_CENTER_VERTICAL);
        row->Add(new wxStaticText(card, wxID_ANY, "(between -1 and +1)"), 0,
                 wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(6));
        card->GetSizer()->Add(row, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(4));
        host->Add(card, 0, wxALL, FromDIP(4));
        card->Fit();
        tc->Bind(wxEVT_TEXT, [this, comp, name, tc](wxCommandEvent&) {
            if (rebuilding_) return;
            double v = 0.0;
            if (!tc->GetValue().ToDouble(&v)) return;
            start_edit_undo();
            if (v > 1.0) { v = 1.0; tc->ChangeValue(wxString("1")); }
            if (v < -1.0) { v = -1.0; tc->ChangeValue(wxString("-1")); }
            comp->param_text[name] = wxString::Format("%g", v).ToStdString();
            doc_->dirty = true;
            if (on_edited) on_edited();
        });
        bind_edit_session(tc);
        return;
    }
    std::string u = unit;
    if (u == "Ohm") u = "\xCE\xA9"; // Ω
    add_mantissa_exp(comp, name, parasitic, wxString::FromUTF8(default_text),
                     wxString::FromUTF8(u));
}

// A free-text value field (a source's DC or AC value). The user may type
// anything `parse_value` accepts -- a bare number, an SI-suffixed value
// ("10k"), or just "0" -- rather than being forced into a mantissa/exponent
// dropdown pair.
void PropertiesPanel::add_scalar_row(const wxString& label, std::string* target,
                                     const std::string& unit) {
    auto* host = cards_host();
    auto* card = new_card(this, label);
    auto* sub = new wxBoxSizer(wxHORIZONTAL);
    auto* tc = new wxTextCtrl(card, wxID_ANY, wxString::FromUTF8(*target),
                              wxDefaultPosition, wxSize(FromDIP(90), -1));
    sub->Add(tc, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(3));
    sub->Add(new wxStaticText(card, wxID_ANY, wxString::FromUTF8(unit)), 0,
             wxALIGN_CENTER_VERTICAL);
    card->GetSizer()->Add(sub, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(4));
    card->Fit();
    host->Add(card, 0, wxALL, FromDIP(4));

    tc->Bind(wxEVT_TEXT, [this, target, tc](wxCommandEvent&) {
        if (rebuilding_) return;
        start_edit_undo();
        *target = tc->GetValue().ToStdString(); // keep exactly what was typed
        doc_->dirty = true;
        if (on_edited) on_edited();
    });
    bind_edit_session(tc);
}

namespace {

std::string wave_trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace((unsigned char)s[b])) ++b;
    while (e > b && std::isspace((unsigned char)s[e - 1])) --e;
    return s.substr(b, e - b);
}

std::string wave_upper(std::string s) {
    for (auto& c : s) c = char(std::toupper((unsigned char)c));
    return s;
}

struct SourceWaveSpec {
    std::string type = "DC";
    std::vector<std::string> args;
    std::string raw;
    bool custom = false;
};

SourceWaveSpec parse_source_wave(const std::string& text) {
    SourceWaveSpec out;
    const std::string raw = wave_trim(text);
    if (raw.empty()) return out;
    const size_t open = raw.find('(');
    const size_t close = raw.rfind(')');
    if (open != std::string::npos && close != std::string::npos &&
        close > open) {
        out.type = wave_upper(wave_trim(raw.substr(0, open)));
        if (out.type == "SINE") out.type = "SIN";
        std::string body = raw.substr(open + 1, close - open - 1);
        for (auto& c : body)
            if (c == ',') c = ' ';
        std::istringstream in(body);
        std::string a;
        while (in >> a) out.args.push_back(a);
        if (out.type == "STEP" || out.type == "PULSE" ||
            out.type == "SIN" || out.type == "PWL")
            return out;
        out.custom = true;
        out.raw = raw;
        return out;
    }
    double v = 0.0;
    const std::string low = wave_upper(wave_trim(raw.substr(0, 2)));
    if (low == "DC" || low == "AC" || syms::eng::parse_value(raw, v)) {
        out.type = "DC";
        return out;
    }
    out.type = "CUSTOM";
    out.custom = true;
    out.raw = raw;
    return out;
}

std::vector<std::string> wave_defaults(const std::string& type) {
    if (type == "STEP") return {"0", "1", "0"};
    if (type == "PULSE") return {"0", "1", "0", "1n", "1n", "10u", "20u"};
    if (type == "SIN") return {"0", "1", "1k", "0", "0"};
    if (type == "PWL") return {"0", "0", "1u", "1"};
    return {};
}

std::vector<wxString> wave_labels(const std::string& type) {
    if (type == "STEP") return {"Initial", "Final", "Delay"};
    if (type == "PULSE")
        return {"V1", "V2", "Delay", "Rise", "Fall", "Width", "Period"};
    if (type == "SIN") return {"Offset", "Amplitude", "Freq", "Delay", "Theta"};
    if (type == "PWL") return {"t0", "v0", "t1", "v1"};
    return {};
}

std::string wave_text(const std::string& type,
                      const std::vector<std::string>& args) {
    if (type == "DC") return {};
    std::string s = type + "(";
    for (size_t i = 0; i < args.size(); ++i) {
        if (i) s += ' ';
        s += args[i];
    }
    s += ')';
    return s;
}

} // namespace

// A value editor: a number field plus an SI-suffix dropdown (top = largest,
// descending, "(none)" between milli and kilo). Writes "<number><suffix>" into
// `target` (e.g. 4.7 + k -> "4.7k").
void PropertiesPanel::add_value_row(const wxString& label, std::string* target,
                                    const std::string& unit) {
    auto* host = cards_host();
    auto* card = new_card(this, label);
    auto* sub = new wxBoxSizer(wxHORIZONTAL);

    std::string num;
    int sel = kSiNone;
    si_split(*target, num, sel);
    // An empty value (an unset source DC/AC) reads as empty; a passive
    // defaults to unity so the field is never blank for a real value.
    if (num.empty() && !target->empty()) num = "1";

    auto* ntc = new wxTextCtrl(card, wxID_ANY, wxString::FromUTF8(num),
                               wxDefaultPosition, wxSize(FromDIP(56), -1));
    sub->Add(ntc, 0, wxALIGN_CENTER_VERTICAL);
    auto* ch = new wxChoice(card, wxID_ANY, wxDefaultPosition,
                            wxSize(FromDIP(108), -1), si_suffix_labels());
    ch->SetSelection(sel);
    sub->Add(ch, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(2));
    if (!unit.empty())
        sub->Add(new wxStaticText(card, wxID_ANY, wxString::FromUTF8(unit)), 0,
                 wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(3));
    card->GetSizer()->Add(sub, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(4));
    card->Fit();
    host->Add(card, 0, wxALL, FromDIP(4));

    auto commit = [this, ntc, ch, target]() {
        if (rebuilding_) return;
        int s = ch->GetSelection();
        std::string pre = (s >= 0 && s < kSiCount) ? kSiSuffixes[s].suffix : "";
        std::string n = ntc->GetValue().ToStdString();
        while (!n.empty() && n.back() == ' ') n.pop_back();
        if (n.empty()) return;
        start_edit_undo();
        *target = n + pre;
        doc_->dirty = true;
        if (on_edited) on_edited();
    };
    ntc->Bind(wxEVT_TEXT, [commit](wxCommandEvent&) { commit(); });
    ch->Bind(wxEVT_CHOICE, [commit](wxCommandEvent&) { commit(); });
    bind_edit_session(ntc);
    bind_edit_session(ch);
}

void PropertiesPanel::add_waveform_editor(syms::Component* comp) {
    if (!comp) return;
    SourceWaveSpec spec = parse_source_wave(comp->value_text);
    std::vector<std::string> types = {"DC", "STEP", "PULSE", "SIN", "PWL"};
    std::vector<wxString> labels = {"Constant / DC", "Step", "Pulse", "Sine",
                                    "Piecewise linear"};
    if (spec.custom) {
        types.push_back("CUSTOM");
        labels.push_back("Imported waveform");
    }

    auto* host = cards_host();
    auto* card = new_card(this, "Waveform");
    auto* ch = new wxChoice(card, wxID_ANY, wxDefaultPosition,
                            wxSize(FromDIP(128), -1));
    int sel = 0;
    for (size_t i = 0; i < types.size(); ++i) {
        ch->Append(labels[i]);
        if (types[i] == spec.type) sel = int(i);
    }
    ch->SetSelection(sel);
    card->GetSizer()->Add(ch, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(4));

    if (spec.custom) {
        auto* note = new wxStaticText(card, wxID_ANY,
                                      "This imported waveform is kept as-is.");
        note->SetForegroundColour(wxColour(115, 115, 120));
        card->GetSizer()->Add(note, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(4));
        card->Fit();
        host->Add(card, 0, wxALL, FromDIP(4));
        return;
    }

    // Keep the current arguments (or the type's defaults) and edit them one
    // field at a time. The canonical waveform string is rebuilt after every
    // edit, so the engine always sees the same syntax as the browser editor.
    std::vector<std::string> args = wave_defaults(spec.type);
    for (size_t i = 0; i < spec.args.size(); ++i) {
        if (i >= args.size()) args.resize(i + 1);
        args[i] = spec.args[i];
    }
    std::vector<wxString> field_labels;
    if (spec.type == "PWL") {
        for (size_t i = 0; i < args.size(); ++i) {
            field_labels.push_back(wxString::Format(
                "%s%zu", (i % 2) ? "v" : "t", i / 2));
        }
    } else {
        field_labels = wave_labels(spec.type);
        args.resize(field_labels.size());
    }

    auto shared_args = std::make_shared<std::vector<std::string>>(args);
    auto set_wave = [this, comp, type = spec.type, shared_args]() {
        if (rebuilding_) return;
        start_edit_undo();
        comp->value_text = wave_text(type, *shared_args);
        doc_->dirty = true;
        if (on_edited) on_edited();
    };
    bind_edit_session(ch);

    for (size_t i = 0; i < field_labels.size(); ++i) {
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        row->Add(new wxStaticText(card, wxID_ANY, field_labels[i]), 0,
                 wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(4));
        auto* tc = new wxTextCtrl(card, wxID_ANY,
                                  wxString::FromUTF8((*shared_args)[i]),
                                  wxDefaultPosition, wxSize(FromDIP(90), -1));
        row->Add(tc, 0, wxALIGN_CENTER_VERTICAL);
        card->GetSizer()->Add(row, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(4));
        tc->Bind(wxEVT_TEXT, [shared_args, i, tc, set_wave](wxCommandEvent&) {
            (*shared_args)[i] = tc->GetValue().ToStdString();
            set_wave();
        });
        bind_edit_session(tc);
    }
    card->Fit();
    host->Add(card, 0, wxALL, FromDIP(4));

    ch->Bind(wxEVT_CHOICE, [this, comp, ch, types](wxCommandEvent&) {
        if (rebuilding_) return;
        int i = ch->GetSelection();
        if (i < 0 || i >= int(types.size())) return;
        const std::string type = types[size_t(i)];
        if (type == "CUSTOM") return;
        start_edit_undo();
        comp->value_text = wave_text(type, wave_defaults(type));
        doc_->dirty = true;
        if (on_edited) on_edited();
        CallAfter([this] { refresh(doc_, sel_); });
    });
}

// Change a component's reference and rename every keyed map (placements) and
// any inductor-coupling links that refer to it.
bool PropertiesPanel::rename_component(const std::string& old_ref,
                                       const wxString& new_ref) {
    std::string nr = new_ref.ToStdString();
    if (nr == old_ref) return true;
    if (nr.empty()) return false;
    if (doc_->circuit.find(nr)) return false; // duplicate
    syms::Component* comp = nullptr;
    for (auto& cc : doc_->circuit.comps)
        if (cc.ref == old_ref) comp = &cc;
    if (!comp) return false;
    comp->ref = nr;
    auto pl = doc_->placements.find(old_ref);
    if (pl != doc_->placements.end()) {
        Placement p = pl->second;
        doc_->placements.erase(pl);
        doc_->placements[nr] = p;
    }
    for (auto& cc : doc_->circuit.comps)
        for (auto& lk : cc.links)
            if (lk == old_ref) lk = nr;
    // Carry the wire endpoint bindings across the rename. A wire end bound to
    // the old reference would otherwise dangle -- and, since next_ref() can
    // hand the freed name back to a later component, silently re-attach to the
    // wrong symbol (the same class of bug as deleting a source).
    for (auto& w : doc_->wires) {
        if (w.a.kind == WireEnd::Kind::Pin && w.a.ref == old_ref) w.a.ref = nr;
        if (w.b.kind == WireEnd::Kind::Pin && w.b.ref == old_ref) w.b.ref = nr;
    }
    doc_->dirty = true;
    return true;
}

void PropertiesPanel::refresh(Document* doc, const std::string& selection) {
    rebuilding_ = true;
    doc_ = doc;
    // Freeze so the many Add()/layout calls below do not repaint one-by-one --
    // this is the bulk of the "panel is slow and clunky" cost.
    Freeze();
    sel_ = selection;

    // Wipe previous rows (Clear(true) destroys the child windows too) and
    // rebuild. The wrapping card container is recreated lazily.
    if (auto* old = GetSizer()) old->Clear(true);
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    style::polish(this);
    SetSizer(sizer, true);
    cards_ = nullptr;

    // ---------------- selection-specific rows ----------------
    if (doc_ && !sel_.empty()) {
        if (sel_[0] == '#') {
            if (sel_.rfind("#label", 0) == 0) {
                int i = std::atoi(sel_.c_str() + 6);
                if (i >= 0 && i < int(doc_->labels.size())) {
                    add_header("Net label");
                    add_text("Name", wxString::FromUTF8(doc_->labels[i].name),
                             [this, i](const wxString& v) {
                                 if (i < int(doc_->labels.size())) {
                                     start_edit_undo();
                                     doc_->labels[i].name = v.ToStdString();
                                     // Every other editor in this panel marks
                                     // the document dirty; forgetting it here
                                     // left the title bar without a "*" and
                                     // the change unsaved-able on close.
                                     doc_->dirty = true;
                                 }
                             });
                    // font size (#7)
                    auto* row = new wxBoxSizer(wxHORIZONTAL);
                    row->Add(new wxStaticText(this, wxID_ANY, "Font size"), 0,
                             wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
                    auto* sc = new wxSpinCtrl(this, wxID_ANY, wxEmptyString,
                                              wxDefaultPosition, wxDefaultSize,
                                              wxSP_ARROW_KEYS, 6, 96,
                                              doc_->labels[i].font_size);
                    row->Add(sc, 1);
                    sizer->Add(row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);
                    sc->Bind(wxEVT_SPINCTRL, [this, i, sc](wxSpinEvent&) {
                        if (rebuilding_) return;
                        if (on_label_font) on_label_font(i, sc->GetValue());
                    });
                }
            } else if (sel_.rfind("#wire", 0) == 0) {
                int colon = int(sel_.find(':'));
                int i = std::atoi(colon < 0 ? sel_.c_str() + 5
                                            : sel_.substr(5, colon - 5).c_str());
                if (i >= 0 && i < int(doc_->wires.size())) {
                    bool whole = colon < 0;
                    int seg = colon < 0 ? -1 : std::atoi(sel_.c_str() + colon + 1);
                    add_header(whole ? "Wire" : "Wire segment");
                    // Net name is read-only: wires are SPICE nodes and get a
                    // default name (n1, n2, ...); the only way to override is
                    // to place a net label on the wire (N key). Clicking the
                    // resulting label selects *it* for editing.
                    std::string net = doc_->net_name_of_wire(i);
                    {
                        auto* sizer2 = GetSizer();
                        sizer2->Add(new wxStaticText(this, wxID_ANY, "Net name"),
                                    0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxTOP, 4);
                        auto* nm = new wxTextCtrl(this, wxID_ANY,
                                                  wxString::FromUTF8(net));
                        nm->SetEditable(false);
                        nm->SetBackgroundColour(wxColour(235, 235, 232));
                        sizer2->Add(nm, 1, wxEXPAND | wxRIGHT, 6);
                    }
                    auto* hint = new wxStaticText(
                        this, wxID_ANY,
                        "Auto-assigned node name. Place a net label (N) on the "
                        "wire to override it.");
                    hint->SetForegroundColour(wxColour(115, 115, 120));
                    hint->Wrap(FromDIP(240));
                    sizer->Add(hint, 0, wxALL, 4);
                    auto* info = new wxStaticText(
                        this, wxID_ANY,
                        wxString::Format("%d point(s)",
                                         int(doc_->wires[i].pts.size())));
                    sizer->Add(info, 0, wxALL, 4);
                    // The selection is per wire (as in Virtuoso): deleting a
                    // selected segment removes the whole route, so the button
                    // says "Delete wire" in both cases rather than promising
                    // a segment delete it does not perform.
                    auto* rm = new wxButton(this, wxID_ANY, "Delete wire");
                    sizer->Add(rm, 0, wxALL, 4);
                    rm->Bind(wxEVT_BUTTON, [this, i, seg](wxCommandEvent&) {
                        if (i < 0 || i >= int(doc_->wires.size())) return;
                        (void)seg;
                        if (on_push_undo) on_push_undo();
                        doc_->wires.erase(doc_->wires.begin() + i);
                        doc_->dirty = true;
                        if (on_edited) on_edited();
                    });
                }
            }
        } else if (const syms::Component* c = doc_->circuit.find(sel_)) {
            syms::Component* comp = nullptr;
            for (auto& cc : doc_->circuit.comps)
                if (cc.ref == sel_) comp = &cc;

            add_header(wxString::FromUTF8(syms::kind_display(c->kind) + "  " +
                                          c->ref));

            // --- identity row: Name + "Copy of" side by side (compact) ------
            // The two short fields share one row rather than each stretching the
            // full panel width, which looked clunky.
            bool copyable = syms::is_device(c->kind) || syms::is_copyable(c->kind);
            {
                auto* row = new wxBoxSizer(wxHORIZONTAL);
                row->Add(new wxStaticText(this, wxID_ANY, "Name"), 0,
                         wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(4));
                auto* nm = new wxTextCtrl(this, wxID_ANY,
                                          wxString::FromUTF8(c->ref),
                                          wxDefaultPosition, wxSize(FromDIP(90), -1));
                row->Add(nm, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(10));

                wxChoice* ch = nullptr;
                if (copyable) {
                    row->Add(new wxStaticText(this, wxID_ANY, "Copy of"), 0,
                             wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(4));
                    auto* names = new wxArrayString();
                    names->Add("(none)");
                    for (const auto& cc : doc_->circuit.comps) {
                        if (cc.ref == c->ref) continue;
                        if (!syms::can_mirror(cc, *c)) continue;
                        names->Add(wxString::FromUTF8(cc.ref));
                    }
                    ch = new wxChoice(this, wxID_ANY, wxDefaultPosition,
                                      wxSize(FromDIP(90), -1), *names);
                    wxString cur = c->mirror_ref.empty()
                                       ? wxString("(none)")
                                       : wxString::FromUTF8(c->mirror_ref);
                    int sel = names->Index(cur);
                    ch->SetSelection(sel == wxNOT_FOUND ? 0 : sel);
                    row->Add(ch, 0, wxALIGN_CENTER_VERTICAL);
                }
                GetSizer()->Add(row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP,
                                FromDIP(4));

                // Commit the rename when the field loses focus (or on Enter),
                // NOT on every keystroke: renaming changes the document's
                // identity, which rebuilds this panel -- committing mid-typing
                // destroyed the very control the user was typing into after
                // the first character. The rebuild is deferred so the control
                // is not destroyed inside its own event handler.
                auto commit_rename = [this, old = c->ref, nm](wxEvent&) {
                    if (rebuilding_ || !nm) return;
                    std::string want = nm->GetValue().ToStdString();
                    if (want == old || want.empty()) return;
                    if (rename_component(old, nm->GetValue())) {
                        sel_ = want;
                        doc_->dirty = true;
                        CallAfter([this, want] {
                            if (on_selection_changed) on_selection_changed(want);
                        });
                    } else {
                        // Duplicate or invalid: put the old name back.
                        nm->SetValue(wxString::FromUTF8(old));
                    }
                };
                nm->Bind(wxEVT_TEXT_ENTER, commit_rename);
                nm->Bind(wxEVT_KILL_FOCUS, commit_rename);
                bind_edit_session(nm);
                if (ch)
                    ch->Bind(wxEVT_CHOICE, [this, ch](wxCommandEvent&) {
                        if (rebuilding_) return;
                        syms::Component* cc = nullptr;
                        for (auto& x : doc_->circuit.comps)
                            if (x.ref == sel_) cc = &x;
                        if (!cc) return;
                        wxString v = ch->GetString(ch->GetSelection());
                        start_edit_undo();
                        cc->mirror_ref = (v == "(none)")
                                             ? std::string()
                                             : v.ToStdString();
                        if (cc->mirror_mult < 1) cc->mirror_mult = 1;
                        doc_->dirty = true;
                        if (on_edited) on_edited();
                        // Rebuild immediately so the value/parameter rows hide
                        // (or reappear) at once, and pin the scroll back to the
                        // top so the header stays visible.
                        CallAfter([this] {
                            refresh(doc_, sel_);
                            Scroll(0, 0);
                        });
                    });
                    bind_edit_session(ch);
            }

            // When this component is a copy of another, its value/parameters are
            // inherited (and scaled by m): show only the copy controls, not the
            // duplicated value rows.
            bool is_copy = !comp->mirror_ref.empty();

            if (is_copy) {
                // Copies are a rational multiple of the unit. The arrows walk an
                // ordered ratio list (..., 1/4, 1/3, 1/2, 1, 2, 3, 4, ...) and
                // the actual ratio is shown as text -- never a bare index.
                const int cnum = comp->mirror_num();
                const int cden = comp->mirror_den;
                // level: 1 -> 1, 2 -> 2, ... and 0 -> 1/2, -1 -> 1/3, ...
                int level = cden == 1 ? cnum : cnum == 1 ? 2 - cden : 1;
                auto* mc = new wxBoxSizer(wxHORIZONTAL);
                mc->Add(new wxStaticText(this, wxID_ANY, "Copies"), 0,
                        wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(4));
                auto* msc = new wxSpinButton(this, wxID_ANY, wxDefaultPosition,
                                             wxSize(FromDIP(40), FromDIP(24)),
                                             wxSP_VERTICAL | wxSP_ARROW_KEYS);
                msc->SetRange(-1000, 1000);
                msc->SetValue(level);
                mc->Add(msc, 0, wxALIGN_CENTER_VERTICAL);
                auto* ratio = new wxStaticText(
                    this, wxID_ANY,
                    cden == 1 ? wxString::Format("  %d x", cnum)
                              : wxString::Format("  %d/%d x", cnum, cden));
                wxFont rf = ratio->GetFont();
                rf.SetWeight(wxFONTWEIGHT_BOLD);
                ratio->SetFont(rf);
                mc->Add(ratio, 0, wxALIGN_CENTER_VERTICAL);
                GetSizer()->Add(mc, 0,
                                wxLEFT | wxRIGHT | wxBOTTOM | wxTOP, FromDIP(4));
                msc->Bind(wxEVT_SPIN, [this, msc, ratio](wxSpinEvent&) {
                    if (rebuilding_) return;
                    syms::Component* cc = nullptr;
                    for (auto& x : doc_->circuit.comps)
                        if (x.ref == sel_) cc = &x;
                    if (!cc) return;
                    int s = msc->GetValue();
                    if (s >= 1) {
                        cc->mirror_mult = s;
                        cc->mirror_den = 1;
                    } else {
                        cc->mirror_mult = 1;
                        cc->mirror_den = 2 - s;
                    }
                    const int n2 = cc->mirror_num();
                    const int d2 = cc->mirror_den;
                    ratio->SetLabel(d2 == 1 ? wxString::Format("  %d x", n2)
                                            : wxString::Format("  %d/%d x", n2,
                                                               d2));
                    doc_->dirty = true;
                    if (on_edited) on_edited();
                });
                auto* note = new wxStaticText(
                    this, wxID_ANY,
                    wxString::Format("Inherits %s (a copy may itself be a copy).",
                                     comp->mirror_ref.c_str()));
                note->SetForegroundColour(wxColour(115, 115, 120));
                note->Wrap(FromDIP(240));
                GetSizer()->Add(note, 0, wxALL, FromDIP(4));
            }

            // A VDD supply rail has no per-symbol value: its voltage is a DC
            // analysis setting (see the DC operating-point card).
            if (c->kind == Kind::VDD) {
                auto* note = new wxStaticText(
                    this, wxID_ANY,
                    "Supply rail. Its voltage is set in the DC operating-point\n"
                    "card (DC analysis options). Several VDD symbols share one "
                    "rail.");
                note->SetForegroundColour(wxColour(115, 115, 120));
                note->Wrap(FromDIP(240));
                GetSizer()->Add(note, 0, wxALL, FromDIP(4));
            }

            // Value selector for the kinds that actually have one value.
            // Voltage and current sources are handled separately below (they
            // carry DC and AC values, not a single "value"), and a nullor, a
            // transistor, a diode, a transformer or a coupling marker has no
            // meaningful generic value at all.
            if (!is_copy && syms::has_value(c->kind)) {
                add_value_row(wxString::FromUTF8(syms::value_label(c->kind)),
                              &comp->value_text,
                              std::string(syms::value_unit(c->kind)));
            }

            // Independent V/I sources carry two typeable values, DC and AC.
            // The unit is fixed by the source kind: a voltage source is in
            // volts, a current source in amps.
            if (!is_copy && (c->kind == Kind::V || c->kind == Kind::I)) {
                const char* unit = (c->kind == Kind::V) ? "V" : "A";
                add_header("Source values");
                add_value_row("DC", &comp->dc_text, unit);
                add_value_row("AC", &comp->ac_text, unit);
                add_waveform_editor(comp);
            }

            // Device model parameters (checkbox + mantissa/exponent). W and L
            // are only meaningful in the square-law DC mode (as symbolic
            // geometry); hide them otherwise.
            if (!is_copy)
                for (const auto& pd : syms::param_defs(c->kind)) {
                    bool is_geometry = (pd.name == "W" || pd.name == "L");
                    if (is_geometry &&
                        doc_->tech.dc_mode != syms::DcMode::SquareLaw)
                        continue;
                    add_param_row(comp, pd.name, pd.unit, pd.parasitic,
                                  pd.default_text);
                }

            if (c->kind == Kind::K) {
                auto* names = new wxArrayString();
                names->Add("(none)");
                for (const auto& cc : doc_->circuit.comps)
                    if (cc.kind == Kind::L) names->Add(wxString::FromUTF8(cc.ref));

                auto add_link_row = [&](int which, const wxString& label) {
                    auto* row = new wxBoxSizer(wxHORIZONTAL);
                    row->Add(new wxStaticText(this, wxID_ANY, label), 0,
                             wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
                    wxString cur = c->links.size() > size_t(which)
                                       ? wxString::FromUTF8(c->links[which])
                                       : wxString("(none)");
                    auto* ch = new wxChoice(this, wxID_ANY, wxDefaultPosition,
                                            wxDefaultSize, *names);
                    int sel = names->Index(cur);
                    ch->SetSelection(sel == wxNOT_FOUND ? 0 : sel);
                    row->Add(ch, 1, wxEXPAND);
                    sizer->Add(row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 6);
                    ch->Bind(wxEVT_CHOICE, [this, comp, which, ch](wxCommandEvent&) {
                        wxString v = ch->GetString(ch->GetSelection());
                        start_edit_undo();
                        if (comp->links.size() < 2) comp->links.resize(2);
                        comp->links[which] =
                            (v == "(none)") ? std::string() : v.ToStdString();
                        doc_->dirty = true;
                        if (on_edited) on_edited();
                    });
                    bind_edit_session(ch);
                };
                add_link_row(0, "Couples L:");
                add_link_row(1, "with L:");

                auto* info = new wxStaticText(
                    this, wxID_ANY,
                    "Coupling coefficient K (value above).\n"
                    "Pick the two inductors this marker couples.");
                info->SetForegroundColour(wxColour(115, 115, 120));
                sizer->Add(info, 0, wxALL, 6);
            }

            auto* info = new wxStaticText(
                this, wxID_ANY, wxString::FromUTF8(syms::kind_display(c->kind)));
            info->SetForegroundColour(wxColour(115, 115, 120));
            sizer->Add(info, 0, wxALL | wxTOP, 8);
        }
    } else if (doc_) {
        auto* t = new wxStaticText(
            this, wxID_ANY,
            "Nothing selected.\n\nPick a component with the Select\ntool to edit "
            "its value, parasitics\nand size offsets.");
        t->SetForegroundColour(wxColour(115, 115, 120));
        sizer->Add(t, 0, wxALL, 8);
    }

    sizer->AddSpacer(6);
    FitInside(); // size the virtual area to the content so it scrolls (#5)
    // Scroll back to the top so the selected part's name/header is always the
    // first thing visible in the panel.
    Scroll(0, 0);
    Thaw();
    Refresh(false);
    rebuilding_ = false;
}

// ---------------------------------------------------------------------------
// undo contract
// ---------------------------------------------------------------------------
// The document requires push_undo() *before* every mutation. The canvas
// honors it per drag gesture; the panel honors it per field-edit session:
// the first change after a control takes focus snapshots the document, and
// the remaining keystrokes of that session ride along on the same step.

void PropertiesPanel::start_edit_undo() {
    if (field_undo_pushed_) return;
    field_undo_pushed_ = true;
    if (on_push_undo) on_push_undo();
}

void PropertiesPanel::bind_edit_session(wxWindow* w) {
    w->Bind(wxEVT_SET_FOCUS, [this](wxFocusEvent&) {
        field_undo_pushed_ = false;
    });
}

} // namespace envlp
