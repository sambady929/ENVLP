# ENVLP

Symbolic circuit analysis for schematics, with **low-entropy** transfer
functions: terms that are orders of magnitude below the dominant behaviour at
your operating frequency are pruned away, so you get the compact expression a
designer would actually write by hand — not a page of negligible products.

```
H(s) = K / ((1 + s·R1·C1)·(1 + s·R2·C2))
```

Built with C++17, [GiNaC](https://www.ginac.de/) for symbolic math, and
wxWidgets for the GUI.

The analysis engine also builds to **WebAssembly**, so it can run entirely in a
browser (no server, nothing uploaded) — see [`web/README.md`](web/README.md).
The plots and the typeset math are Plotly and MathJax in either case.

The browser build is a static site, published by the `pages` workflow to
GitHub Pages (<https://sambady929.github.io/ENVLP/>). Embedding it in a
website is then just an iframe pointing at that URL — nothing has to be
uploaded to the site being embedded into.

## Features

- **Schematic capture**: place resistors, capacitors, inductors, V/I sources,
  VCVS/VCCS, NMOS/PMOS, NPN/PNP and ground; wire pins; label nets. Several
  schematics can be open at once, each in its own tab with its own analyses.
- **Symbolic analysis**: transfer function H = num/den in `s`, any node voltage
  `V(node)` or branch current `I(ref)`, or a port such as `V(a)-V(b)`.
- **Analyses**: transfer function, AC, DC, PSR/PSRR, loop gain (return ratio
  `T = H/(H∞−H)`), short-circuit current, input and output impedance, noise
  (input- and output-referred, with a per-source breakdown), and
  differential / common-mode gain (Adm, Acm, CMRR).
- **DC / transient device regions**: the numeric DC solve uses subthreshold,
  triode and saturation equations per MOSFET and reports each device's region.
  Recognised NMOS current mirrors and cascode mirrors get a rail-inward
  hand-analysis section first (`IREF`, `VGS`, mirror ratio, output branch,
  headroom), without the expanded symbolic determinant.
  Transient analysis locks those regions from the DC operating point and keeps
  the nonlinear region equation for the whole run (the back-of-envelope model);
  it does not switch regions mid-transient. Source waveforms use a selected
  type (DC, step, pulse, sine or piecewise-linear points); `PULSE(...)`,
  `SIN(...)`, `PWL(...)`, `STEP(...)`, `DC value` and plain numbers are the
  internal forms.
- **Input impedance** is the input source's own response (the EET view): a
  current source gives the voltage across it, a voltage source the current
  through it, so only a source — not an output — is needed.
- **Device models** toggled and valued **per instance**: MOSFET `gm`, `ro`,
  `W/L`, `Cgs/Cgd/Cds`; bipolar transistors in the **hybrid-pi** form
  (`gm`, `rpi`, `ro`, `Cpi`, `Cmu`); diodes as `rd` + `Cd`.
- **Low-entropy pruning**: every term is ranked by its worst-case magnitude
  across the sweep, and negligible terms are dropped and reported with their
  relative dB. The **Negligible terms…** dialog sets the thresholds as ratios:
  a *component* threshold (10× collapses a 10k in parallel with a 1k), a
  *pole/zero* threshold, and whether poles/zeros are judged against the
  dominant pole/zero or against the **unity-gain bandwidth**.
- **Factored forms** with symbolic **parallel** terms (`R1||R2`, never
  `R1*R2/(R1+R2)`), pole/zero tables with component labels
  (`τ = R1·C1`, `(Rd||ro)·(Cgd+CL)`, `1/gm·C`, …) and a full report.
  A factor is accepted only when it really divides the polynomial; when the
  denominator does not factor symbolically, numeric roots are matched to
  physical time constants ("approx roots").
- **Plots**: Bode (magnitude/phase), Nyquist and Nichols, exported as
  SVG / PNG / CSV.
- **LaTeX** for every expression, copy-to-clipboard.

## Building

ENVLP is a wxWidgets application, and the same sources build on Windows, Linux
and macOS. The engine needs GiNaC (with its CLN/GMP backend) and the app needs
Lua; wxWidgets supplies the GUI. The Math and Plot panels additionally need a
web view — WebView2 on Windows, WebKit2GTK on Linux, WKWebView on macOS — all of
which are part of wxWidgets, so there is nothing extra to do.

### Windows (MSYS2 UCRT64)

Prerequisites: [MSYS2](https://www.msys2.org/) installed at `C:\msys64`.

```bash
# in an MSYS2 UCRT64 shell (C:\msys64\ucrt64.exe, or bash with MSYSTEM=UCRT64)
pacman -S --needed base-devel git mingw-w64-ucrt-x86_64-toolchain \
    mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja \
    mingw-w64-ucrt-x86_64-pkgconf mingw-w64-ucrt-x86_64-lua \
    mingw-w64-ucrt-x86_64-wxwidgets3.3-common \
    mingw-w64-ucrt-x86_64-wxwidgets3.3-common-libs \
    mingw-w64-ucrt-x86_64-wxwidgets3.3-msw \
    mingw-w64-ucrt-x86_64-wxwidgets3.3-msw-libs \
    mingw-w64-ucrt-x86_64-gmp \
    mingw-w64-ucrt-x86_64-readline
```

MSYS2 packages **no** GiNaC (and no CLN), so the symbolic dependencies are
built by `tools/build_deps.sh` into any prefix — this is also the path that
gets the patched CLN the WebAssembly build uses:

```bash
bash tools/build_deps.sh --prefix /ucrt64
```

Configure and build ENVLP:

```bash
cd /d/Projects/Programming/ENVLP
cmake -B build -G Ninja
cmake --build build
./build/bin/ENVLP.exe                      # launch the GUI
```

### Linux

```bash
# Debian / Ubuntu
sudo apt install build-essential cmake ninja-build pkg-config \
     libwxgtk3.2-dev libwebkit2gtk-4.0-dev libginac-dev liblua5.4-dev libgmp-dev
# Fedora
sudo dnf install gcc-c++ cmake ninja-build pkgconf-pkg-config \
     wxGTK3-devel webkit2gtk4-devel GiNaC-devel lua-devel gmp-devel

cmake -B build -G Ninja
cmake --build build
./build/bin/ENVLP
```

### macOS

```bash
brew install cmake ninja pkg-config wxwidgets lua gmp
# Homebrew has GMP and Lua but neither CLN nor GiNaC, so build those once:
bash tools/build_deps.sh --prefix "$HOME/local/deps"

cmake -B build -G Ninja -DENVLP_DEPS_PREFIX="$HOME/local/deps"
cmake --build build
open build/bin/ENVLP.app
```

`ENVLP_DEPS_PREFIX` also works on Linux, and points CMake at a local GMP/CLN/
GiNaC instead of the system packages.

Building those three from source has one trap that hits every modern toolchain:
**GMP 6.3.0's configure requires an invalid test program to *compile*** (it is a
check for a 2003 compiler crash), and since GCC 14 — and current clang — that
call is a hard error, so configure gives up with "could not find a working
compiler". `tools/build_deps.sh` patches it ✓; you only need it if you build the
dependencies yourself.

The app is not code-signed, so Gatekeeper quarantines a freshly downloaded
`.app` ("cannot be opened because the developer cannot be verified"). Either
sign it with your own Developer ID, or clear the quarantine flag once:

```bash
xattr -d com.apple.quarantine ENVLP.app
```

### Packaging

```bash
bash tools/make_dist.sh      # Linux: a tarball; macOS: a .app zip and a .dmg
```

The result lands in `dist/`: the binary (or the `.app` bundle), the MathJax and
Plotly bundles it loads at run time, the example circuits and a `.desktop` file.
The wxWidgets and GiNaC shared libraries are the distribution's business; on
Windows the MinGW runtime DLLs have to be shipped, which is what the PowerShell
script below does.

### Releases

Two artifacts, one per audience:

```powershell
# Windows: a ready-to-run folder and a zip of it
powershell -ExecutionPolicy Bypass -File tools/make_portable.ps1
#   -> dist/ENVLP-<version>-win64/        (the app, its runtime DLLs, the
#                                          MathJax/Plotly bundles, the
#                                          examples, and web/ when the
#                                          browser engine was built)
#   -> dist/ENVLP-<version>-win64.zip
```

```bash
# macOS and Linux: the sources, ready to build
bash tools/make_source_release.sh
#   -> dist/envlp-<version>-source.tar.gz
```

Both are self-contained: the Windows one needs nothing installed (copy the
folder anywhere, including a USB stick), and the source one builds against the
system's wxWidgets, GiNaC and Lua with the commands in `BUILD.txt` inside the
archive. The Windows release carries the browser build under `web/` **only if
the engine was built before packaging** (`bash tools/build_web.sh`); the tag
workflow does not build it, so run that step locally (or point an embed at the
GitHub Pages site the `pages` workflow publishes, which is always current).

### Portable release on Windows (no install)

```powershell
powershell -ExecutionPolicy Bypass -File tools/make_portable.ps1
```

This builds and assembles `dist/ENVLP-<version>-win64/` — `ENVLP.exe`, every
runtime DLL it needs (found transitively with `objdump`, then stripped), and
the example circuits. Copy that folder anywhere and run `ENVLP.exe`; nothing
needs to be installed.

### Code signing (why Windows warns, and how to stop it)

An unsigned executable downloaded from the internet makes Windows SmartScreen
show *"Windows protected your PC"* with a **Run anyway** link. That warning is
driven by **Authenticode**:

- **The real fix** is to sign `ENVLP.exe` with a code-signing certificate that
  chains to a publicly trusted CA:
  - an **EV** certificate is trusted immediately;
  - an **OV** certificate earns SmartScreen reputation as downloads grow.
- A **self-signed** certificate does **not** help other people — they would
  have to install it into their Trusted Root store first. It is only useful for
  your own machines.

`tools/sign.ps1` signs the built exe and every packaged copy with
`osslsigncode` (install once: `pacman -S mingw-w64-ucrt-x86_64-osslsigncode`):

```powershell
# PFX (certificate + private key)
powershell -ExecutionPolicy Bypass -File tools/sign.ps1 `
    -Pfx mycert.pfx -Password 'secret'

# or PEM certificate + key
powershell -ExecutionPolicy Bypass -File tools/sign.ps1 -Cert mycert.pem -Key mykey.pem
```

The executable also carries **VERSIONINFO** metadata (publisher, product,
version), generated from the `project()` version in `CMakeLists.txt`, so the
Properties dialog shows who produced the binary and which release it is.

Tagging a commit `v*` runs the packaging in CI and attaches `ENVLP-win64.zip`
to the GitHub Release. To sign in CI, add repository secrets
`SIGNING_PFX_BASE64` (the base64 of your .pfx) and `SIGNING_PFX_PASSWORD`; the
workflow decodes them and runs `tools/sign.ps1` before uploading.

## Usage

1. Pick a component in the left palette, or press its key, then click the
   canvas to place it. While the ghost follows the cursor, **Space** rotates,
   **Shift+Space / Ctrl+Space** flip, **Esc** cancels.
2. **Wire (W)**: click to start (a red dot marks the snap point), then click
   the destination. The cursor snaps magnetically, Virtuoso-style: to a pin,
   to a point on a nearby wire (wiring into the middle of another wire
   T-connects exactly where you clicked), or to the grid. **Space** while
   wiring swaps the route between horizontal-first and vertical-first. A wire
   that ends on another wire's endpoint joins it into one continuous wire;
   ending in the middle of another leaves a junction dot. A wire that merely
   crosses another stays a crossover and is not connected. Moving a component
   drags the wires attached to its pins, stretched and kept orthogonal — the
   re-route never drops a corner on another wire, so no stray solder dots
   appear mid-drag.
3. **Editing wires**: drag a wire's *body* to stretch that segment — it moves
   perpendicular to itself, its neighbours stretch, and a pin-bound end gets
   a jog beside the pin instead of tearing off. Drag a wire's *bend* (or a
   free end) to move the vertex in 2D while its neighbours stretch. Wires
   that share a vertex, and net labels anchored on one, ride along. Every
   drag is a single undo step (**Ctrl+Z**).
4. **Net labels**: select a wire and type its **Net name** in the properties
   panel, or press **N** to place several labels at once — type space-separated
   names (`out in`) and click each net.
5. Place at least one **Ground** symbol.
6. Add **analysis cards** with the *+ Add* picker on the right. Each card has
   its own **Run** button. Fill in the input source (`in`) and the output
   (`out`), e.g. `V(out)`.
7. **Clicking a component replaces the analysis column with that component's
   editor** — value, model parameters, "copy of". Click empty canvas to bring
   the analysis cards back.
8. Pan with a right-drag, zoom with the wheel; **F** frames all components.
   Read the report in **Results**, the plot in **Plot**.

To select several components, drag a box on empty canvas with the Select tool
(or Shift-click to add/remove); the group moves and rotates together, and the
wires you selected travel with it (pin-bound ends stay on their pins, so a
wire pinned to an outside part stretches instead of tearing off).

### Negligible terms

**Negligible terms…** (toolbar, or the **View** menu) sets the pruning
thresholds, as ratios:

- **Component value threshold** — a series/parallel pair collapses when one
  element is at least this many times the other. `10` means 10× and above
  (20 dB): a 10k in parallel with a 1k collapses to the 1k.
- **Pole / zero threshold** — a pole or zero is dropped when it is more than
  this many times the reference frequency.
- **Reference** — judge poles/zeros against the **dominant pole/zero**, or
  against the **unity-gain bandwidth** (drops everything beyond a multiple of
  the crossover frequency).

### Component values

Values use an SI-suffix dropdown (k, M, G, m, µ, n, p, f) so the prefix is
picked from a list rather than typed. The **size (dB)** field shifts a
component's estimate up/down in 10 dB steps for pruning purposes (mark a
resistor as "really 100× bigger than its label" without changing the symbol).

### Parasitics and the supply rail

Passives carry optional parasitics, **off by default**: a resistor's parallel
`Cpar` and series `Lser`; a capacitor's `Rser` / `Lser` (ESR / ESL) and leakage
`Rpar`; an inductor's winding `Rser`, self-`Cpar` and core-loss `Rpar`. A
transformer (`T`) has the standard `Lp`, `Ls` (turns ratio `n = sqrt(Ls/Lp)`)
and coupling `k`, plus winding `Rp` / `Rs` and inter-winding `Cps`.

A **VDD** symbol is a bare supply rail with no value of its own: its voltage is
set per analysis in the **DC operating point** card's *DC analysis options*
dialog, so any number of VDD symbols can be placed and they are all one rail.

### Frequency sweep and term ranking

Every transfer-like card uses the standard SPICE AC-sweep controls: **start** /
**stop** frequency, interval type (**decade**, **octave** or **linear**) and
**points per interval**. The sweep drives the plots *and* the low-entropy
ranking: a term is judged by its worst-case magnitude anywhere in the band, so
a term negligible at low frequency but dominant at high frequency is kept.

## File format

The native format is `.envlp` XML, with the electrical netlist and the visual
schematic stored in separate sections. Legacy `.scx` files are a small
line-based text format (`envlp 1` header: `comp`, `param`, `wire`, `netlabel`,
`req`, `card`); they still open and are converted to XML on save. In both
formats net topology is derived from wire geometry at analyze time, so files
stay geometry-based and diffable. The `req` line carries the engine switches
and the sweep; `card` lines configure the analysis stack and round-trip
verbatim.

LTspice `.asc` schematics can also be opened directly. The importer carries
over the common primitive symbols (R, C, L, V, I, diodes, MOSFETs/BJTs,
grounds and basic op-amps), values, model W/L fields, wires, named flags and an
`.ac` sweep, then writes the result in `.envlp` XML when saved.

## Repository layout

- `src/core/` — engine: netlist → MNA → Bareiss determinants → prune → print
  (static lib `envlpcore`, no GUI deps)
- `src/app/` — wxWidgets GUI (`ENVLP`)
- `src/web/` — the same engine behind a C ABI, for the browser build
- `examples/` — sample circuits
- `resources/` — the vendored MathJax and Plotly bundles, the icon, the
  `.desktop` file
- `tools/` — the dependency builder (`build_deps.sh`), the WebAssembly build
  (`build_web.sh`), and the packaging scripts (`make_dist.sh` for Linux/macOS,
  `make_portable.ps1` for Windows)
- `web/` — the browser front-end (see `web/README.md`)
