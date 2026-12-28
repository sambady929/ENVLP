/* The analysis side of the page: boot the WebAssembly module, drive the
 * analysis cards, and typeset / plot the result. The schematic editor lives in
 * editor.js and shares the same module instance.
 */
'use strict';

/* The build id: bump it whenever the front-end or the engine changes, so a
 * browser never mixes an old envlp.js with a new envlp.wasm (or keeps a
 * stale copy of either). */
const BUILD = '196';

const $ = (id) => document.getElementById(id);
// Bundled model libraries: the generic 1.8 V pair, the legacy educational
// cards (Baker/CMOSedu level 3 + BSIM4), and three openly licensed PDK
// extractions (SKY130, gf180mcu, ASAP7). Every file that loads contributes
// its .model cards to one text blob for the core parser; missing files are
// simply skipped. The dropdowns are filled from what actually parsed.
let MODEL_LIB_TEXT = '';
const MODEL_LIBS = [
  'examples/models.lib',
  'examples/models_legacy.lib',
  'examples/models_sky130.lib',
  'examples/models_gf180mcu.lib',
  'examples/models_asap7.lib',
];
// Bundled technology nodes. One selection covers the whole circuit -- the
// NMOS/PMOS pair, plus the BJT defaults for processes that ship them (a
// design does not mix technology nodes, and neither does this dropdown).
// Entries whose model cards are not present in the fetched libraries stay
// out of the dropdown.
const TECH_NODES = [
  { id: '1um', label: '1um (level 3, 5 V)', n: 'nmos_1u', p: 'pmos_1u' },
  { id: '50nm', label: '50nm (BSIM4, 1 V)', n: 'nmos_50n', p: 'pmos_50n' },
  { id: 'sky130', label: 'SKY130 1.8V', n: 'sky130_nfet_01v8', p: 'sky130_pfet_01v8',
    bn: 'sky130_npn_05v5', bp: 'sky130_pnp_05v5' },
  { id: 'gf180', label: 'GF180 3.3V', n: 'gf180_nmos_3v3', p: 'gf180_pmos_3v3',
    bn: 'gf180_npn', bp: 'gf180_pnp' },
  { id: 'asap7', label: 'ASAP7 RVT (7nm)', n: 'asap7_nmos_rvt', p: 'asap7_pmos_rvt' },
];
function populateTechSelect(text) {
  const sel = $('tech_node');
  if (!sel) return;
  const keep = sel.value;
  const names = new Set();
  const re = /\.model\s+(\S+)\s+(nmos|pmos|npn|pnp)/gi;
  let m;
  while ((m = re.exec(text))) names.add(m[1].toLowerCase());
  sel.innerHTML = '';
  const add = (value, label) => {
    const o = document.createElement('option');
    o.value = value;
    o.textContent = label;
    sel.appendChild(o);
  };
  add('', '(generic 1.8 V defaults)');
  for (const t of TECH_NODES)
    if (names.has(t.n.toLowerCase()) && names.has(t.p.toLowerCase()))
      add(t.id, t.label);
  if ([...sel.options].some((o) => o.value === keep)) sel.value = keep;
}
Promise.all(MODEL_LIBS.map((u) =>
    fetch(u).then((r) => (r.ok ? r.text() : '')).catch(() => '')))
  .then((parts) => {
    MODEL_LIB_TEXT = parts.filter(Boolean).join('\n');
    populateTechSelect(MODEL_LIB_TEXT);
  });

function setStatus(msg, err) {
  const s = $('status');
  if (!s) return;
  s.textContent = msg || '';
  s.className = 'status' + (err ? ' err' : '');
}

/* ------------------------------------------------------------- the call --- */
function options() {
  const kind = $('kind').value;
  let output = $('output').value.trim();
  // The differential analysis measures an output port: two nodes, given as
  // V(a)-V(b) -- the way the app's out+ / out- fields compose.
  if (kind === 'Differential') {
    const p = $('out_p').value.trim(), n = $('out_n').value.trim();
    if (p || n) output = 'V(' + p + ')' + (n ? '-V(' + n + ')' : '');
  }
  // The technology selection resolves to concrete model names; with nothing
  // selected (or the libraries not loaded) the backend's generic defaults
  // apply.
  const tech = TECH_NODES.find((t) => t.id === ($('tech_node') || {}).value) || {};
  return {
    kind: kind,
    input: $('input').value.trim(),
    output: output,
    port_p: $('port_p').value.trim(), port_n: $('port_n').value.trim(),
    // The reference amplifier: the part whose gain is set to zero to break
    // the loop (the loop-gain analysis calls it the probe).
    probe: $('probe').value.trim(),
    f0: parseFloat($('f0').value) || 1,
    f1: parseFloat($('f1').value) || 1e9,
    points: parseInt($('points').value, 10) || 10,
    sweep: $('sweep_type').value,
    t_step: pyNum($('tstep').value) || 1e-6,
    t_stop: pyNum($('tstop').value) || 1e-3,
    t_start: 0,
    dc_mode: parseInt($('dc_mode').value, 10) || 1,
    vdd: parseFloat($('vdd').value) || 5,
    vthn: parseFloat($('vthn').value) || 0.6,
    vthp: parseFloat($('vthp').value) || 0.6,
    prune: $('prune').checked,
    approx_factor: $('approx_factor').checked,
    assume_saturation: $('assume_sat').checked,
    use_lib: $('use_lib').checked,
    lib_text: $('use_lib').checked ? MODEL_LIB_TEXT : '',
    nmos_model: tech.n || 'nmos_1p8',
    pmos_model: tech.p || 'pmos_1p8',
    bjt_n_model: tech.bn || '',
    bjt_p_model: tech.bp || '',
    bias_from_dc: $('bias_dc') ? $('bias_dc').checked : false,
    // The low-entropy thresholds
    comp_ratio: parseFloat($('comp_ratio').value) || 10,
    pz_ratio: parseFloat($('pz_ratio').value) || 1000,
    pole_ref: $('pole_ref').value,
    // the operating point
    uncox: parseFloat($('uncox').value) || 200e-6,
    upcox: parseFloat($('upcox').value) || 100e-6,
    include_clm: $('include_clm').checked,
  };
}

/* ------------------------------------------------- which options apply --- */
//
// Every option field carries the list of analyses that need it, so the panel
// shows exactly what the chosen analysis uses -- and nothing else. (The
// operating point is not one of them: it is a property of the circuit, so it
// has its own section below the analysis options.)
function applyKind() {
  const k = $('kind').value;
  document.querySelectorAll('[data-kinds]').forEach((el) => {
    const kinds = (el.getAttribute('data-kinds') || '').split(/\s+/);
    el.hidden = kinds.indexOf(k) < 0;
  });
  // The DC operating-point options are circuit characteristics, not a
  // property of one analysis. Keep them available at the bottom of the panel
  // so the same regions are used by a DC report and by transient.
  // The DC model decides which of its fields apply: the square law has the
  // uCox pair and the saturation switch, the gm/Id mode the CLM switch.
  const mode = parseInt($('dc_mode').value, 10) === 2 ? 'square' : 'gmoverid';
  document.querySelectorAll('#dcbox [data-mode]').forEach((el) => {
    el.hidden = el.getAttribute('data-mode') !== mode;
  });
  const pm = $('plot-mode');
  if (pm) {
    const transient = k === 'Transient';
    pm.disabled = transient;
    if (transient) pm.value = 'time';
    else if (pm.value === 'time') pm.value = 'bode';
  }
}
$('dc_mode').addEventListener('change', applyKind);

// A document carries its own supply/process defaults. Apply them when it is
// opened so a saved bias example is solved with the values it was drawn for.
window.applyDocumentTech = (t) => {
  if (!t) return;
  const set = (id, v) => { const el = $(id); if (el && v != null) el.value = String(v); };
  set('vdd', t.vdd);
  set('vthn', t.vthn);
  set('vthp', t.vthp);
  set('uncox', t.uncox);
  set('upcox', t.upcox);
  set('dc_mode', t.dc_mode);
  if ($('assume_sat')) $('assume_sat').checked = !!t.assume_saturation;
  if ($('include_clm')) $('include_clm').checked = !!t.include_clm;
  applyKind();
};


let last = null;   // the last analysis result

function scheduleAnalysisRefresh() {
  // Editing the schematic only changes the document. DC/transient (and every
  // other analysis) waits for an explicit "Run analysis"; silently re-solving
  // while a value or waveform field is being edited is surprising and can
  // trigger a long transient on every keystroke/blur. Intentionally empty.
}
window.scheduleAnalysisRefresh = scheduleAnalysisRefresh;

function run() {
  const scx = docSerialize();
  if (!scx.trim()) { setStatus('nothing to analyse', true); return; }
  const btn = $('run');
  btn.disabled = true;
  setStatus('solving…');
  // let the browser paint the "solving" state before the (synchronous) solve
  setTimeout(() => {
    try {
      const res = JSON.parse(callStr2('envlp_run', scx, JSON.stringify(options())));
      if (!res.ok) {
        // A failed run must not leave the previous result (or its plot) up,
        // looking like the answer to this analysis.
        last = null;
        $('report').textContent = res.error || 'analysis failed';
        $('math').innerHTML = '';
        drawPlot();
        setStatus(res.error, true);
        return;
      }
      last = res;
      render(res);
      setStatus('');
    } catch (e) {
      // A thrown solver call is just as invalid as an ok:false result: do not
      // leave the previous plot up as if it answered this run.
      last = null;
      const msg = String((e && e.message) || e);
      $('report').textContent = msg;
      $('math').innerHTML = '';
      drawPlot();
      setStatus(msg, true);
    } finally {
      btn.disabled = false;
    }
  }, 20);
}
window.runAnalysis = run;

/* ---------------------------------------------------------- the results --- */
function render(res) {
  const isTime = !!(res.plot && res.plot.type === 'time');
  const pm = $('plot-mode');
  if (pm) {
    pm.disabled = isTime;
    if (isTime) pm.value = 'time';
    else if (pm.value === 'time') pm.value = 'bode';
  }
  $('report').textContent = res.report || res.summary || '';

  const math = $('math');
  math.innerHTML = '';
  if (res.latex) {
    const d = document.createElement('div');
    d.className = 'line head';
    d.textContent = '\\[ ' + res.latex + ' \\]';
    math.appendChild(d);
  }
  (res.latex_report || '').split('\n').forEach((line) => {
    const t = line.replace(/\s+$/, '');
    if (!t) return;
    const d = document.createElement('div');
    d.className = 'line';
    if (t.endsWith(':') && t.indexOf('\\') < 0) d.textContent = t;
    else d.textContent = '\\[ \\displaystyle ' + t + ' \\]';
    math.appendChild(d);
  });
  if (window.MathJax && MathJax.typesetPromise) {
    MathJax.typesetPromise([math]).catch(() => {});
  }
  drawPlot();
}

/* ------------------------------------------------------------- the plot --- */
function currentSeries() {
  if (!last) return null;
  const p = last.plot || {};
  if (p.type === 'time') {
    return { time: true, t: p.t || [], y: p.y || [], label: p.label || '' };
  }
  const f = p.f || [], mag = p.mag || [], ph = p.phase || [];
  // A noise result carries magnitude only (no phase track): clamp on the
  // arrays that exist, or the empty phase would zero the whole series and
  // the pane would claim "no waveform to plot".
  const n = ph.length ? Math.min(f.length, mag.length, ph.length)
                      : Math.min(f.length, mag.length);
  return { f: f.slice(0, n), mag: mag.slice(0, n), ph: ph.slice(0, n) };
}

function figureForTime(s) {
  return {
    traces: [{
      x: s.t, y: s.y, mode: 'lines', type: 'scatter',
      name: s.label, line: { color: '#2f6fed', width: 2 },
    }],
    layout: {
      title: { text: s.label + ' vs time' },
      showlegend: false,
      xaxis: { title: { text: 'time [s]' }, type: 'linear' },
      yaxis: { title: { text: s.label }, type: 'linear' },
      margin: { l: 70, r: 20, t: 40, b: 45 },
    },
  };
}

function nicholsWrapPhase(ph) {
  let p = ((ph % 360) + 360) % 360;
  if (p > 0) p -= 360;
  return p;
}

function nicholsSegments(traces, pts, style) {
  let seg = [];
  const flush = () => {
    if (seg.length > 1) {
      traces.push(Object.assign({}, style, {
        x: seg.map((p) => p.x),
        y: seg.map((p) => p.y),
        customdata: seg.map((p) => p.cd || null),
      }));
    }
    seg = [];
  };
  for (const p of pts) {
    if (seg.length && Math.abs(p.x - seg[seg.length - 1].x) > 180) flush();
    seg.push(p);
  }
  flush();
}

function nicholsGrid() {
  const traces = [];
  const style = {
    mode: 'lines', type: 'scatter', line: { color: '#d8dcea', width: 0.8 },
    hoverinfo: 'skip', showlegend: false,
  };
  const point = (re, im) => {
    const mag = Math.hypot(re, im);
    if (!(mag > 1e-12)) return null;
    return { x: nicholsWrapPhase(Math.atan2(im, re) * 180 / Math.PI),
             y: 20 * Math.log10(mag) };
  };
  const circle = (cx, cy, r) => {
    const pts = [];
    for (let i = 0; i <= 720; i++) {
      const th = 2 * Math.PI * i / 720;
      const p = point(cx + r * Math.cos(th), cy + r * Math.sin(th));
      if (p) pts.push(p);
    }
    nicholsSegments(traces, pts, style);
  };

  // Closed-loop magnitude contours (M circles), including the M = 0 dB line
  // Re(L) = -1/2.
  for (const dB of [-20, -12, -6, -3, -1, 0, 1, 3, 6, 12, 20]) {
    const m = Math.pow(10, dB / 20);
    if (Math.abs(m - 1) < 1e-9) {
      const pts = [];
      for (let i = -80; i <= 80; i++) {
        const y = i === 0 ? 0 : Math.sign(i) * Math.pow(10, -2 + 4 * Math.abs(i) / 80);
        const p = point(-0.5, y);
        if (p) pts.push(p);
      }
      nicholsSegments(traces, pts, style);
    } else {
      const cx = m * m / (1 - m * m);
      const r = m / Math.abs(1 - m * m);
      circle(cx, 0, r);
    }
  }

  // Closed-loop phase contours (N circles). They pass through 0 and -1.
  for (const deg of [-150, -120, -90, -60, -30, 30, 60, 90, 120, 150]) {
    const a = deg * Math.PI / 180;
    const c = Math.cos(a);
    let cy = 0, r = 0.5;
    if (Math.abs(c) > 1e-9) {
      const t = Math.sin(a) / c;
      cy = 1 / (2 * t);
      r = Math.sqrt(0.25 + 1 / (4 * t * t));
    }
    circle(-0.5, cy, r);
  }
  return traces;
}

function figureFor(mode, s) {
  const title = last ? last.title : '';
  if (mode === 'nyquist') {
    const re = [], im = [], cd = [];
    for (let i = 0; i < s.f.length; i++) {
      const m = Math.pow(10, s.mag[i] / 20), r = s.ph[i] * Math.PI / 180;
      re.push(m * Math.cos(r)); im.push(m * Math.sin(r));
      cd.push([s.f[i], s.mag[i], s.ph[i]]);
    }
    return {
      traces: [
        { x: re, y: im, customdata: cd, mode: 'lines', type: 'scatter',
          name: 'H(jw)', line: { color: '#c82828', width: 2 },
          hovertemplate: 'Re = %{x:.3g}   Im = %{y:.3g}<br>|H| = %{customdata[1]:.2f} dB   phase = %{customdata[2]:.1f} deg<br>f = %{customdata[0]:.4g} Hz<extra></extra>' },
        { x: [-1], y: [0], mode: 'markers', type: 'scatter', name: '-1',
          marker: { color: '#c82828', size: 9, symbol: 'x' },
          hovertemplate: 'critical point (-1, 0)<extra></extra>' },
      ],
      layout: {
        title: { text: title }, xaxis: { title: { text: 'Re' } },
        yaxis: { title: { text: 'Im' }, scaleanchor: 'x', scaleratio: 1 },
        showlegend: false, margin: { l: 60, r: 20, t: 40, b: 45 },
      },
    };
  }
  if (mode === 'nichols') {
    const pts = [];
    // A Nichols chart is read around the crossover region. Keep a standard
    // window instead of letting one very low-gain tail compress the whole
    // grid into a few pixels.
    const mLo = -50, mHi = 30;
    for (let i = 0; i < s.f.length; i++) {
      const Lm = Math.pow(10, s.mag[i] / 20);
      const Lr = Lm * Math.cos(s.ph[i] * Math.PI / 180);
      const Li = Lm * Math.sin(s.ph[i] * Math.PI / 180);
      const dr = 1 + Lr, di = Li, d2 = dr * dr + di * di;
      let gdb = 0, gph = 0;
      if (d2 > 0) {
        const gr = (Lr * dr + Li * di) / d2, gi = (Li * dr - Lr * di) / d2;
        gdb = 20 * Math.log10(Math.hypot(gr, gi));
        gph = Math.atan2(gi, gr) * 180 / Math.PI;
      }
      pts.push({
        x: nicholsWrapPhase(s.ph[i]), y: s.mag[i],
        cd: [s.f[i], gdb, gph],
      });
    }
    const curve = [];
    nicholsSegments(curve, pts, {
      mode: 'lines', type: 'scatter', name: 'H(jw)',
      line: { color: '#2b8a3e', width: 2.2 },
      hovertemplate: 'open loop |H| = %{y:.2f} dB   phase = %{x:.1f} deg<br>closed loop |G| = %{customdata[1]:.2f} dB   phase = %{customdata[2]:.1f} deg<br>f = %{customdata[0]:.4g} Hz<extra></extra>',
    });
    return {
      traces: nicholsGrid().concat(curve),
      layout: {
        title: { text: title },
        xaxis: { title: { text: 'phase [deg]' }, range: [-360, 0] },
        yaxis: { title: { text: '|H| [dB]' }, range: [mLo, mHi] },
        showlegend: false, margin: { l: 60, r: 20, t: 40, b: 45 },
      },
    };
  }
  if (mode === 'noise') {
    return {
      traces: [{ x: s.f, y: s.mag, mode: 'lines', type: 'scatter', name: 'S',
                 line: { color: '#c82828', width: 2 },
                 hovertemplate: 'f = %{x:.4g} Hz<br>S = %{y:.2f} dB<extra></extra>' }],
      layout: { title: { text: title }, xaxis: { title: { text: 'f [Hz]' }, type: 'log' },
                yaxis: { title: { text: 'S [dB]' } }, showlegend: false,
                margin: { l: 60, r: 20, t: 40, b: 45 } },
    };
  }
  return {
    traces: [
      { x: s.f, y: s.mag, mode: 'lines', type: 'scatter', name: '|H| dB',
        line: { color: '#c82828', width: 2 }, xaxis: 'x', yaxis: 'y',
        hovertemplate: 'f = %{x:.4g} Hz<br>|H| = %{y:.2f} dB<extra></extra>' },
      { x: s.f, y: s.ph, mode: 'lines', type: 'scatter', name: 'phase',
        line: { color: '#285ac8', width: 2 }, xaxis: 'x2', yaxis: 'y2',
        hovertemplate: 'f = %{x:.4g} Hz<br>phase = %{y:.1f} deg<extra></extra>' },
    ],
    layout: {
      title: { text: title },
      grid: { rows: 2, columns: 1, pattern: 'independent', roworder: 'top to bottom' },
      showlegend: false,
      xaxis: { title: { text: 'f [Hz]' }, type: 'log' },
      yaxis: { title: { text: '|H| [dB]' } },
      xaxis2: { title: { text: 'f [Hz]' }, type: 'log' },
      yaxis2: { title: { text: 'phase [deg]' } },
      margin: { l: 60, r: 20, t: 40, b: 45 },
    },
  };
}

// Plotly's calls are asynchronous. Queue them so a fast second analysis cannot
// race the first one's newPlot/react, and so a "no plot" message is applied
// after any graph that was still being drawn.
let plotQueue = Promise.resolve();
let lastPlotWasTime = null;

function drawPlot() {
  const s = currentSeries();
  const el = $('plot');
  const empty = !s || (s.time ? !s.t.length : !s.f.length);
  if (empty) {
    plotQueue = plotQueue.then(() => {
      // Purge the graph state too: a later analysis must start from a clean
      // node rather than react to a graph whose DOM is gone.
      if (window.Plotly) { try { Plotly.purge(el); } catch (e) { /* not a graph */ } }
      el.innerHTML = '<p class="status">this analysis has no waveform to plot</p>';
    }).catch(() => { /* the next analysis still gets a chance */ });
    return;
  }

  const fig = s.time ? figureForTime(s) : figureFor($('plot-mode').value, s);
  const wasTime = lastPlotWasTime;
  lastPlotWasTime = !!s.time;
  plotQueue = plotQueue.then(() => {
    // Bode and time-domain plots have different axes and trace counts. A
    // react() from one to the other can leave the old axes/traces behind, so
    // switch modes with a clean Plotly node.
    if (wasTime !== null && wasTime !== !!s.time) {
      if (window.Plotly) { try { Plotly.purge(el); } catch (e) { /* no graph */ } }
      el.innerHTML = '';
    }
    // react() updates the graph in place and needs its existing DOM. Only a
    // fresh plot may clear the container; clearing it before react() is what
    // left the pane blank on every run after the first.
    if (window.Plotly && el._fullLayout && el.children.length) {
      return Plotly.react(el, fig.traces, fig.layout,
                          { responsive: true, displaylogo: false });
    }
    // A purged node, or the "no plot" message, has no graph to react to.
    if (window.Plotly) { try { Plotly.purge(el); } catch (e) { /* not a graph */ } }
    el.innerHTML = '';
    return Plotly.newPlot(el, fig.traces, fig.layout,
                          { responsive: true, displaylogo: false });
  }).catch(() => { /* the next analysis still gets a chance */ });
}

// The plot follows its pane when the layout changes (the gutters).
window.addEventListener('resize', () => {
  const el = $('plot');
  if (window.Plotly && el && el.children.length) {
    try { Plotly.Plots.resize(el); } catch (e) { /* no plot yet */ }
  }
});

/* ----------------------------------------------------------- the exports --- */
function blobFromDataURL(url) {
  const comma = url.indexOf(',');
  const mime = comma > 5
    ? url.slice(5, comma).split(';')[0]
    : 'application/octet-stream';
  const binary = atob(url.slice(comma + 1));
  const bytes = new Uint8Array(binary.length);
  for (let i = 0; i < binary.length; ++i) bytes[i] = binary.charCodeAt(i);
  return new Blob([bytes], { type: mime });
}

// The object URL of the most recent export, revoked when the next one is
// created so repeated exports do not leak blobs.
let lastExportUrl = null;

async function saveBlob(name, blob, mime, ext) {
  // A Blob URL + anchor download is the one path that works consistently in
  // Chrome, Firefox, Edge and Safari. The File System Access picker rejects
  // in embedded/restricted contexts and could leave the user with no file at
  // all, so use the normal browser download/save flow here.
  void mime;
  void ext;
  // Revoke the previous export's URL: the preview that pointed at it is
  // replaced by this export, and leaking the URL keeps the full-size blob
  // (and its encoded image) alive for the whole session.
  if (lastExportUrl) {
    try { URL.revokeObjectURL(lastExportUrl); } catch (e) { /* already gone */ }
  }
  const objectUrl = URL.createObjectURL(blob);
  lastExportUrl = objectUrl;
  const a = document.createElement('a');
  a.href = objectUrl;
  a.download = name;
  document.body.appendChild(a);
  a.click();
  setTimeout(() => a.remove(), 10000);
  setStatus('exporting ' + name);
  return objectUrl;
}

function downloadDataURL(name, url) {
  // Convert to a Blob URL instead of handing a data: URL to the download
  // attribute -- some browsers open or silently ignore that form.
  const comma = url.indexOf(',');
  // Strip the ";base64" marker: the MIME type alone is the valid part.
  const mime = comma > 5 ? url.slice(5, comma).split(';')[0]
                         : 'application/octet-stream';
  const binary = atob(url.slice(comma + 1));
  const bytes = new Uint8Array(binary.length);
  for (let i = 0; i < binary.length; ++i) bytes[i] = binary.charCodeAt(i);
  const objectUrl = URL.createObjectURL(new Blob([bytes], { type: mime }));
  const a = document.createElement('a');
  a.href = objectUrl;
  a.download = name;
  document.body.appendChild(a);
  a.click();
  a.remove();
  setTimeout(() => URL.revokeObjectURL(objectUrl), 1500);
}

function captureSchematicFrame() {
  const c = canvas();
  if (!c || !c.width || !c.height) return null;
  const comps = (ED.doc.components || []).filter((x) => x.bbox);
  if (!comps.length) return null;

  let x0 = Infinity, y0 = Infinity, x1 = -Infinity, y1 = -Infinity;
  const include = (x, y) => {
    x0 = Math.min(x0, x); y0 = Math.min(y0, y);
    x1 = Math.max(x1, x); y1 = Math.max(y1, y);
  };
  for (const cpt of comps) {
    const off = Math.max(Math.abs(Number(cpt.label_dx) || 0),
                         Math.abs(Number(cpt.label_dy) || 0),
                         Math.abs(Number(cpt.value_dx) || 0),
                         Math.abs(Number(cpt.value_dy) || 0));
    const pad = off > 0 ? off + 55 : 0;
    include(cpt.bbox[0] - pad, cpt.bbox[1] - pad);
    include(cpt.bbox[2] + pad, cpt.bbox[3] + pad);
  }
  for (const w of ED.doc.wires || [])
    for (const p of w.pts || []) include(p[0], p[1]);
  for (const l of ED.doc.labels || []) {
    if (!Number.isFinite(l.x) || !Number.isFinite(l.y)) continue;
    // The text is centred on (x, y): give the inclusion box the name's real
    // width so a long net name is not sheared out of the export.
    const lw = Math.max(30, 6 * String(l.name || '').length);
    include(l.x - lw, l.y - 13);
    include(l.x + lw, l.y + 13);
  }
  if (!isFinite(x0)) return null;

  const oldZoom = ED.zoom;
  const oldPan = { x: ED.pan.x, y: ED.pan.y };
  const oldGrid = ED.showGrid;
  const oldSelection = new Set(ED.selection);
  const oldTool = ED.tool;
  ED.exportMode = true;
  ED.showGrid = false;
  ED.selection.clear();
  ED.tool = 'select';

  // Render into an offscreen target whose dimensions follow the circuit's own
  // aspect ratio. This avoids the wide/high letterbox margins of the visible
  // canvas and gives small schematics a useful pixel size. The long side is
  // capped at 2000 px: enough for a crisp export (the SVG wraps this same
  // raster) without multi-megabyte canvases.
  const worldW = Math.max(1, x1 - x0);
  const worldH = Math.max(1, y1 - y0);
  const worldPad = 28;
  const scale = Math.max(0.5, Math.min(8,
    Math.max(700, Math.min(2000,
      Math.max(worldW, worldH) * 4)) /
      Math.max(worldW + 2 * worldPad, worldH + 2 * worldPad)));
  const target = document.createElement('canvas');
  target.width = Math.max(1, Math.ceil((worldW + 2 * worldPad) * scale));
  target.height = Math.max(1, Math.ceil((worldH + 2 * worldPad) * scale));
  ED.renderTarget = target;
  ED.zoom = scale;
  ED.pan.x = (target.width - (x0 + x1) * scale) / 2;
  ED.pan.y = (target.height - (y0 + y1) * scale) / 2;
  draw();

  let png, jpg, w, h;
  const probe = target.getContext('2d').getImageData(0, 0, 1, 1).data;
  if (probe[3] === 0) {
    // Compatibility fallback for a cached/older editor.js that does not know
    // about the offscreen render target: capture the main canvas instead and
    // crop it to the circuit.
    ED.renderTarget = null;
    const main = canvas();
    const r = main.parentElement.getBoundingClientRect();
    const fit = Math.max(0.2, Math.min(3, Math.min(
      (r.width - 2 * worldPad) / Math.max(1, x1 - x0),
      (r.height - 2 * worldPad) / Math.max(1, y1 - y0))));
    ED.zoom = fit;
    ED.pan.x = (r.width - (x0 + x1) * fit) / 2;
    ED.pan.y = (r.height - (y0 + y1) * fit) / 2;
    draw();
    const dpr = main.clientWidth ? main.width / main.clientWidth : 1;
    const m = Math.max(10, Math.round(14 * dpr));
    const px0 = Math.max(0, Math.floor((x0 * ED.zoom + ED.pan.x) * dpr) - m);
    const py0 = Math.max(0, Math.floor((y0 * ED.zoom + ED.pan.y) * dpr) - m);
    const px1 = Math.min(main.width,
                         Math.ceil((x1 * ED.zoom + ED.pan.x) * dpr) + m);
    const py1 = Math.min(main.height,
                         Math.ceil((y1 * ED.zoom + ED.pan.y) * dpr) + m);
    w = Math.max(1, px1 - px0);
    h = Math.max(1, py1 - py0);
    const crop = document.createElement('canvas');
    crop.width = w; crop.height = h;
    const cg = crop.getContext('2d');
    cg.fillStyle = '#fff'; cg.fillRect(0, 0, w, h);
    cg.drawImage(main, px0, py0, w, h, 0, 0, w, h);
    png = crop.toDataURL('image/png');
    jpg = crop.toDataURL('image/jpeg', 0.92);
  } else {
    png = target.toDataURL('image/png');
    jpg = target.toDataURL('image/jpeg', 0.92);
    w = target.width;
    h = target.height;
  }

  ED.renderTarget = null;
  ED.exportMode = false;
  ED.showGrid = oldGrid;
  ED.zoom = oldZoom;
  ED.pan.x = oldPan.x; ED.pan.y = oldPan.y;
  ED.selection = oldSelection;
  ED.tool = oldTool;
  draw();
  return { png, jpg, w, h };
}

async function exportSchematic(format) {
  const shot = captureSchematicFrame();
  if (!shot) {
    setStatus('nothing to export', true);
    return null;
  }
  if (format === 'png') {
    const url = await saveBlob('schematic.png', blobFromDataURL(shot.png),
                               'image/png', 'png');
    return { name: 'schematic.png', url, preview: shot.png };
  }
  if (format === 'jpg' || format === 'jpeg') {
    const url = await saveBlob('schematic.jpg', blobFromDataURL(shot.jpg),
                               'image/jpeg', 'jpg');
    return { name: 'schematic.jpg', url, preview: shot.jpg };
  }
  // Standalone SVG with the auto-framed schematic rendered into it.
  const svg = '<?xml version="1.0" encoding="UTF-8"?>\n' +
    '<svg xmlns="http://www.w3.org/2000/svg" width="' + shot.w +
    '" height="' + shot.h + '" viewBox="0 0 ' + shot.w + ' ' +
    shot.h + '">' +
    '<image width="' + shot.w + '" height="' + shot.h +
    '" href="' + shot.png + '"/></svg>\n';
  const url = await saveBlob('schematic.svg',
                             new Blob([svg], { type: 'image/svg+xml' }),
                             'image/svg+xml', 'svg');
  return { name: 'schematic.svg', url, preview: shot.png };
}

// The area the sheet actually occupies: component boxes, every wire vertex
// and every label (text and anchor). Annotations need the full extent, not
// just the component boxes -- a feedback rail or an "out" label reaches far
// outside the boxes, and an annotation measured against the boxes alone
// lands on top of the wiring.
//
// `noteBoxes` decides what an ATEXT note contributes: its (generous,
// estimated) bounding box when framing, so the whole typeset expression
// stays in view, or its exact anchor point when placing a new note, so the
// placement stays tight and a second add stacks below the first.
function contentBounds(noteBoxes) {
  let x0 = Infinity, y0 = Infinity, x1 = -Infinity, y1 = -Infinity;
  const acc = (x, y) => {
    if (!isFinite(x) || !isFinite(y)) return;
    if (x < x0) x0 = x;
    if (y < y0) y0 = y;
    if (x > x1) x1 = x;
    if (y > y1) y1 = y;
  };
  for (const c of ED.doc.components || []) {
    if (c.kind === 'ATEXT') {
      if (noteBoxes && c.bbox) {
        acc(c.bbox[0], c.bbox[1]);
        acc(c.bbox[2], c.bbox[3]);
      } else {
        acc(c.x, c.y);
      }
      continue;
    }
    if (c.bbox) {
      acc(c.bbox[0], c.bbox[1]);
      acc(c.bbox[2], c.bbox[3]);
    }
  }
  for (const w of ED.doc.wires || [])
    for (const p of w.pts || []) acc(p[0], p[1]);
  for (const l of ED.doc.labels || []) {
    acc(l.x, l.y);
    acc(l.ax, l.ay);
  }
  return isFinite(x0) ? { x0: x0, y0: y0, x1: x1, y1: y1 } : null;
}

function addLatexToCanvas() {
  const tex = last && last.latex ? last.latex.trim() : '';
  if (!tex) {
    setStatus('run an analysis first', true);
    return;
  }
  // Notes contribute their anchor (not their estimated box) here, so the
  // bounds stay tight around the drawn sheet and stacked notes land in
  // sequence.
  const b = contentBounds(false);
  if (!b) return;
  // Below the drawing, aligned with its left edge -- the way an application
  // note prints the transfer function under the figure. The bounds cover
  // everything the sheet draws (wires and labels included), so the note is
  // never blocked by the schematic.
  const x = Math.round(b.x0 / 5) * 5;
  const y = Math.round((b.y1 + 45) / 5) * 5;
  docSet([{
    op: 'add', kind: 'ATEXT', x: x, y: y,
    value: '$' + tex + '$', font_size: 16, text_align: 'lc',
  }]);
  setTimeout(frameAll, 30);
  setStatus('LaTeX added to the schematic');
}

function download(name, text, mime) {
  const blob = new Blob([text], { type: mime || 'text/plain' });
  const a = document.createElement('a');
  const url = URL.createObjectURL(blob);
  a.href = url;
  a.download = name;
  document.body.appendChild(a);
  a.click();
  a.remove();
  setTimeout(() => URL.revokeObjectURL(url), 1500);
}

function pyNum(text) {
  if (text === null || text === undefined) return null;
  const m = /^([-+]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][-+]?\d+)?)\s*([A-Za-zµμ]*)$/
    .exec(String(text).trim());
  if (!m) return null;
  const mult = {
    T: 1e12, G: 1e9, Meg: 1e6, meg: 1e6, M: 1e6, k: 1e3, K: 1e3,
    '': 1, m: 1e-3, u: 1e-6, 'µ': 1e-6, 'μ': 1e-6,
    n: 1e-9, p: 1e-12, f: 1e-15,
  };
  const v = parseFloat(m[1]);
  if (!isFinite(v)) return null;
  const suffix = m[2];
  return v * (Object.prototype.hasOwnProperty.call(mult, suffix) ? mult[suffix] : 1);
}

function pythonValueMap() {
  const out = {};
  const add = (name, text) => {
    const v = pyNum(text);
    if (v !== null && isFinite(v)) out[name] = v;
  };
  for (const c of (ED.doc && ED.doc.components) || []) {
    if (c.value) {
      if (['OPAMP', 'FDOPAMP', 'AMP', 'NULLOR'].includes(c.kind))
        add('A_' + c.ref, c.value);
      if (['OTA', 'GM', 'FDOTA'].includes(c.kind))
        add('gm_' + c.ref, c.value);
      add(c.ref, c.value);
    }
    if (c.kind === 'V' || c.kind === 'I' || c.kind === 'VDD') {
      add(c.ref, c.ac);
      add(c.ref, c.dc);
    }
    for (const p of c.params || [])
      if (p.text) add(p.name + '_' + c.ref, p.text);
  }
  return out;
}

function pythonExpression() {
  if (!last || !last.has_transfer || !last.text) return null;
  let text = String(last.text).trim();
  const eq = text.lastIndexOf('=');
  if (eq >= 0) text = text.slice(eq + 1).trim();
  text = text.replace(/·/g, '*').replace(/−/g, '-');
  if (text.includes('^') && !text.includes('**')) text = text.replace(/\^/g, '**');
  return text || null;
}

function pythonIdentifiers(expr) {
  if (!expr) return [];
  const reserved = new Set([
    's', 'pi', 'E', 'I', 'sqrt', 'exp', 'sin', 'cos', 'tan', 'log',
    'Abs', 'arg', 're', 'im', 'conjugate', 'oo', 'nan', 'True', 'False',
  ]);
  const ids = [];
  for (const m of expr.matchAll(/[A-Za-z_][A-Za-z0-9_]*/g))
    if (!reserved.has(m[0])) ids.push(m[0]);
  return [...new Set(ids)];
}

function pyFloat(v) {
  return Number(v).toPrecision(12);
}

function pyArray(v) {
  return '[' + v.map((x) => isFinite(x) ? pyFloat(x) : '0').join(', ') + ']';
}

function pyString(s) {
  return JSON.stringify(String(s === undefined || s === null ? '' : s));
}

function pythonNicholsHelpers() {
  return [
    'def _nichols_add(fig, x, y, **kw):',
    '    xs, ys, last = [], [], None',
    '    for a, b in zip(x, y):',
    '        a, b = float(a), float(b)',
    '        if last is not None and abs(a - last) > 180.0:',
    '            xs.append(None); ys.append(None)',
    '        xs.append(a); ys.append(b); last = a',
    '    if len(xs) > 1:',
    '        fig.add_trace(go.Scatter(x=xs, y=ys, mode="lines", **kw))',
    '',
    'def _nichols_grid(fig):',
    '    style = dict(line=dict(color="#d8dcea", width=0.8), hoverinfo="skip",',
    '                 showlegend=False)',
    '    def point(re, im):',
    '        mag = np.hypot(re, im)',
    '        if mag <= 1e-12: return None',
    '        ph = np.rad2deg(np.arctan2(im, re))',
    '        ph = np.where(np.mod(ph, 360.0) > 0, np.mod(ph, 360.0) - 360.0,',
    '                      np.mod(ph, 360.0))',
    '        return float(ph), float(20 * np.log10(mag))',
    '    def circle(cx, cy, r):',
    '        pts = [point(cx + r * np.cos(t), cy + r * np.sin(t))',
    '               for t in np.linspace(0, 2 * np.pi, 721)]',
    '        pts = [p for p in pts if p is not None]',
    '        if pts: _nichols_add(fig, [p[0] for p in pts],',
    '                             [p[1] for p in pts], **style)',
    '    for db in [-20, -12, -6, -3, -1, 0, 1, 3, 6, 12, 20]:',
    '        m = 10 ** (db / 20)',
    '        if abs(m - 1) < 1e-9:',
    '            ys = np.concatenate([-np.logspace(-2, 2, 81)[::-1], [0],',
    '                                 np.logspace(-2, 2, 81)])',
    '            pts = [point(-0.5, y) for y in ys]',
    '            pts = [p for p in pts if p is not None]',
    '            if pts: _nichols_add(fig, [p[0] for p in pts],',
    '                                 [p[1] for p in pts], **style)',
    '        else:',
    '            circle(m * m / (1 - m * m), 0, m / abs(1 - m * m))',
    '    for deg in [-150, -120, -90, -60, -30, 30, 60, 90, 120, 150]:',
    '        a = np.deg2rad(deg); c = np.cos(a)',
    '        if abs(c) > 1e-9:',
    '            t = np.sin(a) / c',
    '            cy = 1 / (2 * t); r = np.sqrt(0.25 + 1 / (4 * t * t))',
    '        else:',
    '            cy, r = 0.0, 0.5',
    '        circle(-0.5, cy, r)',
  ];
}

function pythonSource() {
  const series = currentSeries();
  if (series && series.time) {
    return '# Transient waveform from ENVLP\n' +
      'import plotly.graph_objects as go\n' +
      't = ' + JSON.stringify(series.t) + '\n' +
      'y = ' + JSON.stringify(series.y) + '\n' +
      'go.Figure(go.Scatter(x=t, y=y, mode="lines", name=' +
      JSON.stringify(series.label) + ')).show()\n';
  }
  const mode = $('plot-mode').value;
  const title = (last && last.title) || 'ENVLP';
  const expr = pythonExpression();
  const values = pythonValueMap();
  const ids = pythonIdentifiers(expr);
  const symbolIds = ids.filter((id) => id !== 's');
  const fvals = series ? series.f : [];
  const n = fvals.length || 91;
  const f0 = fvals.length ? fvals[0] : 1;
  const f1 = fvals.length ? fvals[fvals.length - 1] : 1e9;
  const magData = series ? series.mag : [];
  const phData = series ? series.ph : [];
  const lines = [];

  lines.push('"""ENVLP export: ' + title + '\n\n' +
    'Requires: pip install sympy numpy plotly\n' +
    'The symbolic H(s) is defined below; the numeric values from the\n' +
    'schematic are applied in Hn. Edit values to experiment.\n"""');
  lines.push('import sympy as sp');
  lines.push('import numpy as np');
  lines.push('import plotly.graph_objects as go');
  lines.push('from plotly.subplots import make_subplots');
  lines.push('from sympy import symbols, pi, E, I, sqrt, exp, sin, cos, tan, log, Abs, arg, conjugate, re, im, oo');
  lines.push('');
  lines.push('s = symbols("s")');
  for (const id of symbolIds) lines.push(id + ' = symbols("' + id + '")');
  lines.push('');

  if (expr) {
    lines.push('H = ' + expr);
    lines.push('');
    lines.push('values = {');
    for (const id of symbolIds) {
      if (Object.prototype.hasOwnProperty.call(values, id))
        lines.push('    ' + id + ': ' + pyFloat(values[id]) + ',');
    }
    lines.push('}');
    lines.push('Hn = H.subs(values)');
    lines.push('print("H(s) =", H)');
    lines.push('print("H(s) with numeric values =", Hn)');
    lines.push('unresolved = Hn.free_symbols - {s}');
    lines.push('if unresolved:');
    lines.push('    print("Unresolved symbols (edit values):", unresolved)');
    lines.push('');
    lines.push('f = np.logspace(np.log10(' + pyFloat(f0) + '), np.log10(' +
      pyFloat(f1) + '), ' + n + ')');
    lines.push('w = 2 * np.pi * f');
    lines.push('Hv_fallback = 10 ** (np.array(' + pyArray(magData) +
      ') / 20) * np.exp(1j * np.deg2rad(np.array(' + pyArray(phData) + ')))');
    lines.push('try:');
    lines.push('    Hf = sp.lambdify(s, Hn, "numpy")');
    lines.push('    Hv = np.asarray(Hf(1j * w), dtype=complex)');
    lines.push('    if Hv.ndim == 0: Hv = np.full(f.shape, Hv, dtype=complex)');
    lines.push('except Exception as exc:');
    lines.push('    print("Could not evaluate H(s) numerically:", exc)');
    lines.push('    Hv = Hv_fallback');
    lines.push('mag_db = 20 * np.log10(np.maximum(np.abs(Hv), 1e-30))');
    lines.push('phase_deg = np.rad2deg(np.unwrap(np.angle(Hv)))');
    lines.push('');
    lines.push('# Optional: python-control transfer function');
    lines.push('try:');
    lines.push('    import control as ctl');
    lines.push('    num, den = sp.fraction(sp.together(Hn))');
    lines.push('    num_c = [float(sp.re(c)) for c in sp.Poly(num, s).all_coeffs()]');
    lines.push('    den_c = [float(sp.re(c)) for c in sp.Poly(den, s).all_coeffs()]');
    lines.push('    sys = ctl.tf(num_c, den_c)');
    lines.push('    print("python-control:", sys)');
    lines.push('except Exception as exc:');
    lines.push('    print("python-control conversion skipped:", exc)');
    lines.push('');
  } else {
    lines.push('f = np.array(' + pyArray(fvals) + ')');
    lines.push('mag_db = np.array(' + pyArray(magData) + ')');
    lines.push('phase_deg = np.array(' + pyArray(phData) + ')');
    lines.push('Hv = 10 ** (mag_db / 20) * np.exp(1j * np.deg2rad(phase_deg))');
    lines.push('');
  }

  if (mode === 'bode') {
    lines.push('mag_db = 20 * np.log10(np.maximum(np.abs(Hv), 1e-30))');
    lines.push('phase_deg = np.rad2deg(np.unwrap(np.angle(Hv)))');
    lines.push('fig = make_subplots(rows=2, cols=1, shared_xaxes=True,');
    lines.push('                    vertical_spacing=0.08,');
    lines.push('                    subplot_titles=("Magnitude", "Phase"))');
    lines.push('fig.add_trace(go.Scatter(x=f, y=mag_db, mode="lines", name="|H| dB",');
    lines.push('    line=dict(color="#c82828", width=2)), row=1, col=1)');
    lines.push('fig.add_trace(go.Scatter(x=f, y=phase_deg, mode="lines", name="phase",');
    lines.push('    line=dict(color="#285ac8", width=2)), row=2, col=1)');
    lines.push('fig.update_xaxes(type="log", title_text="f [Hz]")');
    lines.push('fig.update_yaxes(title_text="|H| [dB]", row=1, col=1)');
    lines.push('fig.update_yaxes(title_text="phase [deg]", row=2, col=1)');
    lines.push('fig.update_layout(title=' + pyString(title) + ', showlegend=False)');
    lines.push('fig.show()');
  } else if (mode === 'nyquist') {
    lines.push('fig = go.Figure()');
    lines.push('fig.add_trace(go.Scatter(x=Hv.real, y=Hv.imag, mode="lines",');
    lines.push('    name="H(jw)", line=dict(color="#c82828", width=2)))');
    lines.push('fig.add_trace(go.Scatter(x=[-1], y=[0], mode="markers", name="-1",');
    lines.push('    marker=dict(color="#c82828", size=9, symbol="x")))');
    lines.push('fig.update_layout(title=' + pyString(title) + ', xaxis_title="Re",');
    lines.push('    yaxis_title="Im", showlegend=False)');
    lines.push('fig.update_yaxes(scaleanchor="x", scaleratio=1)');
    lines.push('fig.show()');
  } else if (mode === 'nichols') {
    lines.push('phase_n = np.rad2deg(np.unwrap(np.angle(Hv)))');
    lines.push('phase_n = np.where(np.mod(phase_n, 360.0) > 0,');
    lines.push('                     np.mod(phase_n, 360.0) - 360.0, np.mod(phase_n, 360.0))');
    lines.push('fig = go.Figure()');
    for (const line of pythonNicholsHelpers()) lines.push(line);
    lines.push('_nichols_grid(fig)');
    lines.push('_nichols_add(fig, phase_n, 20 * np.log10(np.maximum(np.abs(Hv), 1e-30)),');
    lines.push('             name="H(jw)", line=dict(color="#2b8a3e", width=2.2))');
    lines.push('fig.update_layout(title=' + pyString(title) + ',');
    lines.push('    xaxis=dict(title="phase [deg]", range=[-360, 0]),');
    lines.push('    yaxis=dict(title="|H| [dB]", range=[-50, 30]),');
    lines.push('    showlegend=False)');
    lines.push('fig.show()');
  } else {
    lines.push('fig = go.Figure()');
    lines.push('fig.add_trace(go.Scatter(x=f, y=mag_db, mode="lines", name="S"))');
    lines.push('fig.update_layout(title=' + pyString(title) + ',');
    lines.push('    xaxis=dict(title="f [Hz]", type="log"),');
    lines.push('    yaxis_title="S [dB]", showlegend=False)');
    lines.push('fig.show()');
  }
  return lines.join('\n') + '\n';
}

function htmlSource() {
  const s = currentSeries();
  const fig = s && s.time ? figureForTime(s) : figureFor($('plot-mode').value, s);
  // The title carries net names / schematic text; escape it so a stray
  // "</title><script>" in an opened schematic cannot break -- or inject
  // script into -- the exported standalone page.
  const title = String(last ? last.title : 'ENVLP')
    .replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;');
  return '<!DOCTYPE html><html><head><meta charset="utf-8"><title>' +
    title + '</title>' +
    '<script src="https://cdn.plot.ly/plotly-basic-2.35.2.min.js"><\/script>' +
    '<style>html,body{margin:0;height:100%}#plot{width:100%;height:100vh}</style>' +
    '</head><body><div id="plot"></div><script>' +
    'Plotly.newPlot("plot",' + JSON.stringify(fig.traces) + ',' +
    JSON.stringify(fig.layout) + ',{responsive:true});<\/script></body></html>';
}

/* ------------------------------------------------------------ the wiring --- */
function bindPanel() {
  $('run').addEventListener('click', run);
  $('kind').addEventListener('change', applyKind);
  applyKind();
  $('plot-mode').addEventListener('change', drawPlot);
  $('save-html').addEventListener('click', () => download('plot.html', htmlSource(), 'text/html'));
  $('save-png').addEventListener('click', async () => {
    // The plot as a PNG: render the current graph and hand it to the normal
    // browser download. A real click here (unlike a scripted download) is a
    // user gesture, so browsers that gate automatic downloads allow it.
    const name = await window.envlp.savePlotPng('bode.png');
    setStatus(name ? 'saved ' + name : 'run an analysis first', !name);
  });
  $('save-py').addEventListener('click', () => download('plot.py', pythonSource(), 'text/x-python'));

  document.querySelectorAll('.results .tabs button').forEach((b) => {
    b.addEventListener('click', () => {
      document.querySelectorAll('.results .tabs button').forEach((x) => x.classList.remove('active'));
      document.querySelectorAll('.results .tab').forEach((x) => x.classList.remove('active'));
      b.classList.add('active');
      $('tab-' + b.dataset.tab).classList.add('active');
      if (b.dataset.tab === 'plot' && last) window.dispatchEvent(new Event('resize'));
    });
  });

  document.querySelectorAll('.tool').forEach((b) => {
    b.addEventListener('click', () => {
      // Switching away from the wire tool finishes the wire being drawn, so
      // it can still be joined to a wire it meets end to end.
      if (ED.tool === 'wire' && b.dataset.tool !== 'wire') endWiring();
      // The tool buttons are not placement arms: a palette ghost and a
      // queued net-label placement must not survive the switch (the desktop
      // clears both in set_tool).
      ED.placing = null;
      ED.arrowDraft = null;
      ED.shapeDraft = null;
      ED.labelQueue = [];
      ED.tool = b.dataset.tool;
      syncTools();
      syncPalette();
      draw();
    });
  });
  $('btn-undo').addEventListener('click', docUndo);
  $('btn-redo').addEventListener('click', docRedo);
  $('btn-open').addEventListener('click', () => $('file').click());
  $('btn-examples').addEventListener('click', openExamplesDialog);
  $('examples-close').addEventListener('click', () => $('examples').close());
  $('file').addEventListener('change', (e) => {
    const f = e.target.files[0];
    if (!f) return;
    const r = new FileReader();
    r.onload = () => { docOpen(r.result); setTimeout(frameAll, 30); };
    // LTspice .asc files are written in Windows-1252; the native formats are
    // UTF-8. Decode the imported sheet accordingly so values keep their µ.
    r.readAsText(f, /\.asc$/i.test(f.name) ? 'windows-1252' : 'utf-8');
  });
  $('btn-save').addEventListener('click', () => {
    download('schematic.envlp', docSerialize(), 'application/xml');
  });
  // Help dialog tabs: one section visible at a time, first tab on open.
  const helpTabs = $('help-tabs');
  helpTabs.addEventListener('click', (ev) => {
    const btn = ev.target.closest('button[data-tab]');
    if (!btn) return;
    for (const b of helpTabs.querySelectorAll('button'))
      b.classList.toggle('on', b === btn);
    for (const sec of document.querySelectorAll('.htab'))
      sec.hidden = sec.dataset.tab !== btn.dataset.tab;
  });
  $('btn-help').addEventListener('click', () => {
    helpTabs.querySelector('button[data-tab="getstarted"]').click();
    showHelp();
  });
  $('help-close').addEventListener('click', () => $('help').close());
  $('components-close').addEventListener('click', () => $('components').close());
  $('copy-text').addEventListener('click', () => {
    copyToClipboard($('report').textContent, 'report copied');
  });
  $('copy-latex').addEventListener('click', () => {
    const l = last ? ((last.latex_report || '') + '\n' + (last.latex || '')).trim() : '';
    copyToClipboard(l || $('report').textContent, 'LaTeX copied');
  });
  $('add-latex').addEventListener('click', addLatexToCanvas);
  $('btn-export').addEventListener('click', () => {
    $('export-dialog').showModal();
  });
  $('export-cancel').addEventListener('click', () => $('export-dialog').close());
  $('export-save').addEventListener('click', async () => {
    const choice = document.querySelector('input[name="export-format"]:checked');
    const result = await exportSchematic(choice ? choice.value : 'svg');
    if (!result) return;
    // Keep a visible preview and a direct user-clickable download link as a
    // fallback for browsers that suppress programmatic downloads.
    const box = $('export-preview');
    box.hidden = false;
    box.innerHTML = '';
    const img = document.createElement('img');
    img.src = result.preview;
    img.alt = 'Exported schematic preview';
    img.style.maxWidth = '100%';
    img.style.border = '1px solid var(--border)';
    img.style.borderRadius = '6px';
    const row = document.createElement('div');
    row.className = 'inline';
    row.style.marginTop = '8px';
    const link = document.createElement('a');
    link.href = result.url;
    link.download = result.name;
    link.textContent = 'Download ' + result.name;
    link.className = 'ghost';
    row.appendChild(link);
    box.appendChild(img);
    box.appendChild(row);
  });
  $('clear-results').addEventListener('click', () => {
    last = null;
    $('report').textContent = '';
    $('math').innerHTML = '';
    $('plot').innerHTML = '';
    setStatus('');
  });
  // The net-label dialog: type the names, then click the nets.
  $('netlabel-cancel').addEventListener('click', () => $('netlabel').close());
  $('netlabel-ok').addEventListener('click', () => {
    const names = $('netlabel-input').value.split(/\s+/).filter(Boolean);
    $('netlabel').close();
    if (!names.length) return;
    ED.labelQueue = names;
    ED.tool = 'select';
    syncTools();
    setStatus('Net label: click a net to place "' + names[0] + '" — Esc stops.');
    draw();
  });
  $('netlabel-input').addEventListener('keydown', (e) => {
    if (e.key === 'Enter') { e.preventDefault(); $('netlabel-ok').click(); }
  });
  initGutters();
}

// Copy to the clipboard, with a fallback for browsers that refuse the async
// clipboard API (an insecure context, say).
function copyToClipboard(text, what) {
  if (!text) { setStatus('nothing to copy yet', true); return; }
  const done = () => setStatus(what || 'copied');
  if (navigator.clipboard && navigator.clipboard.writeText) {
    navigator.clipboard.writeText(text).then(done, () => fallbackCopy(text, done));
  } else {
    fallbackCopy(text, done);
  }
}
function fallbackCopy(text, done) {
  const ta = document.createElement('textarea');
  ta.value = text;
  ta.style.position = 'fixed';
  ta.style.opacity = '0';
  document.body.appendChild(ta);
  ta.select();
  try { document.execCommand('copy'); done(); } catch (e) { setStatus('could not copy', true); }
  document.body.removeChild(ta);
}

/* ------------------------------------------------------------- the help --- */
function showHelp() {
  const d = $('help');
  if (!d) return;
  if (!d.open) d.showModal();
}

/* ------------------------------------------------- resizable side panels --- */
//
// The palette, the canvas and the analysis panel are separated by thin
// dividers that can be dragged; the sizes are remembered between visits.
function initGutters() {
  const root = document.documentElement;
  const vars = ['--palette-w', '--dock-w', '--results-h', '--plot-w'];

  // The results pane and the plot pane start as percentages; make them pixel
  // values so they can be dragged, and restore any remembered sizes.
  const res = document.querySelector('.results');
  if (res) root.style.setProperty('--results-h', res.getBoundingClientRect().height + 'px');
  const plotPane = document.querySelector('.results-right');
  if (plotPane) root.style.setProperty('--plot-w', plotPane.getBoundingClientRect().width + 'px');
  try {
    // Clamped on restore: a remembered width from a wider session (or a drag
    // made before an embed shrank) must never push the fixed columns past
    // the viewport -- that overflow is what let the canvas cover the panels.
    const caps = {
      '--palette-w': Math.max(140, Math.min(420, window.innerWidth * 0.38)),
      '--dock-w': Math.max(200, Math.min(480, window.innerWidth * 0.42)),
      '--plot-w': 560,
      '--results-h': Math.max(90, window.innerHeight * 0.7),
    };
    vars.forEach((v) => {
      const s = localStorage.getItem('envlp' + v);
      if (!s) return;
      const px = parseFloat(s);
      if (!isFinite(px)) return;
      const cap = caps[v] || Infinity;
      root.style.setProperty(v, Math.min(px, cap) + 'px');
    });
  } catch (e) { /* private mode: no remembered sizes */ }

  document.querySelectorAll('.gutter').forEach((g) => {
    const name = g.dataset.target;
    const dir = parseInt(g.dataset.dir || '1', 10);
    const row = g.classList.contains('gutter-h');

    g.addEventListener('pointerdown', (e) => {
      e.preventDefault();
      try { g.setPointerCapture(e.pointerId); } catch (err) { /* no capture available */ }
      g.classList.add('dragging');
      const start = row ? e.clientY : e.clientX;
      const cur = parseFloat(getComputedStyle(root).getPropertyValue(name));
      const base = isNaN(cur) ? 0 : cur;

      const move = (ev) => {
        const now = row ? ev.clientY : ev.clientX;
        let v = base + dir * (now - start);
        const max = row ? window.innerHeight - 200 : window.innerWidth - 420;
        v = Math.max(row ? 90 : 100, Math.min(max, v));
        root.style.setProperty(name, v + 'px');
        // the canvas has to follow its box
        window.dispatchEvent(new Event('resize'));
      };      const up = (ev) => {
        g.classList.remove('dragging');
        try { g.releasePointerCapture(ev.pointerId); } catch (err) { /* already gone */ }
        g.removeEventListener('pointermove', move);
        g.removeEventListener('pointerup', up);
        g.removeEventListener('pointercancel', up);
        try { localStorage.setItem('envlp' + name, root.style.getPropertyValue(name)); }
        catch (err) { /* ignore */ }
      };
      g.addEventListener('pointermove', move);
      g.addEventListener('pointerup', up);
      g.addEventListener('pointercancel', up);
    });
  });
}

/* --------------------------------------------------------------- start-up --- */
window.Module = null;

// Open a shipped example, so the page never starts on an empty canvas (and never
// on a circuit the solver would reject).
function openExample(name) {
  fetch('examples/' + name)
    .then((r) => (r.ok ? r.text() : Promise.reject(new Error('missing ' + name))))
    .then((txt) => { docOpen(txt); setTimeout(frameAll, 30); })
    .catch(() => setStatus('could not load examples/' + name, true));
}

createEnvLp({ locateFile: (p) => (p.endsWith('.wasm') ? p + '?v=' + BUILD : p) })
  .then((m) => {
    window.Module = m;
    bindPanel();
    startEditor();
    openExample('rc_lowpass.envlp');
  }).catch((e) => {
    setStatus('could not start the solver: ' + (e && e.message ? e.message : e), true);
  });

const ANALYSIS_DEMOS = [
  {
    name: 'RC step — transient',
    run: () => {
      fetch('examples/rc_lowpass.envlp')
        .then((r) => (r.ok ? r.text() : Promise.reject(new Error('missing example'))))
        .then((txt) => {
          docOpen(txt);
          docSet([
            { op: 'value', ref: 'V1', field: 'value', text: 'STEP(0 1 0)' },
            { op: 'value', ref: 'C1', field: 'value', text: '1u' },
          ]);
          $('kind').value = 'Transient';
          $('output').value = 'V(out)';
          $('tstep').value = '10u';
          $('tstop').value = '5m';
          applyKind();
          setTimeout(frameAll, 30);
          run();
        })
        .catch((e) => setStatus(String((e && e.message) || e), true));
    },
  },
  {
    name: 'Subthreshold MOSFET — DC',
    run: () => {
      const xml = `<envlp version="2"><netlist><components>
<component id="VDD1" kind="V" value="" size-db="0"><pin name="+" net="vdd"/><pin name="-" net="0"/><source dc="1.8" ac="0"/></component>
<component id="VG" kind="V" value="" size-db="0"><pin name="+" net="g"/><pin name="-" net="0"/><source dc="0.39" ac="0"/></component>
<component id="M1" kind="NMOS" value="" size-db="0"><pin name="D" net="d"/><pin name="G" net="g"/><pin name="S" net="0"/><parameter name="W" enabled="true" value="1u" db="0"/><parameter name="L" enabled="true" value="1u" db="0"/></component>
<component id="RD" kind="R" value="1meg" size-db="0"><pin name="a" net="vdd"/><pin name="b" net="d"/></component>
<component id="G1" kind="GND" value="" size-db="0"><pin name="GND" net="0"/></component>
</components></netlist><schematic>
<placements>
<placement ref="VDD1" x="400" y="100" rot="0" flip-h="false" flip-v="false"/>
<placement ref="VG" x="400" y="250" rot="0" flip-h="false" flip-v="false"/>
<placement ref="RD" x="500" y="150" rot="90" flip-h="false" flip-v="false"/>
<placement ref="M1" x="500" y="250" rot="0" flip-h="false" flip-v="false"/>
<placement ref="G1" x="400" y="360" rot="0" flip-h="false" flip-v="false"/>
</placements><wires>
<wire><start ref="VDD1" pin="+"/><end ref="RD" pin="a"/></wire>
<wire><start ref="RD" pin="b"/><end ref="M1" pin="D"/></wire>
<wire><start ref="VG" pin="+"/><end ref="M1" pin="G"/></wire>
<wire><start ref="VG" pin="-"/><end ref="G1" pin="GND"/></wire>
<wire><start ref="M1" pin="S"/><end ref="G1" pin="GND"/></wire>
</wires><labels/></schematic></envlp>`;
      docOpen(xml);
      $('kind').value = 'DC';
      $('output').value = 'V(d)';
      $('vdd').value = '1.8';
      $('vthn').value = '0.5';
      $('vthp').value = '0.5';
      $('uncox').value = '200e-6';
      $('upcox').value = '100e-6';
      $('assume_sat').checked = false;
      $('dc_mode').value = '2';
      applyKind();
      setTimeout(frameAll, 30);
      run();
    },
  },
  {
    name: 'Current mirror — DC',
    run: () => {
      const xml = `<envlp version="2"><netlist><components>
<component id="VDD1" kind="VDD" value="" size-db="0"><pin name="VDD" net="vdd"/></component>
<component id="RREF" kind="R" value="10k" size-db="0"><pin name="a" net="vdd"/><pin name="b" net="n1"/></component>
<component id="M1" kind="NMOS" value="" size-db="0"><pin name="D" net="n1"/><pin name="G" net="n1"/><pin name="S" net="0"/><parameter name="W" enabled="true" value="10u" db="0"/><parameter name="L" enabled="true" value="1u" db="0"/></component>
<component id="M2" kind="NMOS" value="" size-db="0"><pin name="D" net="out"/><pin name="G" net="n1"/><pin name="S" net="0"/><parameter name="W" enabled="true" value="10u" db="0"/><parameter name="L" enabled="true" value="1u" db="0"/></component>
<component id="RL" kind="R" value="10k" size-db="0"><pin name="a" net="vdd"/><pin name="b" net="out"/></component>
<component id="G1" kind="GND" value="" size-db="0"><pin name="GND" net="0"/></component>
</components></netlist><schematic><placements>
<placement ref="VDD1" x="450" y="80" rot="0" flip-h="false" flip-v="false"/>
<placement ref="RREF" x="450" y="150" rot="270" flip-h="false" flip-v="false"/>
<placement ref="M1" x="450" y="260" rot="0" flip-h="false" flip-v="false"/>
<placement ref="M2" x="580" y="260" rot="0" flip-h="false" flip-v="false"/>
<placement ref="RL" x="580" y="150" rot="270" flip-h="false" flip-v="false"/>
<placement ref="G1" x="450" y="380" rot="0" flip-h="false" flip-v="false"/>
</placements><wires>
<wire><start ref="VDD1" pin="VDD"/><end ref="RREF" pin="a"/></wire>
<wire><start ref="VDD1" pin="VDD"/><point x="580" y="80"/><end ref="RL" pin="a"/></wire>
<wire><start ref="RREF" pin="b"/><end ref="M1" pin="D"/></wire>
<wire><start ref="M1" pin="G"/><point x="410" y="220"/><end ref="M1" pin="D"/></wire>
<wire><start ref="M2" pin="G"/><point x="540" y="200"/><point x="410" y="200"/><end ref="M1" pin="G"/></wire>
<wire><start ref="M2" pin="D"/><end ref="RL" pin="b"/></wire>
<wire><start ref="M1" pin="S"/><end ref="G1" pin="GND"/></wire>
<wire><start ref="M2" pin="S"/><point x="580" y="380"/><end ref="G1" pin="GND"/></wire>
</wires><labels/></schematic></envlp>`;
      docOpen(xml);
      $('kind').value = 'DC';
      $('output').value = 'V(out)';
      $('vdd').value = '3.3';
      $('vthn').value = '0.5';
      $('vthp').value = '0.5';
      $('uncox').value = '200e-6';
      $('upcox').value = '100e-6';
      $('assume_sat').checked = true;
      $('dc_mode').value = '2';
      applyKind();
      setTimeout(frameAll, 30);
      run();
    },
  },
  {
    name: 'Cascode mirror — DC',
    run: () => {
      const xml = `<envlp version="2"><netlist><components>
<component id="VDD1" kind="VDD" value="" size-db="0"><pin name="VDD" net="vdd"/></component>
<component id="RREF" kind="R" value="10k" size-db="0"><pin name="a" net="vdd"/><pin name="b" net="n2"/></component>
<component id="M1" kind="NMOS" value="" size-db="0"><pin name="D" net="n1"/><pin name="G" net="n1"/><pin name="S" net="0"/><parameter name="W" enabled="true" value="10u" db="0"/><parameter name="L" enabled="true" value="1u" db="0"/></component>
<component id="M3" kind="NMOS" value="" size-db="0"><pin name="D" net="n2"/><pin name="G" net="n2"/><pin name="S" net="n1"/><parameter name="W" enabled="true" value="10u" db="0"/><parameter name="L" enabled="true" value="1u" db="0"/></component>
<component id="M2" kind="NMOS" value="" size-db="0"><pin name="D" net="mid"/><pin name="G" net="n1"/><pin name="S" net="0"/><parameter name="W" enabled="true" value="10u" db="0"/><parameter name="L" enabled="true" value="1u" db="0"/></component>
<component id="M4" kind="NMOS" value="" size-db="0"><pin name="D" net="out"/><pin name="G" net="n2"/><pin name="S" net="mid"/><parameter name="W" enabled="true" value="10u" db="0"/><parameter name="L" enabled="true" value="1u" db="0"/></component>
<component id="RL" kind="R" value="10k" size-db="0"><pin name="a" net="vdd"/><pin name="b" net="out"/></component>
<component id="G1" kind="GND" value="" size-db="0"><pin name="GND" net="0"/></component>
</components></netlist><schematic><placements>
<placement ref="VDD1" x="450" y="60" rot="0" flip-h="false" flip-v="false"/>
<placement ref="RREF" x="450" y="130" rot="270" flip-h="false" flip-v="false"/>
<placement ref="M3" x="450" y="230" rot="0" flip-h="false" flip-v="false"/>
<placement ref="M1" x="450" y="340" rot="0" flip-h="false" flip-v="false"/>
<placement ref="M4" x="600" y="230" rot="0" flip-h="false" flip-v="false"/>
<placement ref="M2" x="600" y="340" rot="0" flip-h="false" flip-v="false"/>
<placement ref="RL" x="600" y="120" rot="270" flip-h="false" flip-v="false"/>
<placement ref="G1" x="450" y="440" rot="0" flip-h="false" flip-v="false"/>
</placements><wires>
<wire><start ref="VDD1" pin="VDD"/><end ref="RREF" pin="a"/></wire>
<wire><start ref="VDD1" pin="VDD"/><point x="600" y="60"/><end ref="RL" pin="a"/></wire>
<wire><start ref="RREF" pin="b"/><end ref="M3" pin="D"/></wire>
<wire><start ref="M3" pin="G"/><point x="410" y="190"/><end ref="M3" pin="D"/></wire>
<wire><start ref="M4" pin="G"/><point x="560" y="210"/><point x="410" y="210"/><end ref="M3" pin="G"/></wire>
<wire><start ref="M3" pin="S"/><end ref="M1" pin="D"/></wire>
<wire><start ref="M1" pin="G"/><point x="410" y="300"/><end ref="M1" pin="D"/></wire>
<wire><start ref="M2" pin="G"/><point x="560" y="410"/><point x="410" y="410"/><end ref="M1" pin="G"/></wire>
<wire><start ref="M4" pin="S"/><end ref="M2" pin="D"/></wire>
<wire><start ref="M4" pin="D"/><end ref="RL" pin="b"/></wire>
<wire><start ref="M1" pin="S"/><end ref="G1" pin="GND"/></wire>
<wire><start ref="M2" pin="S"/><point x="600" y="440"/><end ref="G1" pin="GND"/></wire>
</wires><labels/></schematic></envlp>`;
      docOpen(xml);
      $('kind').value = 'DC';
      $('output').value = 'V(out)';
      $('vdd').value = '3.3';
      $('vthn').value = '0.5';
      $('vthp').value = '0.5';
      $('uncox').value = '200e-6';
      $('upcox').value = '100e-6';
      $('assume_sat').checked = true;
      $('dc_mode').value = '2';
      applyKind();
      setTimeout(frameAll, 30);
      run();
    },
  },
];

function buildAnalysisDemos() {
  const host = $('analysis-demos');
  if (!host || host.childElementCount) return;
  for (const demo of ANALYSIS_DEMOS) {
    const b = document.createElement('button');
    b.className = 'citem';
    b.textContent = demo.name;
    b.addEventListener('click', () => {
      $('examples').close();
      demo.run();
    });
    host.appendChild(b);
  }
}

// Load the shipping examples from the generated index. The page is static, so
// the list is data, not a hard-coded menu.
function openExamplesDialog() {
  const dlg = $('examples');
  buildAnalysisDemos();
  const host = $('example-list');
  host.innerHTML = '<div class="status">loading examples…</div>';
  if (!dlg.open) dlg.showModal();
  // Only the examples supplied in envlp_examples are exposed in this menu.
  const provided = ['current_mirror.envlp', '3stage_cs.envlp',
                    'cherry_hooper_peaking.envlp', 'rc_bandpass.envlp',
                    'tia_loopgain.envlp'];
  fetch('examples/index.json')
    .then((r) => (r.ok ? r.json() : Promise.reject(new Error('missing index'))))
    .catch(() => provided)
    .then((files) => {
      host.innerHTML = '';
      for (const file of files) {
        const b = document.createElement('button');
        b.className = 'citem';
        b.textContent = file.replace(/\.(envlp|scx)$/i, '')
                            .replace(/_/g, ' ');
        b.title = 'Load examples/' + file;
        b.addEventListener('click', () => {
          openExample(file);
          dlg.close();
        });
        host.appendChild(b);
      }
    });
}

function frameAll() {
  // Frame everything the sheet draws -- components, wires, labels and any
  // annotation -- not just the component boxes, or a feedback rail or a
  // long equation can hang outside the view.
  const b = contentBounds(true);
  if (!b) return;
  const r = canvas().parentElement.getBoundingClientRect();
  const pad = 60;
  ED.zoom = Math.max(0.3, Math.min(2, Math.min((r.width - 2 * pad) / (b.x1 - b.x0 + 1),
                                               (r.height - 2 * pad) / (b.y1 - b.y0 + 1))));
  ED.pan.x = (r.width - (b.x0 + b.x1) * ED.zoom) / 2;
  ED.pan.y = (r.height - (b.y0 + b.y1) * ED.zoom) / 2;
  draw();
}

/* ---------------------------------------------------------- agent API ---- */
// A small, stable surface for an AI agent/browser automation to create and
// inspect schematics. The same canonical .envlp XML is used everywhere.
window.envlp = {
  version: BUILD,

  // Load an XML .envlp/.scx document.
  open(xml, opts = {}) {
    docOpen(xml || '');
    if (opts.frame !== false) frameAll();
    return ED.doc;
  },

  // Apply editor operations (add/value/wire/move/param/...); returns geometry.
  apply(ops) {
    docSet(Array.isArray(ops) ? ops : [ops]);
    return ED.doc;
  },

  // Canonical XML text ready to write to disk or feed back into open().
  serialize() {
    return docSerialize();
  },

  // Trigger the normal browser download (or use serialize() with Playwright).
  save(name) {
    const filename = name || 'schematic.envlp';
    download(filename, docSerialize(), 'application/xml');
    return filename;
  },

  // Run an analysis without changing the visible controls. Overrides accept
  // the same fields as options(), e.g. {kind:'Transient', output:'V(out)'}.
  analyze(overrides = {}) {
    const opt = Object.assign(options(), overrides);
    const res = JSON.parse(callStr2('envlp_run', docSerialize(),
                                    JSON.stringify(opt)));
    if (res.ok) {
      last = res;
      render(res);
    }
    return res;
  },

  // Last analysis result and current document geometry.
  result() { return last; },
  document() { return ED.doc; },

  // Return an image data URL / SVG text without downloading it.
  image(format = 'png') {
    const shot = captureSchematicFrame();
    if (!shot) return null;
    if (format === 'jpg' || format === 'jpeg') return shot.jpg;
    if (format === 'svg') {
      return '<?xml version="1.0" encoding="UTF-8"?>\n' +
        '<svg xmlns="http://www.w3.org/2000/svg" width="' + shot.w +
        '" height="' + shot.h + '" viewBox="0 0 ' + shot.w + ' ' +
        shot.h + '"><image width="' + shot.w + '" height="' + shot.h +
        '" href="' + shot.png + '"/></svg>\n';
    }
    return shot.png;
  },

  // Put the latest analysis's LaTeX on the schematic canvas (the "Add
  // LaTeX" button): a text note carrying the expression, typeset by MathJax
  // straight onto the canvas. Returns false when no analysis has run yet.
  // The typeset image loads a moment later and repaints by itself, so wait
  // a beat before capturing the schematic afterwards.
  addLatex() {
    if (!last || !last.latex || !last.latex.trim()) return false;
    addLatexToCanvas();
    return true;
  },

  // --- the plot (Bode) exports ---------------------------------------------
  // Render the current plot and hand back a PNG data URL. The draw queue is
  // awaited so the graph is up to date even when the pane was never painted
  // since the last analysis.
  async plotPng(opts = {}) {
    if (!last) return null;
    drawPlot();
    await plotQueue;
    const el = $('plot');
    if (!window.Plotly || !el || !el._fullLayout) return null;
    return await Plotly.toImage(el, Object.assign(
      { format: 'png', width: 1200, height: 675, scale: 2 }, opts));
  },

  // The plot as a standalone Python script (the save-py button's content).
  plotPython() { return last ? pythonSource() : ''; },

  // The plot as a standalone HTML page (the save-html button's content).
  plotHtml() { return last ? htmlSource() : ''; },

  // Trigger the normal browser downloads for the plot exports.
  async savePlotPng(name = 'bode.png') {
    const url = await this.plotPng();
    if (!url) return null;
    downloadDataURL(name, url);
    return name;
  },
  savePlotPy(name = 'plot.py') {
    if (!last) return null;
    download(name, pythonSource(), 'text/x-python');
    return name;
  },
};
