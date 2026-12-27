#pragma once
#include "Theme.h"

#include <wx/wx.h>

namespace envlp {
namespace style {

// Helpers that give the native controls the same light, flat look as the web
// front-end: white fields, the app's ink, muted labels. wxWidgets has no API
// for restyling the native borders, so colour is what we can change.

inline void field(wxTextCtrl* tc) {
    if (!tc) return;
    tc->SetBackgroundColour(theme::surface);
    tc->SetForegroundColour(theme::text);
}

inline void choice(wxChoice* c) {
    if (!c) return;
    c->SetBackgroundColour(theme::surface);
    c->SetForegroundColour(theme::text);
}

inline void check(wxCheckBox* cb, const wxColour& text = theme::text) {
    if (!cb) return;
    cb->SetBackgroundColour(theme::surface);
    cb->SetForegroundColour(text);
}

inline void label(wxStaticText* st, const wxColour& text = theme::text_muted) {
    if (!st) return;
    st->SetForegroundColour(text);
}

// A read-only value next to a field reads brighter than a field label.
inline void value(wxStaticText* st) { label(st, theme::text); }

// Style every standard input control under `w`: the white field, the app's
// ink, a muted check box. One call per panel is enough.
inline void polish(wxWindow* w) {
    if (!w) return;
    for (wxWindow* child : w->GetChildren()) {
        if (auto* tc = dynamic_cast<wxTextCtrl*>(child)) {
            field(tc);
        } else if (auto* ch = dynamic_cast<wxChoice*>(child)) {
            choice(ch);
        } else if (auto* cb = dynamic_cast<wxCheckBox*>(child)) {
            check(cb);
        }
        polish(child);
    }
}

} // namespace style
} // namespace envlp
