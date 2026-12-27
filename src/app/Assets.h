#pragma once
#include <wx/filefn.h>
#include <wx/filename.h>
#include <wx/stdpaths.h>
#include <wx/string.h>

namespace envlp {
namespace assets {

// Find a bundled runtime asset: MathJax, Plotly, the app icon.
//
// Three layouts are searched, in order:
//
//   1. next to the executable   <exe dir>/<subdir>/<file>    (Windows, Linux)
//   2. inside a macOS bundle    <exe dir>/../Resources/<subdir>/<file>
//   3. the source tree           <cwd>/resources/<subdir>/<file>
//
// An empty subdir means "beside the executable" (the icon).
inline wxString find(const wxString& subdir, const wxString& file) {
    wxFileName exe(wxStandardPaths::Get().GetExecutablePath());
    const wxString dir = exe.GetPathWithSep();

    wxFileName staged(dir + subdir, file);
    if (staged.FileExists()) return staged.GetFullPath();

    wxFileName bundle(dir + "../Resources/" + subdir, file);
    if (bundle.FileExists()) return bundle.GetFullPath();

    wxFileName dev(wxGetCwd(), file);
    dev.AppendDir("resources");
    if (!subdir.IsEmpty()) dev.AppendDir(subdir);
    if (dev.FileExists()) return dev.GetFullPath();
    return wxString();
}

} // namespace assets
} // namespace envlp
