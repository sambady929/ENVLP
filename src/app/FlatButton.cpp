#include "FlatButton.h"

#include <wx/dcbuffer.h>

namespace envlp {

FlatButton::FlatButton(wxWindow* parent, const wxString& label,
                       ButtonStyle style)
    : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize,
              wxFULL_REPAINT_ON_RESIZE | wxWANTS_CHARS),
      style_(style), label_(label) {
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    SetDoubleBuffered(true);
    SetCanFocus(true);
    Bind(wxEVT_PAINT, &FlatButton::OnPaint, this);
    Bind(wxEVT_LEFT_DOWN, &FlatButton::OnLeftDown, this);
    Bind(wxEVT_LEFT_UP, &FlatButton::OnLeftUp, this);
    Bind(wxEVT_ENTER_WINDOW, &FlatButton::OnEnterWindow, this);
    Bind(wxEVT_LEAVE_WINDOW, &FlatButton::OnLeaveWindow, this);
    Bind(wxEVT_SIZE, &FlatButton::OnSize, this);
    Bind(wxEVT_KEY_DOWN, &FlatButton::OnKeyDown, this);
    update_size();
}

void FlatButton::set_label(const wxString& l) {
    if (l == label_) return;
    label_ = l;
    update_size();
    Refresh();
}

void FlatButton::set_armed(bool on) {
    if (on == armed_) return;
    armed_ = on;
    Refresh();
}

int FlatButton::preferred_width() const {
    wxClientDC dc(const_cast<FlatButton*>(this));
    dc.SetFont(GetFont());
    int w = 0, h = 0;
    dc.GetTextExtent(label_, &w, &h);
    return w + 2 * theme::kButtonPadX;
}

void FlatButton::update_size() {
    int h = theme::kButtonH;
    SetMinSize(wxSize(preferred_width(), h));
    // Let the parent lay the button out at its natural width.
    if (GetParent()) GetParent()->Layout();
    Refresh();
}

void FlatButton::OnSize(wxSizeEvent& e) {
    Refresh();
    e.Skip();
}

void FlatButton::OnPaint(wxPaintEvent&) {
    wxAutoBufferedPaintDC dc(this);
    // Clear with the parent's background so a ghost button blends into whatever
    // it sits on (the white tool row, the grey analysis panel, ...).
    dc.SetBackground(wxBrush(GetParent() ? GetParent()->GetBackgroundColour()
                                         : theme::chrome_bg));
    dc.Clear();

    wxRect r = GetClientRect();
    r.Deflate(1, 1); // the hairline border sits on the edge

    const bool on = IsEnabled();
    const bool hot = on && (hover_ || armed_);

    // Fill and border per style.
    wxColour fill, border, text;
    switch (style_) {
    case ButtonStyle::Primary:
        fill = on ? theme::accent : theme::surface_muted;
        border = fill;
        text = on ? theme::surface : theme::text_disabled;
        break;
    case ButtonStyle::Ghost:
        // Invisible until hovered: take the parent's background.
        fill = hot ? theme::surface_muted
                   : (GetParent() ? GetParent()->GetBackgroundColour()
                                  : theme::chrome_bg);
        border = hot ? theme::surface_muted : fill;
        text = on ? theme::text : theme::text_disabled;
        break;
    case ButtonStyle::Normal:
    default:
        fill = on ? (hot ? theme::surface_hover : theme::surface)
                  : theme::chrome_bg;
        border = on ? (hot ? theme::border_strong : theme::border)
                    : theme::border;
        text = on ? theme::text : theme::text_disabled;
        break;
    }
    // The armed state (the active tool) reads as a tinted card with an accent
    // border, the way the palette marks the selected part.
    if (armed_ && style_ != ButtonStyle::Primary) {
        fill = theme::accent_tint;
        border = theme::accent;
        text = theme::accent;
    }
    // (pressed_ is tracked for the click guard in OnLeftUp only -- the paint
    // below no longer branches on it: both branches used to draw the same
    // rectangle, so the press state had no visual effect at all.)
    dc.SetBrush(wxBrush(fill));
    dc.SetPen(wxPen(border));
    dc.DrawRoundedRectangle(r, theme::kButtonRadius);

    // Label.
    dc.SetFont(GetFont());
    dc.SetTextForeground(text);
    wxSize ts = dc.GetTextExtent(label_);
    dc.DrawText(label_, (r.width - ts.x) / 2, (r.height - ts.y) / 2);
}

void FlatButton::OnLeftDown(wxMouseEvent& e) {
    if (!IsEnabled()) return;
    pressed_ = true;
    SetFocus();
    Refresh();
    e.Skip();
}

void FlatButton::OnLeftUp(wxMouseEvent& e) {
    if (!pressed_) return;
    pressed_ = false;
    Refresh();
    if (e.GetPosition().x >= 0 && e.GetPosition().y >= 0 &&
        e.GetPosition().x < GetClientSize().x &&
        e.GetPosition().y < GetClientSize().y) {
        fire();
    }
    e.Skip();
}

void FlatButton::OnEnterWindow(wxMouseEvent& e) {
    hover_ = true;
    Refresh();
    e.Skip();
}

void FlatButton::OnLeaveWindow(wxMouseEvent& e) {
    hover_ = false;
    pressed_ = false;
    Refresh();
    e.Skip();
}

void FlatButton::OnKeyDown(wxKeyEvent& e) {
    if (e.GetKeyCode() == WXK_SPACE || e.GetKeyCode() == WXK_RETURN) {
        fire();
        return;
    }
    e.Skip();
}

void FlatButton::fire() {
    wxCommandEvent ev(wxEVT_BUTTON, id_ == wxID_ANY ? GetId() : id_);
    ev.SetEventObject(this);
    ev.SetInt(GetId());
    ProcessEvent(ev);
}

} // namespace envlp
