#pragma once
#include "Theme.h"

#include <wx/wx.h>

namespace envlp {

// The button styles of the web app.
enum class ButtonStyle {
    Normal,  // white card, hairline border
    Primary, // filled with the accent, white label
    Ghost,   // no border until hovered
};

// A flat, owner-drawn button in the same language as the web front-end:
// rounded corners, a hairline border, one accent colour, no native chrome.
//
// It is a wxPanel (not a wxButton) because wxWidgets draws native buttons that
// cannot be restyled; this one paints itself, exactly like the palette tiles.
class FlatButton : public wxPanel {
public:
    FlatButton(wxWindow* parent, const wxString& label,
               ButtonStyle style = ButtonStyle::Normal);

    void set_label(const wxString& l);
    // "armed" marks the active tool: a tinted fill with an accent border.
    void set_armed(bool on);

    // The id reported in the command event.
    void set_id(int id) { id_ = id; }

    // Width the label needs, plus the button's padding.
    int preferred_width() const;

protected:
    // wxWidgets dispatches through the event table, not virtual overrides, so
    // these are ordinary members wired up with Bind() in the constructor.
    void OnPaint(wxPaintEvent&);
    void OnLeftDown(wxMouseEvent&);
    void OnLeftUp(wxMouseEvent&);
    void OnEnterWindow(wxMouseEvent&);
    void OnLeaveWindow(wxMouseEvent&);
    void OnSize(wxSizeEvent&);
    void OnKeyDown(wxKeyEvent&);

private:
    void fire();
    void update_size();

    ButtonStyle style_ = ButtonStyle::Normal;
    wxString label_;
    bool armed_ = false;
    bool hover_ = false;
    bool pressed_ = false;
    int id_ = wxID_ANY;
};

} // namespace envlp
