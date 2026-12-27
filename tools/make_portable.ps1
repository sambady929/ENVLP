# Assemble a self-contained, no-install Windows package for ENVLP.
#
#   powershell -ExecutionPolicy Bypass -File tools/make_portable.ps1
#
# Produces dist/ENVLP-<version>-win64/ containing ENVLP.exe, every runtime
# DLL it needs (found transitively with objdump), the example circuits and a
# README. Copy that folder anywhere (including a USB stick) and run ENVLP.exe
# -- nothing needs to be installed.
#
# The MinGW runtime DLLs come from the MSYS2 UCRT64 tree; the list is computed,
# not hard-coded, so it stays correct if a dependency changes.
[CmdletBinding()]
param(
    [string]$BuildDir = "build",
    [string]$DistDir  = "dist",
    [string]$MsysBin  = "C:\msys64\ucrt64\bin",
    [string]$Objdump  = "C:\msys64\ucrt64\bin\objdump.exe",
    [string]$Strip    = "C:\msys64\ucrt64\bin\strip.exe",
    [string]$Config   = "Release",
    # Optional code-signing material (see tools/sign.ps1).
    [string]$Pfx,
    [string]$Password,
    [string]$Cert,
    [string]$Key
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root
# Make the MSYS2 toolchain (cmake, ninja, strip, objdump) findable whether we
# are run from an MSYS2 shell or a plain PowerShell / CI step.
$env:PATH = "$MsysBin;$env:PATH"

if (-not (Test-Path $Objdump)) { throw "objdump not found at $Objdump" }

# --- build ------------------------------------------------------------------
# Single-config Ninja: set the build type at configure time and do NOT pass
# --config to the build step (that is a multi-config/Visual Studio concept).
$buildTypeArg = "-DCMAKE_BUILD_TYPE=" + $Config
cmake -S . -B $BuildDir $buildTypeArg
if ($LASTEXITCODE -ne 0) { throw "cmake configure failed" }
cmake --build $BuildDir
if ($LASTEXITCODE -ne 0) { throw "build failed" }

$exe = Join-Path $BuildDir "bin/ENVLP.exe"
if (-not (Test-Path $exe)) { throw "ENVLP.exe not found at $exe" }

# --- version ----------------------------------------------------------------
$ver = (Select-String -Path CMakeLists.txt -Pattern 'project\(ENVLP VERSION\s+([0-9.]+)').Matches[0].Groups[1].Value
if (-not $ver) { $ver = "0.0.0" }
$outDir = Join-Path $DistDir "ENVLP-$ver-win64"
if (Test-Path $outDir) { Remove-Item $outDir -Recurse -Force }
New-Item -ItemType Directory -Path $outDir -Force | Out-Null

# --- resolve the DLL closure ------------------------------------------------
function Get-Imports([string]$path) {
    & $Objdump -p $path 2>$null |
        Select-String "DLL Name" |
        ForEach-Object { ($_ -replace '.*DLL Name:\s*', '').Trim() }
}

$seen  = @{}
$queue = New-Object System.Collections.Queue
foreach ($d in Get-Imports $exe) { $queue.Enqueue($d) }
while ($queue.Count -gt 0) {
    $d = $queue.Dequeue()
    if ($seen.ContainsKey($d)) { continue }
    $seen[$d] = $true
    $f = Join-Path $MsysBin $d
    if (Test-Path $f) {
        foreach ($x in Get-Imports $f) {
            if (-not $seen.ContainsKey($x)) { $queue.Enqueue($x) }
        }
    }
}

# Only ship DLLs that actually live in the MSYS2 tree; the rest are Windows
# system DLLs that are always present.
$bundled = $seen.Keys | Where-Object { Test-Path (Join-Path $MsysBin $_) } |
           Sort-Object

Copy-Item $exe $outDir
# Strip the debug/symbol tables: the executable is ~85 MB unstripped because
# GiNaC/CLN are linked in statically, and ~5 MB after stripping.
if (Test-Path $Strip) {
    & $Strip (Join-Path $outDir "ENVLP.exe")
    if ($LASTEXITCODE -ne 0) { Write-Warning "strip failed; shipping unstripped" }
}
foreach ($d in $bundled) { Copy-Item (Join-Path $MsysBin $d) $outDir }

# --- typesetting engine -----------------------------------------------------
# The Math tab runs MathJax inside the WebView; the bundle ships next to the
# executable (the panel falls back to its built-in renderer without it).
$mj = Join-Path $BuildDir "bin/mathjax"
if (Test-Path $mj) {
    Copy-Item $mj (Join-Path $outDir "mathjax") -Recurse
} else {
    Write-Warning "mathjax/ not found under $mj; the Math tab will use the fallback renderer"
}
# Plotly for the plots tab (again loaded from disk at run time).
$pl = Join-Path $BuildDir "bin/plotly"
if (Test-Path $pl) {
    Copy-Item $pl (Join-Path $outDir "plotly") -Recurse
} else {
    Write-Warning "plotly/ not found under $pl; the plots tab will use the fallback painter"
}
# WebView2Loader.dll is loaded dynamically by wxWidgets, so the import scan
# above does not see it -- but without it the web view silently falls back to
# the legacy IE engine, where MathJax cannot run at all.
$wv2 = Join-Path $BuildDir "bin/WebView2Loader.dll"
if (Test-Path $wv2) {
    Copy-Item $wv2 $outDir
} else {
    Write-Warning "WebView2Loader.dll not found; the Math tab will fall back to the built-in renderer"
}
# The application icon, also used as the window/taskbar icon on platforms with
# no icon resource.
$icon = "resources/ENVLP.png"
if (Test-Path $icon) {
    Copy-Item $icon $outDir
}

# --- the browser build ------------------------------------------------------
# The same engine compiled to WebAssembly, ready to be uploaded to a website
# (see web/README.md). It is a separate, static copy of the app.
if (Test-Path "web/envlp.js") {
    $webOut = Join-Path $outDir "web"
    if (Test-Path $webOut) { Remove-Item $webOut -Recurse -Force }
    New-Item -ItemType Directory -Path $webOut -Force | Out-Null
    foreach ($f in @("index.html", "style.css", "app.js", "editor.js",
                     "envlp.js", "envlp.wasm", "README.md")) {
        $p = Join-Path "web" $f
        if (Test-Path $p) { Copy-Item $p $webOut }
    }
    foreach ($d in @("mathjax", "plotly", "examples")) {
        $p = Join-Path "web" $d
        if (Test-Path $p) { Copy-Item $p (Join-Path $webOut $d) -Recurse }
    }
    Copy-Item "web/wordpress" (Join-Path $webOut "wordpress") -Recurse -ErrorAction SilentlyContinue
}

# --- optional signing -------------------------------------------------------
# Pass -Pfx (and -Password) or -Cert/-Key to Authenticode-sign ENVLP.exe. A
# certificate that chains to a trusted CA is what removes the SmartScreen
# "Windows protected your PC" warning on other machines. See tools/sign.ps1.
if ($Pfx -or $Cert) {
    $signArgs = @("-File", "tools/sign.ps1", "-Files",
                  (Join-Path $outDir "ENVLP.exe"))
    if ($Pfx)   { $signArgs += @("-Pfx", $Pfx) }
    if ($Password) { $signArgs += @("-Password", $Password) }
    if ($Cert)  { $signArgs += @("-Cert", $Cert) }
    if ($Key)   { $signArgs += @("-Key", $Key) }
    # signArgs already begins with "-File tools/sign.ps1 ...": passing -File
    # again here made powershell.exe treat the second -File as the script path.
    powershell -ExecutionPolicy Bypass @signArgs
    if ($LASTEXITCODE -ne 0) { throw "signing failed" }
}

# --- example circuits + a short readme --------------------------------------
if (Test-Path "examples") {
    Copy-Item "examples" (Join-Path $outDir "examples") -Recurse
}

$readme = @"
ENVLP $ver -- portable Windows build (64-bit)
=============================================

Run ENVLP.exe. Nothing needs to be installed: the compiler runtime and the
GUI/maths libraries ship in this folder. You can copy it to a USB stick.

  ENVLP.exe        the program
  *.dll            bundled runtimes (wxWidgets, GiNaC, CLN/GMP, Lua, MinGW)
  WebView2Loader.dll  lets the app use the Chromium (WebView2) web view
  ENVLP.png        the application icon
  mathjax/         MathJax typesetting engine for the "Results" tab
  examples/        example schematics (*.envlp and legacy *.scx)
  web/             the same engine compiled to WebAssembly: upload this
                   directory to a web server to run ENVLP in the browser
                   (see web/README.md for the deployment notes)

Notes
-----
* The typeset "Results" tab uses the Microsoft Edge WebView2 runtime, which
  is already present on Windows 10/11. On a machine without it, use the
  "Results (Text)" tab; everything else works normally.
* Circuit files use the .envlp XML text format. Legacy .scx files still open.
* MathJax (mathjax/) is (c) The MathJax Consortium, licensed under Apache-2.0.
* WebView2Loader.dll is (c) Microsoft, distributed under the WebView2 SDK
  license.
"@
Set-Content -Path (Join-Path $outDir "README.txt") -Value $readme

$size = (Get-ChildItem $outDir -Recurse -File | Measure-Object Length -Sum).Sum
Write-Host ("Wrote {0}  ({1} files, {2:N1} MB)" -f $outDir,
            (Get-ChildItem $outDir -Recurse -File).Count, ($size / 1MB))

# --- the zip ----------------------------------------------------------------
# One file to upload or attach to a release.
$zip = Join-Path $DistDir "ENVLP-$ver-win64.zip"
if (Test-Path $zip) { Remove-Item $zip -Force }
Compress-Archive -Path (Join-Path $outDir "*") -DestinationPath $zip -CompressionLevel Optimal
$zipSize = (Get-Item $zip).Length
Write-Host ("Wrote {0}  ({1:N1} MB)" -f $zip, ($zipSize / 1MB))
