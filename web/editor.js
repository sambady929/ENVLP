/* The schematic editor.
 *
 * The model lives in C++ (envlp::Document, compiled to WebAssembly): components,
 * wire bindings, waypoints, net naming and .scx serialisation are all the same
 * code the desktop app uses, so there is one implementation of the electrical
 * rules. This file is the canvas front-end: it renders the geometry the backend
 * hands back and sends batched edits to it.
 *
 *   envlp_doc_open(scx)        -> geometry JSON
 *   envlp_doc_geometry()       -> geometry JSON
 *   envlp_doc_set(ops_json)    -> geometry JSON   (one undo step per batch)
 *   envlp_doc_serialize()      -> {scx}
 *   envlp_doc_palette()        -> {kinds:[...]}
 *   envlp_symbol_art()         -> {kinds:{R:{stroke:[{d,w}],fill:[d],text:[...]}}}
 *   envlp_doc_undo() / envlp_doc_redo()
 *
 * Geometry: {components:[{ref,kind,x,y,rot,flip_h,flip_v,value,bbox,pins:[{i,x,y,net}]}],
 *            wires:[{i,pts:[[x,y]..],a:{pin,ref,index},b:{..},net}],
 *            labels:[{i,name,x,y}], nets:[{name}]}
 */
'use strict';

const ED = {
  doc: null,            // the geometry from the backend
  // Module is a global set by app.js once the WebAssembly module is ready.
  art: null,            // symbol artwork, kind -> {stroke:[Path2D],fill:[Path2D]}
  tool: 'select',
  placing: null,        // kind token armed for placement
  placeRot: 0,          // its rotation, in degrees
  placeFlipH: false,
  placeFlipV: false,
  selection: new Set(), // selected component refs
  refBoxes: new Map(),  // component ref -> last drawn name box (world units)
  valBoxes: new Map(),  // component ref -> last drawn value box (world units)
  wireSel: new Set(),   // selected wire indices (a marquee takes them all)
  selWire: -1,          // the wire under the cursor / last clicked
  selLabel: -1,         // selected net label
  drag: null,           // {mode:'move'|'marquee'|'pan'|'wire', ...}
  wireFrom: null,       // {x,y,pin:{ref,index}|null} -- the point a wire starts from
  wireIndex: -1,        // the wire being extended (the desktop extends one wire)
  wirePts: [],          // its points so far
  wireHFirst: true,     // Space swaps the route: horizontal-first or vertical-first
  labelQueue: [],       // net names waiting to be placed (the N key)
  arrowDraft: null,     // multi-click polyline while placing a notation arrow
  shapeDraft: null,     // drag-to-size shape while placing a shape
  shapeResize: null,    // dragging a selected shape's resize handle
  pan: { x: 0, y: 0 },  // view offset in world units
  zoom: 1,
  mouse: { x: 0, y: 0 },
  mouseRaw: { x: 0, y: 0 }, // the un-snapped world point under the cursor
  palette: [],
  paletteGroup: 'part', // which palette tab is showing: electrical parts or notation
  // The drawing starts clean, like a datasheet; the HUD turns the editing
  // grid on. Values start visible because they are part of the drawing.
  showGrid: false,
  showValues: true,
  exportMode: false,     // draw a clean, HUD-free frame for image export
  renderTarget: null,    // optional offscreen canvas used by image export
};

/* ------------------------------------------------------------ backend ---- */
function callStr(name, arg) {
  const p = arg === undefined
    ? Module.ccall(name, 'number', [], [])
    : Module.ccall(name, 'number', ['string'], [arg]);
  const s = Module.UTF8ToString(p);
  Module.ccall('envlp_free', null, ['number'], [p]);
  return s;
}
function backend(name, arg) { return JSON.parse(callStr(name, arg)); }

// envlp_run takes two strings: the schematic and the options JSON.
function callStr2(name, a, b) {
  const p = Module.ccall(name, 'number', ['string', 'string'], [a, b]);
  const s = Module.UTF8ToString(p);
  Module.ccall('envlp_free', null, ['number'], [p]);
  return s;
}

// Drop an in-progress wire without trying to join it. Used when the document
// itself is replaced or rewound, where the old wire index no longer exists.
function resetWiringState() {
  ED.wireFrom = null;
  ED.wireIndex = -1;
  ED.wirePts = [];
  ED.wireDrag = null;
  ED.arrowDraft = null;
  ED.shapeDraft = null;
  ED.shapeResize = null;
  ED.selLabel = -1;
}

function docOpen(scx) {
  resetWiringState();
  ED.doc = JSON.parse(callStr('envlp_doc_open', scx || ''));
  ED.selection.clear();
  ED.selWire = -1;
  if (window.applyDocumentTech) window.applyDocumentTech(ED.doc.tech || null);
  afterChange();
}
function docSet(ops) {
  if (!ops.length) return;
  ED.doc = JSON.parse(callStr('envlp_doc_set', JSON.stringify(ops)));
  afterChange();
  // An analysis already on screen should reflect the edited circuit. Placement
  // edits do not change the netlist, so dragging/rotating a part must not
  // re-run the solver. Real edits are batched and debounced by the app.
  const analysisRelevant = (op) =>
    op !== 'begin' && op !== 'end' && op !== 'move' && op !== 'nudge' &&
    op !== 'rotate' && op !== 'flip';
  if (window.scheduleAnalysisRefresh && ops.some((o) => analysisRelevant(o.op)))
    window.scheduleAnalysisRefresh();
}
function docGeometry() { return backend('envlp_doc_geometry'); }
function docSerialize() { return backend('envlp_doc_serialize').scx; }
function docUndo() {
  resetWiringState();
  Module.ccall('envlp_doc_undo', null, [], []);
  ED.doc = docGeometry();
  afterChange();
}
function docRedo() {
  resetWiringState();
  Module.ccall('envlp_doc_redo', null, [], []);
  ED.doc = docGeometry();
  afterChange();
}

function afterChange() {
  // selection may reference deleted components
  const live = new Set((ED.doc.components || []).map((c) => c.ref));
  ED.selection.forEach((r) => { if (!live.has(r)) ED.selection.delete(r); });
  if (ED.selWire >= (ED.doc.wires || []).length) ED.selWire = -1;
  if (ED.selLabel >= (ED.doc.labels || []).length) ED.selLabel = -1;
  if (ED.doc.error) setStatus(ED.doc.error, true);
  renderProps();
  draw();
}

/* ------------------------------------------------------------- the view --- */
const canvas = () => document.getElementById('canvas');

function toWorld(px, py) {
  const r = canvas().getBoundingClientRect();
  return { x: (px - r.left - ED.pan.x) / ED.zoom,
           y: (py - r.top - ED.pan.y) / ED.zoom };
}
function toScreen(x, y) {
  return { x: x * ED.zoom + ED.pan.x, y: y * ED.zoom + ED.pan.y };
}
const snap = (v) => Math.round(v / 5) * 5;

function resize() {
  const c = canvas();
  const r = c.parentElement.getBoundingClientRect();
  const dpr = window.devicePixelRatio || 1;
  c.width = Math.max(1, Math.floor(r.width * dpr));
  c.height = Math.max(1, Math.floor(r.height * dpr));
  c.style.width = r.width + 'px';
  c.style.height = r.height + 'px';
  draw();
}
window.addEventListener('resize', resize);
// The canvas follows its own container, not just the window: an embedded
// pane (WordPress iframe, a dragged gutter) can change size without firing
// a window resize, and a stale inline width then covers neighbouring panels.
if (typeof ResizeObserver !== 'undefined') {
  const wrap = canvas().parentElement;
  if (wrap) new ResizeObserver(() => resize()).observe(wrap);
}

/* ------------------------------------------------------------ rendering --- */
function buildArt() {
  const a = backend('envlp_symbol_art');
  ED.art = {};
  for (const [kind, v] of Object.entries(a.kinds)) {
    ED.art[kind] = {
      stroke: (v.stroke || []).map((s) => ({ p: new Path2D(s.d), w: s.w })),
      fill: (v.fill || []).map((d) => new Path2D(d)),
      text: v.text || [],
    };
  }
}

function draw() {
  const c = ED.renderTarget || canvas();
  if (!c) return;
  const dpr = ED.renderTarget ? 1 : (window.devicePixelRatio || 1);
  const ctx = c.getContext('2d');
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  const W = c.width / dpr, H = c.height / dpr;
  ctx.fillStyle = '#ffffff';
  ctx.fillRect(0, 0, W, H);

  drawGrid(ctx, W, H);
  ctx.save();
  ctx.translate(ED.pan.x, ED.pan.y);
  ctx.scale(ED.zoom, ED.zoom);

  const doc = ED.doc || { components: [], wires: [], labels: [] };
  ED.refBoxes.clear();
  ED.valBoxes.clear();
  drawComponents(ctx, doc, 'background');
  drawWires(ctx, doc);
  drawComponents(ctx, doc, 'circuit');
  // Junction dots sit on top of pins, so a true three-way connection stays
  // a solid black dot even when it lands on a component terminal.
  drawJunctions(ctx, doc);
  drawComponents(ctx, doc, 'foreground');
  drawLabels(ctx, doc);
  if (!ED.exportMode) drawShapeHandles(ctx);
  if (ED.wireFrom) drawWirePreview(ctx);
  if (ED.arrowDraft) drawArrowDraft(ctx);
  if (ED.shapeDraft) drawShapeDraft(ctx);
  if (ED.placing && !ED.arrowDraft && !ED.shapeDraft) drawGhost(ctx);
  if (ED.labelQueue.length) drawPendingLabel(ctx);

  ctx.restore();
  if (!ED.exportMode) drawHud(ctx, W, H);
}

// The net name that is waiting to be placed, hovering over the cursor with
// an anchor dot -- so you can see where it will land.
function drawPendingLabel(ctx) {
  const name = ED.labelQueue[0];
  if (!name) return;
  ctx.save();
  ctx.font = "12px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
  ctx.textAlign = 'center';
  ctx.textBaseline = 'middle';
  const w = ctx.measureText(name).width + 10;
  // the anchor dot
  ctx.fillStyle = '#2f6fed';
  ctx.beginPath();
  ctx.arc(ED.mouse.x, ED.mouse.y, 5, 0, 2 * Math.PI);
  ctx.strokeStyle = '#2f6fed';
  ctx.lineWidth = 1.5;
  ctx.stroke();
  // the name, just above the cursor
  ctx.fillStyle = '#e8f0fe';
  ctx.strokeStyle = '#2f6fed';
  ctx.lineWidth = 1;
  ctx.beginPath();
  ctx.rect(ED.mouse.x - w / 2, ED.mouse.y - 22, w, 18);
  ctx.fill();
  ctx.stroke();
  ctx.fillStyle = '#1f2430';
  ctx.fillText(name, ED.mouse.x, ED.mouse.y - 13);
  ctx.restore();
}

// The part that is about to be placed, drawn under the cursor -- so the user
// can see what they are placing and how it is oriented.
function drawGhost(ctx) {
  const art = ED.art && ED.art[ED.placing];
  if (!art) return;
  ctx.save();
  ctx.translate(ED.mouse.x, ED.mouse.y);
  const pk = (ED.palette || []).find((k) => k.token === ED.placing);
  const placeNote = !!(pk && pk.group === 'note');
  ctx.rotate((placeNote ? 1 : -1) * (ED.placeRot || 0) * Math.PI / 180);
  ctx.scale(ED.placeFlipH ? -1 : 1, ED.placeFlipV ? -1 : 1);
  ctx.globalAlpha = 0.55;
  ctx.fillStyle = '#2f6fed';
  for (const f of art.fill) ctx.fill(f);
  ctx.lineCap = 'round';
  ctx.lineJoin = 'round';
  ctx.strokeStyle = '#2f6fed';
  for (const s of art.stroke) {
    ctx.lineWidth = s.w;
    ctx.stroke(s.p);
  }
  ctx.globalAlpha = 1;
  for (const t of art.text) {
    ctx.save();
    ctx.fillStyle = '#2f6fed';
    ctx.font = (t.b ? 'bold 15px ' : '12px ') + "Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
    ctx.textAlign = t.c ? 'center' : 'left';
    ctx.textBaseline = t.c ? 'middle' : 'alphabetic';
    ctx.fillText(t.s, t.x, t.y);
    ctx.restore();
  }
  if (ED.placing === 'ATEXT') {
    ctx.globalAlpha = 0.55;
    ctx.fillStyle = '#2f6fed';
    ctx.font = "14px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
    ctx.textAlign = 'center';
    ctx.textBaseline = 'middle';
    ctx.fillText('Text', 0, 0);
  } else if (ED.placing === 'APIN') {
    ctx.globalAlpha = 0.55;
    ctx.fillStyle = '#2f6fed';
    ctx.font = "14px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
    ctx.textAlign = 'left';
    ctx.textBaseline = 'middle';
    ctx.fillText('PORT', 9, -7);
  }
  ctx.restore();
}

function drawGrid(ctx, W, H) {
  if (!ED.showGrid) return;
  const step = 5 * ED.zoom;
  if (step < 3) return;
  const x0 = ED.pan.x % (step * 5), y0 = ED.pan.y % (step * 5);
  ctx.fillStyle = '#d3d8e0';
  const dot = Math.max(1, Math.round(ED.zoom));
  for (let y = y0 % step; y < H; y += step) {
    for (let x = x0 % step; x < W; x += step) ctx.fillRect(x, y, dot, dot);
  }
}

function samePoint(a, b) {
  return Math.abs(a[0] - b[0]) < 1 && Math.abs(a[1] - b[1]) < 1;
}

// Does p lie strictly inside the segment a-b?
function onSpan(p, a, b) {
  if (samePoint(p, a) || samePoint(p, b)) return false;
  const vx = b[0] - a[0], vy = b[1] - a[1];
  const wx = p[0] - a[0], wy = p[1] - a[1];
  const L2 = vx * vx + vy * vy;
  if (L2 < 1e-9) return false;
  const t = (wx * vx + wy * vy) / L2;
  if (t <= 0 || t >= 1) return false;
  return Math.hypot(p[0] - (a[0] + t * vx), p[1] - (a[1] + t * vy)) <= 1;
}

// Does segment a-b intersect (or lie inside) the axis-aligned rectangle?
// A marquee must take a long wire that crosses the box even when neither end
// is inside it; sampling a few points could miss a thin box.
function segRectHit(a, b, x0, y0, x1, y1) {
  const inside = (p) =>
    p[0] >= x0 - 1e-9 && p[0] <= x1 + 1e-9 &&
    p[1] >= y0 - 1e-9 && p[1] <= y1 + 1e-9;
  if (inside(a) || inside(b)) return true;
  const cross = (p, q, r) =>
    (q[0] - p[0]) * (r[1] - p[1]) - (q[1] - p[1]) * (r[0] - p[0]);
  const on = (p, q, r) =>
    Math.min(p[0], q[0]) - 1e-9 <= r[0] &&
    r[0] <= Math.max(p[0], q[0]) + 1e-9 &&
    Math.min(p[1], q[1]) - 1e-9 <= r[1] &&
    r[1] <= Math.max(p[1], q[1]) + 1e-9;
  const segSeg = (p1, p2, q1, q2) => {
    const o1 = cross(p1, p2, q1), o2 = cross(p1, p2, q2);
    const o3 = cross(q1, q2, p1), o4 = cross(q1, q2, p2);
    if (((o1 > 0 && o2 < 0) || (o1 < 0 && o2 > 0)) &&
        ((o3 > 0 && o4 < 0) || (o3 < 0 && o4 > 0)))
      return true;
    if (Math.abs(o1) < 1e-9 && on(p1, p2, q1)) return true;
    if (Math.abs(o2) < 1e-9 && on(p1, p2, q2)) return true;
    if (Math.abs(o3) < 1e-9 && on(q1, q2, p1)) return true;
    if (Math.abs(o4) < 1e-9 && on(q1, q2, p2)) return true;
    return false;
  };
  return segSeg(a, b, [x0, y0], [x1, y0]) ||
         segSeg(a, b, [x1, y0], [x1, y1]) ||
         segSeg(a, b, [x1, y1], [x0, y1]) ||
         segSeg(a, b, [x0, y1], [x0, y0]);
}

// A dot marks a real connection: three or more distinct branch directions at
// a point, at least one of which is not paired with an opposite direction. A
// straight end-to-end join and a corner have two, so they get no dot; a pure
// four-way crossing has two opposite pairs and is deliberately not a junction
// either -- exactly like Cadence Virtuoso and the desktop app. A T-junction and
// a shared three-way vertex get one.
function drawJunctions(ctx, doc) {
  const segs = [], verts = [];
  for (const w of doc.wires || []) {
    for (let i = 1; i < w.pts.length; ++i) {
      const a = w.pts[i - 1], b = w.pts[i];
      // A duplicated waypoint in an old file is a zero-length segment, not a
      // third branch: skip it so it cannot invent a junction dot.
      if (samePoint(a, b)) continue;
      segs.push([a, b]);
    }
    for (const p of w.pts) verts.push(p);
  }
  const dirKey = (dx, dy) =>
    ((dx > 1e-6) - (dx < -1e-6)) + ',' + ((dy > 1e-6) - (dy < -1e-6));
  const seen = [];
  for (const v of verts) {
    const dirs = new Set();
    for (const [a, b] of segs) {
      if (samePoint(v, a)) {
        dirs.add(dirKey(b[0] - a[0], b[1] - a[1]));
      } else if (samePoint(v, b)) {
        dirs.add(dirKey(a[0] - b[0], a[1] - b[1]));
      } else if (onSpan(v, a, b)) {
        dirs.add(dirKey(a[0] - b[0], a[1] - b[1]));
        dirs.add(dirKey(b[0] - a[0], b[1] - a[1]));
      }
    }
    // A pure crossing has every direction balanced by its opposite. It is not
    // a connection, so it must not get a solder dot.
    const hasBranch = [...dirs].some((d) => {
      const [dx, dy] = d.split(',').map(Number);
      return !dirs.has((-dx) + ',' + (-dy));
    });
    // A real multi-wire connection reads as one solid black solder dot.
    if (dirs.size >= 3 && hasBranch && !seen.some((q) => samePoint(v, q))) {
      seen.push(v);
      ctx.fillStyle = '#000000';
      ctx.beginPath();
      ctx.arc(v[0], v[1], 4.2, 0, 2 * Math.PI);
      ctx.fill();
    }
  }
}

function drawWires(ctx, doc) {
  ctx.lineCap = 'round';
  ctx.lineJoin = 'round';
  const selectedLabel = ED.selLabel >= 0
    ? (doc.labels || [])[ED.selLabel] : null;
  const netName = selectedLabel ? selectedLabel.name : '';
  for (const w of doc.wires || []) {
    const sel = w.i === ED.selWire || ED.wireSel.has(w.i) ||
      (!!netName && w.net === netName);
    ctx.strokeStyle = sel ? '#2f6fed' : '#10141a';
    ctx.lineWidth = sel ? 2.8 : 1.8;
    ctx.beginPath();
    w.pts.forEach((p, i) => (i ? ctx.lineTo(p[0], p[1]) : ctx.moveTo(p[0], p[1])));
    ctx.stroke();
  }
}

const TRANSISTOR_KINDS = new Set(['NMOS', 'PMOS', 'NPN', 'PNP']);
// Amplifiers all read the same way: reference above, value below. The OTA
// and Gm are taller than they are wide, so without this they fell into the
// side-label branch and looked nothing like the op-amps next to them.
const AMPLIFIER_KINDS = new Set(['OPAMP', 'OTA', 'FDOTA', 'GM', 'AMP',
                                 'FDOPAMP', 'NULLOR']);
const SHAPE_KINDS = new Set(['ACIRC', 'ARECT', 'ATRI', 'ADIAM']);
const UNIT_TEXT = { Ohm: 'Ω', F: 'F', H: 'H', S: 'S', V: 'V', A: 'A',
                    Hz: 'Hz', m: 'm', '': '' };

function componentValue(c) {
  if (c.kind === 'IS' || c.kind === 'SBLK') return c.poly_text || '';
  if (!c.has_value || !c.value) return '';
  return c.value + (c.mult !== c.den ? ' ×' + c.mult + '/' + c.den
                                     : (c.mult > 1 ? ' ×' + c.mult : ''));
}

// The model parameters that belong on the drawing. Enabled parasitics behave
// as before (shown only while the global Values switch is on), while each
// parameter's own Show flag can force it on -- for example W and L on a
// selected MOSFET while every other value is hidden.
function displayParams(c) {
  const out = [];
  for (const p of c.params || []) {
    if (!p.text) continue;
    const active = !p.parasitic || p.on;
    if (!active) continue;
    if (!p.show && !(ED.showValues && p.parasitic && p.on)) continue;
    const unit = Object.prototype.hasOwnProperty.call(UNIT_TEXT, p.unit)
      ? UNIT_TEXT[p.unit] : (p.unit || '');
    out.push(p.name + '=' + p.text + unit);
  }
  return out;
}

function noteFontSize(c) {
  return Math.max(6, Math.min(72, Number(c.font_size) || 14));
}

// Text notes accept a whole-string math mode: $...$, $$...$$, \(...\) or
// \[...\]. MathJax renders it to a self-contained SVG which is cached and
// drawn onto the canvas as an image.
const NOTE_MATH_CACHE = new Map();

function noteMathSource(text) {
  const s = String(text || '').trim();
  if (s.length >= 4 && s.startsWith('$$') && s.endsWith('$$'))
    return s.slice(2, -2);
  if (s.length >= 2 && s.startsWith('$') && s.endsWith('$'))
    return s.slice(1, -1);
  if (s.length >= 4 && s.startsWith('\\(') && s.endsWith('\\)'))
    return s.slice(2, -2);
  if (s.length >= 4 && s.startsWith('\\[') && s.endsWith('\\]'))
    return s.slice(2, -2);
  return null;
}

function noteMathImage(tex, size, color) {
  const key = tex + '|' + size + '|' + color;
  const hit = NOTE_MATH_CACHE.get(key);
  if (hit) return hit;
  const entry = { ready: false, failed: false, img: null, w: 0, h: 0 };
  NOTE_MATH_CACHE.set(key, entry);
  if (!window.MathJax || !MathJax.tex2svg) {
    entry.failed = true;
    return entry;
  }
  try {
    const node = MathJax.tex2svg(tex, { display: false });
    const svg = node.querySelector ? node.querySelector('svg') : null;
    if (!svg) throw new Error('no svg');
    const wEx = parseFloat(svg.getAttribute('width'));
    const hEx = parseFloat(svg.getAttribute('height'));
    const exPx = size * 0.5;
    const w = (isFinite(wEx) ? wEx : 10) * exPx;
    const h = (isFinite(hEx) ? hEx : 2) * exPx;
    svg.setAttribute('width', w.toFixed(2) + 'px');
    svg.setAttribute('height', h.toFixed(2) + 'px');
    // MathJax uses currentColor; bake the canvas ink into the standalone SVG.
    const markup = svg.outerHTML.replace(/currentColor/g, color);
    const url = URL.createObjectURL(new Blob([markup],
      { type: 'image/svg+xml;charset=utf-8' }));
    const img = new Image();
    img.onload = () => {
      entry.img = img;
      entry.w = w;
      entry.h = h;
      entry.ready = true;
      URL.revokeObjectURL(url);
      draw();
    };
    img.onerror = () => {
      entry.failed = true;
      URL.revokeObjectURL(url);
      draw();
    };
    img.src = url;
  } catch (e) {
    entry.failed = true;
  }
  return entry;
}

function noteFont(c) {
  return (c.bold ? 'bold ' : '') + (c.italic ? 'italic ' : '') +
         noteFontSize(c) + "px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
}

// Reference designators are drawn as "R" plus a subscripted "1", "out", ...
// The prefix is fixed by the component kind; everything after it is the
// subscript.
function splitComponentRef(c) {
  const ref = c.ref || '';
  let prefix = c.prefix || '';
  if (prefix && !ref.startsWith(prefix)) {
    const m = /^[A-Za-z]+/.exec(ref);
    prefix = m ? m[0] : '';
  }
  const suffix = prefix && ref.startsWith(prefix) ? ref.slice(prefix.length) : ref;
  return { prefix, suffix };
}

function drawComponentRef(ctx, c, x, y, align, baseline) {
  x += Number(c.label_dx) || 0;
  y += Number(c.label_dy) || 0;
  const { prefix, suffix } = splitComponentRef(c);
  const size = Math.max(6, Math.min(72, Number(c.ref_font_size) || 16));
  const subSize = Math.max(6, size * 0.7);
  // Upright condensed designators, all normal weight. The numeric/name suffix
  // stays a normal-weight subscript.
  const normalFont = size + "px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
  const subFont = subSize + "px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
  const head = prefix || c.ref || '';
  const rest = head; // kept as one run; retained for the width calculation
  const tail = prefix ? suffix : '';
  ctx.textAlign = 'left';
  ctx.textBaseline = baseline;
  ctx.font = normalFont;
  const wRest = rest ? ctx.measureText(rest).width : 0;
  ctx.font = subFont;
  const wTail = tail ? ctx.measureText(tail).width : 0;
  const total = wRest + wTail;
  let start = x;
  if (align === 'center') start = x - total / 2;
  else if (align === 'right') start = x - total;
  if (rest) {
    ctx.font = normalFont;
    ctx.fillText(rest, start, y);
  }
  if (tail) {
    ctx.font = subFont;
    ctx.fillText(tail, start + wRest, y + size * 0.22);
  }
  if (ED.refBoxes && total > 0) {
    const top = baseline === 'top' ? y
        : baseline === 'bottom' ? y - size * 1.15
        : y - size * 0.65;
    const box = ED.refBoxes.get(c.ref) || {
      x0: Infinity, y0: Infinity, x1: -Infinity, y1: -Infinity,
    };
    box.x0 = Math.min(box.x0, start - 2);
    box.x1 = Math.max(box.x1, start + total + 2);
    box.y0 = Math.min(box.y0, top);
    box.y1 = Math.max(box.y1, top + size * 1.35);
    ED.refBoxes.set(c.ref, box);
  }
}

// Value/parameter text has its own offset: the name and the value can be
// placed independently. The hit box is stored for direct dragging.
function drawValueText(ctx, c, text, x, y, align, baseline) {
  const dx = Number(c.value_dx) || 0;
  const dy = Number(c.value_dy) || 0;
  const px = x + dx, py = y + dy;
  ctx.textAlign = align;
  ctx.textBaseline = baseline;
  ctx.fillText(text, px, py);
  if (ED.valBoxes) {
    const w = ctx.measureText(text).width;
    const h = 14;
    let x0 = px, x1 = px + w;
    if (align === 'center') { x0 = px - w / 2; x1 = px + w / 2; }
    else if (align === 'right' || align === 'end') { x0 = px - w; x1 = px; }
    const top = baseline === 'top' ? py
        : baseline === 'bottom' ? py - h
        : py - h / 2;
    const box = ED.valBoxes.get(c.ref) || {
      x0: Infinity, y0: Infinity, x1: -Infinity, y1: -Infinity,
    };
    box.x0 = Math.min(box.x0, x0 - 2);
    box.x1 = Math.max(box.x1, x1 + 2);
    box.y0 = Math.min(box.y0, top - 2);
    box.y1 = Math.max(box.y1, top + h + 2);
    ED.valBoxes.set(c.ref, box);
  }
}

// A free-standing notation text. The content is per component, so it is not
// part of the shared symbol artwork; the anchor is the component origin.
function drawTextNote(ctx, c, selected) {
  const text = c.value || '';
  if (!text) return;
  const size = noteFontSize(c);
  const color = selected ? '#2f6fed' : '#10141a';
  let tex = noteMathSource(text);
  if (tex !== null) {
    // Carry the Text note's styling into the math itself. \underline is a
    // proper math underline, so it survives the SVG rasterisation.
    if (c.bold) tex = '\\mathbf{' + tex + '}';
    if (c.italic) tex = '\\mathit{' + tex + '}';
    if (c.underline) tex = '\\underline{' + tex + '}';
    const math = noteMathImage(tex, size, color);
    if (math.ready) {
      ctx.save();
      ctx.translate(c.x, c.y);
      ctx.rotate((c.rot || 0) * Math.PI / 180);
      ctx.scale(c.flip_h ? -1 : 1, c.flip_v ? -1 : 1);
      ctx.drawImage(math.img, -math.w / 2, -math.h / 2, math.w, math.h);
      ctx.restore();
      return;
    }
    // Until the SVG image is ready (or if MathJax is unavailable), fall
    // through to the raw text so the note is never invisible.
  }
  ctx.save();
  ctx.translate(c.x, c.y);
  ctx.rotate((c.rot || 0) * Math.PI / 180);
  ctx.scale(c.flip_h ? -1 : 1, c.flip_v ? -1 : 1);
  ctx.font = noteFont(c);
  ctx.fillStyle = color;
  ctx.textAlign = 'center';
  ctx.textBaseline = 'middle';
  ctx.fillText(text, 0, 0);
  if (c.underline) {
    const w = ctx.measureText(text).width;
    ctx.strokeStyle = ctx.fillStyle;
    ctx.lineWidth = Math.max(1, size / 16);
    ctx.beginPath();
    ctx.moveTo(-w / 2, size * 0.38);
    ctx.lineTo(w / 2, size * 0.38);
    ctx.stroke();
  }
  ctx.restore();
}

// The port pin's circle is at local (0,-5); rotation and flips move it, but
// the port name itself must stay horizontal and always sit beside the circle.
function pinCircleWorld(c) {
  const rot = (c.rot || 0) * Math.PI / 180;
  const y = c.flip_v ? 5 : -5;
  const x = 0;
  return {
    x: c.x + x * Math.cos(rot) - y * Math.sin(rot),
    y: c.y + x * Math.sin(rot) + y * Math.cos(rot),
  };
}

function pinTextLayout(c) {
  const rot = (c.rot || 0) * Math.PI / 180;
  const circle = pinCircleWorld(c);
  // Local stem end (0,15), in world coordinates. Put the name on the side of
  // the circle the stem is NOT pointing towards, so a rotated pin can never
  // draw its name through its own lead.
  const sy = c.flip_v ? -15 : 15;
  const stemX = c.x + 0 * Math.cos(rot) - sy * Math.sin(rot);
  const right = !(stemX > circle.x + 0.01);
  return { x: right ? circle.x + 9 : circle.x - 9, y: circle.y, right };
}

// A pin used as a port marker: the glyph is fixed artwork, the name is the
// component's text value and sits laterally to the little circle.
function drawPinNote(ctx, c, selected) {
  const text = c.value || '';
  if (!text) return;
  const size = noteFontSize(c);
  const layout = pinTextLayout(c);
  ctx.save();
  ctx.font = noteFont(c);
  ctx.fillStyle = selected ? '#2f6fed' : '#10141a';
  ctx.textAlign = layout.right ? 'left' : 'right';
  ctx.textBaseline = 'middle';
  ctx.fillText(text, layout.x, layout.y);
  if (c.underline) {
    const w = ctx.measureText(text).width;
    ctx.strokeStyle = ctx.fillStyle;
    ctx.lineWidth = Math.max(1, size / 16);
    ctx.beginPath();
    ctx.moveTo(layout.right ? layout.x : layout.x - w,
               layout.y + size * 0.38);
    ctx.lineTo(layout.right ? layout.x + w : layout.x,
               layout.y + size * 0.38);
    ctx.stroke();
  }
  ctx.restore();
}

function drawArrowHead(ctx, x0, y0, x1, y1, size) {
  const dx = x1 - x0, dy = y1 - y0;
  const len = Math.hypot(dx, dy);
  if (len < 1e-6) return;
  const ux = dx / len, uy = dy / len;
  const px = -uy, py = ux;
  ctx.beginPath();
  ctx.moveTo(x1, y1);
  ctx.lineTo(x1 - ux * size + px * size * 0.5,
             y1 - uy * size + py * size * 0.5);
  ctx.lineTo(x1 - ux * size - px * size * 0.5,
             y1 - uy * size - py * size * 0.5);
  ctx.closePath();
  ctx.fill();
}

function drawShapeAnnotation(ctx, c, selected) {
  const ink = selected ? '#2f6fed' : (c.stroke || '#10141a');
  const w = Math.max(6, Number(c.w) || 44);
  const h = Math.max(6, Number(c.h) || 32);
  const alpha = Math.max(0, Math.min(1, (c.opacity ?? 100) / 100));
  ctx.globalAlpha = 1;
  ctx.lineWidth = 1.8;
  ctx.strokeStyle = ink;
  ctx.fillStyle = c.fill || '#ffffff';
  ctx.beginPath();
  if (c.kind === 'ACIRC') {
    ctx.ellipse(0, 0, w / 2, h / 2, 0, 0, 2 * Math.PI);
  } else if (c.kind === 'ARECT') {
    ctx.rect(-w / 2, -h / 2, w, h);
  } else if (c.kind === 'ATRI') {
    ctx.moveTo(-w / 2, h / 2); ctx.lineTo(w / 2, h / 2);
    ctx.lineTo(0, -h / 2); ctx.closePath();
  } else if (c.kind === 'ADIAM') {
    ctx.moveTo(0, -h / 2); ctx.lineTo(w / 2, 0); ctx.lineTo(0, h / 2);
    ctx.lineTo(-w / 2, 0); ctx.closePath();
  }
  if (c.filled) {
    ctx.save();
    ctx.globalAlpha = alpha;
    ctx.fill();
    ctx.restore();
  }
  // The border stays fully opaque so a translucent fill does not wash it out.
  ctx.globalAlpha = 1;
  ctx.stroke();

  const text = c.value || '';
  if (text) {
    const align = String(c.text_align || 'cc').padEnd(2, 'c');
    const ha = align.charAt(0), va = align.charAt(1);
    const pad = 4;
    const x = ha === 'l' ? -w / 2 + pad : ha === 'r' ? w / 2 - pad : 0;
    const y = va === 't' ? -h / 2 + pad : va === 'b' ? h / 2 - pad : 0;
    ctx.save();
    ctx.font = noteFont(c);
    ctx.fillStyle = selected ? '#2f6fed' : (c.stroke || '#10141a');
    ctx.textAlign = ha === 'l' ? 'left' : ha === 'r' ? 'right' : 'center';
    ctx.textBaseline = va === 't' ? 'top' : va === 'b' ? 'bottom' : 'middle';
    ctx.fillText(text, x, y);
    ctx.restore();
  }
}

function selectedShape() {
  if (ED.selection.size !== 1) return null;
  const ref = Array.from(ED.selection)[0];
  const c = (ED.doc.components || []).find((x) => x.ref === ref);
  return c && SHAPE_KINDS.has(c.kind) ? c : null;
}

function shapeLocalToWorld(c, x, y) {
  const a = (c.rot || 0) * Math.PI / 180;
  const fx = c.flip_h ? -x : x, fy = c.flip_v ? -y : y;
  return {
    x: c.x + fx * Math.cos(a) - fy * Math.sin(a),
    y: c.y + fx * Math.sin(a) + fy * Math.cos(a),
  };
}

function shapeWorldToLocal(c, p) {
  const a = (c.rot || 0) * Math.PI / 180;
  const dx = p.x - c.x, dy = p.y - c.y;
  let x = dx * Math.cos(a) + dy * Math.sin(a);
  let y = -dx * Math.sin(a) + dy * Math.cos(a);
  if (c.flip_h) x = -x;
  if (c.flip_v) y = -y;
  return { x: x, y: y };
}

function shapeHandlePositions(c) {
  const b = c.bbox || [c.x - (c.w || 44) / 2, c.y - (c.h || 32) / 2,
                       c.x + (c.w || 44) / 2, c.y + (c.h || 32) / 2];
  const cx = (b[0] + b[2]) / 2, cy = (b[1] + b[3]) / 2;
  if (c.kind === 'ATRI') {
    // A triangle only has three real corners. Its bounding-box edge and top
    // corner handles sit in empty space, so dragging them feels detached from
    // the glyph; resize from the apex and the two base corners instead.
    const w = Math.max(6, Number(c.w) || 44);
    const h = Math.max(6, Number(c.h) || 32);
    const n = shapeLocalToWorld(c, 0, -h / 2);
    const sw = shapeLocalToWorld(c, -w / 2, h / 2);
    const se = shapeLocalToWorld(c, w / 2, h / 2);
    return { n: [n.x, n.y], sw: [sw.x, sw.y], se: [se.x, se.y] };
  }
  return {
    nw: [b[0], b[1]], n: [cx, b[1]], ne: [b[2], b[1]],
    e: [b[2], cy], se: [b[2], b[3]], s: [cx, b[3]],
    sw: [b[0], b[3]], w: [b[0], cy],
  };
}

function drawShapeHandles(ctx) {
  if (ED.tool !== 'select' || ED.placing) return;
  const c = selectedShape();
  if (!c) return;
  const h = shapeHandlePositions(c);
  const size = 6 / ED.zoom;
  ctx.save();
  ctx.strokeStyle = '#2f6fed';
  ctx.fillStyle = '#ffffff';
  ctx.lineWidth = 1 / ED.zoom;
  ctx.setLineDash([4 / ED.zoom, 3 / ED.zoom]);
  if (c.kind === 'ATRI') {
    // Follow the triangle itself rather than an empty-cornered bounding box.
    ctx.beginPath();
    ctx.moveTo(h.n[0], h.n[1]);
    ctx.lineTo(h.se[0], h.se[1]);
    ctx.lineTo(h.sw[0], h.sw[1]);
    ctx.closePath();
    ctx.stroke();
  } else {
    ctx.strokeRect(c.bbox[0], c.bbox[1], c.bbox[2] - c.bbox[0],
                   c.bbox[3] - c.bbox[1]);
  }
  ctx.setLineDash([]);
  for (const p of Object.values(h)) {
    ctx.fillRect(p[0] - size / 2, p[1] - size / 2, size, size);
    ctx.strokeRect(p[0] - size / 2, p[1] - size / 2, size, size);
  }
  ctx.restore();
}

function hitShapeHandle(w, c) {
  const pts = shapeHandlePositions(c);
  const tol = 9 / ED.zoom;
  for (const [name, p] of Object.entries(pts))
    if (Math.hypot(w.x - p[0], w.y - p[1]) <= tol) return name;
  return null;
}

function resizeShapeGeometry(st, p) {
  if (st.kind === 'ATRI') {
    // Triangle handles move its local vertices, so resizing still behaves
    // correctly after the glyph has been rotated or flipped.
    const q = shapeWorldToLocal(
      { x: st.x0, y: st.y0, rot: st.rot, flip_h: st.flip_h, flip_v: st.flip_v }, p);
    let l = -st.w0 / 2, r = st.w0 / 2;
    let t = -st.h0 / 2, b = st.h0 / 2;
    if (st.handle.includes('w')) l = Math.min(q.x, r - 6);
    if (st.handle.includes('e')) r = Math.max(q.x, l + 6);
    if (st.handle.includes('n')) t = Math.min(q.y, b - 6);
    if (st.handle.includes('s')) b = Math.max(q.y, t + 6);
    const w = Math.max(6, r - l), h = Math.max(6, b - t);
    const cx = (l + r) / 2, cy = (t + b) / 2;
    const a = (st.rot || 0) * Math.PI / 180;
    const fx = st.flip_h ? -cx : cx, fy = st.flip_v ? -cy : cy;
    return {
      x: st.x0 + fx * Math.cos(a) - fy * Math.sin(a),
      y: st.y0 + fx * Math.sin(a) + fy * Math.cos(a),
      w: w, h: h,
    };
  }
  let l = st.x0 - st.w0 / 2, r = st.x0 + st.w0 / 2;
  let t = st.y0 - st.h0 / 2, b = st.y0 + st.h0 / 2;
  if (st.handle.includes('w')) l = Math.min(p.x, r - 6);
  if (st.handle.includes('e')) r = Math.max(p.x, l + 6);
  if (st.handle.includes('n')) t = Math.min(p.y, b - 6);
  if (st.handle.includes('s')) b = Math.max(p.y, t + 6);
  return {
    x: (l + r) / 2, y: (t + b) / 2,
    w: Math.max(6, r - l), h: Math.max(6, b - t),
  };
}

function drawArrowAnnotation(ctx, c, selected) {
  const pts = c.points || [];
  if (pts.length < 2) return;
  const ink = selected ? '#2f6fed' : (c.stroke || '#10141a');
  ctx.globalAlpha = Math.max(0, Math.min(1, (c.opacity ?? 100) / 100));
  ctx.strokeStyle = ink;
  ctx.fillStyle = ink;
  ctx.lineWidth = 1.8;
  ctx.lineCap = 'round';
  ctx.lineJoin = 'round';
  ctx.beginPath();
  ctx.moveTo(pts[0][0], pts[0][1]);
  for (let i = 1; i < pts.length; ++i) ctx.lineTo(pts[i][0], pts[i][1]);
  ctx.stroke();
  const n = pts.length;
  // Each end is independent: neither is a plain line, one is a one-sided
  // arrow, and both make a two-sided arrow.
  if (c.arrow_start) {
    drawArrowHead(ctx, pts[1][0], pts[1][1], pts[0][0], pts[0][1], 9);
  }
  if (c.arrow_end !== false) {
    drawArrowHead(ctx, pts[n - 2][0], pts[n - 2][1], pts[n - 1][0],
                  pts[n - 1][1], 9);
  }
}

function drawShapeDraft(ctx) {
  const d = ED.shapeDraft;
  if (!d) return;
  const x0 = Math.min(d.x0, d.x1), y0 = Math.min(d.y0, d.y1);
  const w = Math.max(1, Math.abs(d.x1 - d.x0));
  const h = Math.max(1, Math.abs(d.y1 - d.y0));
  ctx.save();
  ctx.globalAlpha = 0.55;
  ctx.strokeStyle = '#2f6fed';
  ctx.setLineDash([5, 4]);
  ctx.strokeRect(x0, y0, w, h);
  ctx.setLineDash([]);
  ctx.translate(x0 + w / 2, y0 + h / 2);
  drawShapeAnnotation(ctx, {
    kind: d.kind, w: w, h: h, stroke: '#2f6fed',
    fill: '#ffffff', filled: false, opacity: 100,
  }, false);
  ctx.restore();
}

function drawArrowDraft(ctx) {
  const pts = (ED.arrowDraft && ED.arrowDraft.pts) || [];
  if (!pts.length) return;
  const preview = { x: ED.mouse.x, y: ED.mouse.y };
  const last = pts[pts.length - 1];
  const withMouse = (preview.x !== last.x || preview.y !== last.y)
    ? pts.concat([preview]) : pts;
  ctx.save();
  ctx.strokeStyle = '#2f6fed';
  ctx.fillStyle = '#2f6fed';
  ctx.lineWidth = 1.8;
  ctx.lineCap = 'round';
  ctx.lineJoin = 'round';
  ctx.setLineDash([5, 4]);
  ctx.beginPath();
  ctx.moveTo(withMouse[0].x, withMouse[0].y);
  for (let i = 1; i < withMouse.length; ++i)
    ctx.lineTo(withMouse[i].x, withMouse[i].y);
  ctx.stroke();
  ctx.setLineDash([]);
  const n = withMouse.length;
  if (n > 1)
    drawArrowHead(ctx, withMouse[n - 2].x, withMouse[n - 2].y,
                  withMouse[n - 1].x, withMouse[n - 1].y, 9);
  for (const p of pts) {
    ctx.beginPath();
    ctx.arc(p.x, p.y, 2.5, 0, 2 * Math.PI);
    ctx.fill();
  }
  ctx.restore();
}

function drawComponents(ctx, doc, wantLayer) {
  const list = (doc.components || []).filter((c) => {
    if (SHAPE_KINDS.has(c.kind))
      return (c.layer === 'background' ? 'background' : 'foreground') === wantLayer;
    return wantLayer === 'circuit';
  });
  if (wantLayer !== 'circuit') {
    list.sort((a, b) => (a.order || 0) - (b.order || 0));
  }
  for (const c of list) {
    const art = ED.art && ED.art[c.kind];
    const selected = ED.selection.has(c.ref);
    const ink = selected ? '#2f6fed' : (c.stroke || '#10141a');
    ctx.save();
    ctx.translate(c.x, c.y);
    // The document's positive rotation is counter-clockwise (the desktop and
    // pin geometry use that convention); the browser canvas rotates positive
    // angles clockwise. Cosmetic notation is the exception because its pins
    // use the canvas convention.
    const rotSign = c.note ? 1 : -1;
    ctx.rotate(rotSign * (c.rot || 0) * Math.PI / 180);
    ctx.scale(c.flip_h ? -1 : 1, c.flip_v ? -1 : 1);
    if (SHAPE_KINDS.has(c.kind)) {
      drawShapeAnnotation(ctx, c, selected);
      ctx.restore();
      continue;
    }
    if (c.kind === 'AARROW' && c.points && c.points.length > 1) {
      drawArrowAnnotation(ctx, c, selected);
      ctx.restore();
      continue;
    }
    if (art) {
      ctx.fillStyle = ink;
      for (const f of art.fill) ctx.fill(f);
      ctx.lineCap = 'round';
      ctx.lineJoin = 'round';
      for (const s of art.stroke) {
        ctx.strokeStyle = ink;
        ctx.lineWidth = s.w;
        ctx.stroke(s.p);
      }
      for (const t of art.text) {
        ctx.save();
        ctx.fillStyle = ink;
        ctx.font = (t.b ? 'bold 15px ' : '12px ') + "Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
        ctx.textAlign = t.c ? 'center' : 'left';
        ctx.textBaseline = t.c ? 'middle' : 'alphabetic';
        ctx.fillText(t.s, t.x, t.y);
        ctx.restore();
      }
    }
    ctx.restore();

    if (c.kind === 'ATEXT') { drawTextNote(ctx, c, selected); continue; }
    if (c.kind === 'APIN') { drawPinNote(ctx, c, selected); continue; }

    // Reference + value, placed by the front-end. Ground carries no text at
    // all and every supply rail is simply called VDD -- the rail is one net,
    // so numbering it would only be noise. Notation parts are drawing only.
    if (c.note) continue;
    // Transistors hug the artwork box, not the full bbox: the drain/source
    // leads are long, and using the full box floated the name well above the
    // device. Other parts keep the full box so a capacitor still reads as a
    // horizontal component.
    const box = (TRANSISTOR_KINDS.has(c.kind) && c.body) ? c.body : c.bbox;
    const isGnd = c.kind === 'GND';
    const isVdd = c.kind === 'VDD';
    const isTrans = TRANSISTOR_KINDS.has(c.kind);
    const isAmp = AMPLIFIER_KINDS.has(c.kind);
    const showRef = c.show_ref !== false;
    // An amplifier's label layout follows its signal direction, not the
    // aspect ratio of the artwork: OTA/Gm are tall trapezoids but still read
    // left-to-right, so their text belongs above and below like an op-amp.
    // A quarter-turn turns the pins vertical, and the side-label branch is
    // correct again.
    const upright = Math.abs((c.rot || 0) % 180) === 0;
    const horiz = isAmp ? upright : (box[2] - box[0]) >= (box[3] - box[1]);
    const value = (ED.showValues || c.show_value === true)
      ? ((c.kind === 'IS' || c.kind === 'SBLK') ? (c.poly_text || '')
                                                 : componentValue(c))
      : '';
    const paras = displayParams(c);
    const cx = (box[0] + box[2]) / 2;
    const cy = (box[1] + box[3]) / 2;
    ctx.fillStyle = ink;
    ctx.font = "12px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
    ctx.textAlign = 'center';

    if (isGnd) {
      // no label
    } else if (isVdd) {
      if (showRef) {
        if (horiz) {
          ctx.textBaseline = 'bottom';
          ctx.fillText('VDD', cx, box[1] - 2);
        } else {
          ctx.textAlign = 'left';
          ctx.textBaseline = 'bottom';
          ctx.fillText('VDD', box[2] + 4, cy - 1);
        }
      }
    } else if (horiz) {
      // A quarter-turned transistor reads horizontally. Its gate lead points
      // up or down, so put the whole annotation block on the other vertical
      // side; otherwise the gate lead runs straight through the values.
      const first = value || (paras.length ? paras[0] : '');
      const gate = isTrans && c.pins ? c.pins[1] : null;
      const above = !!(gate && gate.y > (box[1] + box[3]) / 2 + 0.5);
      if (isTrans && above) {
        let y = box[1] - 4;
        ctx.textBaseline = 'bottom';
        if (showRef) {
          if (first) {
            const firstFont = value ? "12px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif"
                                    : "11px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
            ctx.font = firstFont;
            const lw = ctx.measureText(first).width;
            ctx.fillStyle = ink;
            drawComponentRef(ctx, c, cx - lw / 2 - 5, y, 'right', 'bottom');
          } else {
            ctx.fillStyle = ink;
            drawComponentRef(ctx, c, cx, y, 'center', 'bottom');
          }
        }
        if (value) {
          ctx.fillStyle = ink;
          ctx.font = "12px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
          drawValueText(ctx, c, value, cx, y, 'center', 'bottom');
          y -= 14;
        }
        if (paras.length) {
          ctx.fillStyle = ink;
          ctx.font = "11px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
          for (const line of paras) {
            drawValueText(ctx, c, line, cx, y, 'center', 'bottom');
            y -= 13;
          }
        }
      } else {
        let y = box[3] + (isAmp ? 11 : 2);
        if (isTrans) {
          ctx.textBaseline = 'top';
          if (showRef) {
            if (first) {
              const firstFont = value ? "12px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif"
                                      : "11px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
              ctx.font = firstFont;
              const lw = ctx.measureText(first).width;
              ctx.fillStyle = ink;
              drawComponentRef(ctx, c, cx - lw / 2 - 5, y, 'right', 'top');
            } else {
              ctx.fillStyle = ink;
              drawComponentRef(ctx, c, cx, y, 'center', 'top');
            }
          }
        } else if (showRef) {
          // A horizontal capacitor's plates are tall, so give the (now larger)
          // reference a few more pixels of clearance above the body. The
          // two-port boxes (nullor through the s block) also need a little
          // more room so the reference does not sit on the top edge.
          const boxLabel = c.kind === 'NULLOR' || c.kind === 'E' ||
            c.kind === 'G' || c.kind === 'CCCS' || c.kind === 'CCVS' ||
            c.kind === 'IS' || c.kind === 'SBLK';
          const refGap = c.kind === 'C' ? 6 : (boxLabel ? 5 : 2);
          drawComponentRef(ctx, c, cx, box[1] - refGap, 'center', 'bottom');
        }
        if (value) {
          ctx.fillStyle = ink;
          ctx.font = "12px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
          drawValueText(ctx, c, value, cx, y, 'center', 'top');
          y += 14;
        }
        if (paras.length) {
          ctx.fillStyle = ink;
          ctx.font = "11px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
          for (const line of paras) {
            drawValueText(ctx, c, line, cx, y, 'center', 'top');
            y += 13;
          }
        }
      }
    } else {
      // A transistor's gate/base is pin 1. Put the label on the side
      // opposite it, so a flipped or rotated device never has the name
      // riding over the control lead; everything else goes to the right.
      let x = box[2] + (isTrans ? 0.5 : 4);
      let align = 'left';
      if (isTrans && c.pins && c.pins.length > 1 &&
          c.pins[1].x > (box[0] + box[2]) / 2) {
        x = box[0] - 1.5;
        align = 'right';
      }
      ctx.textAlign = align;
      let y;
      if (isTrans) {
        // Start flush with the top of the device body, beside the drain.
        y = box[1] + 0.5;
        if (showRef) drawComponentRef(ctx, c, x, y, align, 'top');
        y += 14;
      } else {
        if (showRef) drawComponentRef(ctx, c, x, cy - 1, align, 'bottom');
        y = cy + (isAmp ? 7 : 1);
      }
      if (value) {
        ctx.fillStyle = ink;
        ctx.font = "12px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
        drawValueText(ctx, c, value, x, y, align, 'top');
        y += 14;
      }
      if (paras.length) {
        ctx.fillStyle = ink;
        ctx.font = "11px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
        for (const line of paras) {
          drawValueText(ctx, c, line, x, y, align, 'top');
          y += 13;
        }
      }
    }

    // Connection points (pins) are an editing aid, not part of the drawing:
    // they only appear while wiring or placing. The default schematic is
    // therefore free of solder-joint dots until the wire tool is armed.
    if (ED.tool === 'wire' || ED.placing) {
      for (const p of c.pins || []) {
        ctx.fillStyle = selected ? '#2f6fed' : '#6b7284';
        ctx.beginPath();
        ctx.arc(p.x, p.y, 3.4, 0, 2 * Math.PI);
        ctx.fill();
      }
    }
  }
}

function drawLabels(ctx, doc) {
  ctx.font = "12px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
  ctx.textAlign = 'center';
  ctx.textBaseline = 'middle';
  for (const l of doc.labels || []) {
    const text = l.name || '(unnamed)';
    const sel = l.i === ED.selLabel;
    // Plain text, like the desktop: a net name is not a highlight.
    ctx.fillStyle = sel ? '#2f6fed' : '#1f2430';
    ctx.fillText(text, l.x, l.y);
    if (sel) {
      const w = ctx.measureText(text).width;
      ctx.strokeStyle = '#2f6fed';
      ctx.lineWidth = 1;
      ctx.beginPath();
      ctx.rect(l.x - w / 2 - 3, l.y - 9, w + 6, 18);
      ctx.stroke();
    }
  }
}

function drawWirePreview(ctx) {
  const a = ED.wireFrom, b = snapWireTarget(ED.mouseRaw);
  ctx.strokeStyle = '#2f6fed';
  ctx.lineWidth = 1.6;
  ctx.setLineDash([5, 4]);
  ctx.beginPath();
  ctx.moveTo(a.x, a.y);
  // The same orthogonal route the router will produce, so the preview is
  // what you get. Space swaps which leg comes first.
  if (Math.abs(b.x - a.x) > 1e-9 && Math.abs(b.y - a.y) > 1e-9) {
    if (ED.wireHFirst) ctx.lineTo(b.x, a.y);
    else ctx.lineTo(a.x, b.y);
  }
  ctx.lineTo(b.x, b.y);
  ctx.stroke();
  ctx.setLineDash([]);
}

function drawHud(ctx, W, H) {
  ctx.fillStyle = '#6b7284';
  ctx.font = '12px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif';
  ctx.textAlign = 'left';
  ctx.textBaseline = 'alphabetic';
  let hint;
  if (ED.arrowDraft) {
    hint = 'arrow/line: click each corner; Enter or double-click finishes; Esc cancels';
  } else if (ED.placing) {
    hint = 'click to place ' + ED.placing +
      (ED.placeRot ? '  (rotated ' + ED.placeRot + '°' +
        (ED.placeFlipH ? ', flipped' : '') + (ED.placeFlipV ? ', flipped' : '') + ')' : '') +
      '  (Space rotates, Esc cancels)';
  } else if (ED.tool === 'wire') {
    hint = ED.wireFrom
      ? 'click each corner; click a pin to end (Enter/Esc)'
      : 'click a pin or a wire to start; the cursor snaps to both';
  } else if (ED.selLabel >= 0) {
    hint = 'net name selected — drag to move, edit the name on the right, Del removes it';
  } else if (ED.selWire >= 0) {
    hint = 'wire selected — Del removes it, N names its net';
  } else if (ED.selection.size) {
    hint = ED.selection.size + ' selected — drag to move, Space rotates, Del removes';
  } else {
    hint = 'pick a part on the left (or press R, C, L, V, O…), or W to wire';
  }
  ctx.fillText(hint, 10, H - 8);
  const d = ED.doc || {};
  ctx.textAlign = 'right';
  ctx.fillText((d.components || []).length + ' parts · ' + (d.wires || []).length +
               ' wires · ' + Math.round(ED.zoom * 100) + '%', W - 10, H - 8);
}

/* --------------------------------------------------------- hit-testing --- */
function hitComponent(w) {
  const comps = ED.doc.components || [];
  const inside = (c) => {
    const b = c.bbox;
    return w.x >= b[0] - 3 && w.x <= b[2] + 3 &&
           w.y >= b[1] - 3 && w.y <= b[3] + 3;
  };
  // The circuit (and its notation) is one middle layer. Foreground shapes sit
  // above it, background shapes below it; within each shape stack the highest
  // order is the one nearest the viewer.
  const fg = comps.filter((c) => SHAPE_KINDS.has(c.kind) &&
                                c.layer !== 'background')
    .sort((a, b) => (b.order || 0) - (a.order || 0));
  for (const c of fg) if (inside(c)) return c;
  for (let i = comps.length - 1; i >= 0; --i)
    if (!SHAPE_KINDS.has(comps[i].kind) && inside(comps[i])) return comps[i];
  const bg = comps.filter((c) => SHAPE_KINDS.has(c.kind) &&
                                c.layer === 'background')
    .sort((a, b) => (b.order || 0) - (a.order || 0));
  for (const c of bg) if (inside(c)) return c;
  return null;
}
function hitComponentRef(w) {
  for (const [ref, b] of ED.refBoxes || []) {
    if (w.x >= b.x0 && w.x <= b.x1 && w.y >= b.y0 && w.y <= b.y1)
      return ref;
  }
  return null;
}
function hitComponentValue(w) {
  for (const [ref, b] of ED.valBoxes || []) {
    if (w.x >= b.x0 && w.x <= b.x1 && w.y >= b.y0 && w.y <= b.y1)
      return ref;
  }
  return null;
}
function hitPin(w) {
  let best = null, bd = 12 / ED.zoom;
  for (const c of ED.doc.components || [])
    for (const p of c.pins || []) {
      const d = Math.hypot(p.x - w.x, p.y - w.y);
      if (d < bd) { bd = d; best = { ref: c.ref, index: p.i, x: p.x, y: p.y }; }
    }
  return best;
}
function hitWire(w) {
  const h = hitWireSeg(w);
  return h ? h.wire : -1;
}
// The wire *and* the segment under the cursor: dragging a wire moves that
// segment, perpendicular to itself, the way the desktop app does.
function hitWireSeg(w) {
  let best = null, bd = 8 / ED.zoom;
  for (const wire of ED.doc.wires || []) {
    for (let i = 1; i < wire.pts.length; ++i) {
      const [x0, y0] = wire.pts[i - 1], [x1, y1] = wire.pts[i];
      const vx = x1 - x0, vy = y1 - y0, L2 = vx * vx + vy * vy;
      let t = L2 ? ((w.x - x0) * vx + (w.y - y0) * vy) / L2 : 0;
      t = Math.max(0, Math.min(1, t));
      const d = Math.hypot(w.x - (x0 + t * vx), w.y - (y0 + t * vy));
      if (d < bd) { bd = d; best = { wire: wire.i, seg: i - 1 }; }
    }
  }
  return best;
}
// A grabbable wire *vertex*: a bend or a free end that no pin holds. Pin-bound
// ends are skipped (the pin stays where it is); interior pin bindings are not
// visible in the geometry, so the backend rejects them. Dragging a vertex
// moves it in 2D while its neighbours stretch -- the Virtuoso corner grab.
function hitWireVertex(w) {
  let best = null, bd = 8 / ED.zoom;
  for (const wire of ED.doc.wires || []) {
    const n = wire.pts.length;
    if (n < 2) continue;
    for (let k = 0; k < n; ++k) {
      if (k === 0 && wire.a && wire.a.pin) continue;
      if (k + 1 === n && wire.b && wire.b.pin) continue;
      const d = Math.hypot(w.x - wire.pts[k][0], w.y - wire.pts[k][1]);
      if (d < bd) { bd = d; best = { wire: wire.i, vertex: k }; }
    }
  }
  return best;
}
// Where the wire tool's next vertex lands: a pin under the cursor, else a
// point on a nearby wire (magnetic snap -- wiring into the middle of another
// wire T-connects exactly where the user clicked), else the grid point.
function snapWireTarget(w) {
  const pin = hitPin(w);
  if (pin) return { x: pin.x, y: pin.y, pin };
  let best = null, bd = 6 / ED.zoom;
  for (const wire of ED.doc.wires || []) {
    for (let i = 1; i < wire.pts.length; ++i) {
      const [x0, y0] = wire.pts[i - 1], [x1, y1] = wire.pts[i];
      const vx = x1 - x0, vy = y1 - y0, L2 = vx * vx + vy * vy;
      let t = L2 ? ((w.x - x0) * vx + (w.y - y0) * vy) / L2 : 0;
      t = Math.max(0, Math.min(1, t));
      const qx = x0 + t * vx, qy = y0 + t * vy;
      const d = Math.hypot(w.x - qx, w.y - qy);
      if (d < bd) { bd = d; best = { x: qx, y: qy, pin: null }; }
    }
  }
  return best || { x: snap(w.x), y: snap(w.y), pin: null };
}
// A net label under the cursor (so it can be selected and deleted).
function hitLabel(w) {
  const ctx = canvas().getContext('2d');
  ctx.font = "12px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
  for (let i = (ED.doc.labels || []).length - 1; i >= 0; --i) {
    const l = ED.doc.labels[i];
    const tw = ctx.measureText(l.name || '').width + 8;
    if (Math.abs(w.x - l.x) <= tw / 2 && Math.abs(w.y - l.y) <= 9) return i;
  }
  return -1;
}

/* ----------------------------------------------------------- the events --- */
function bindCanvas() {
  const c = canvas();
  c.addEventListener('mousedown', (e) => {
    c.focus();
    const w = toWorld(e.clientX, e.clientY);
    if (e.button === 1 || e.button === 2 || e.shiftKey && e.button === 0 && e.altKey) {
      ED.drag = { mode: 'pan', sx: e.clientX, sy: e.clientY, px: ED.pan.x, py: ED.pan.y };
      return;
    }
    if (e.button !== 0) return;

    if (ED.placing && SHAPE_KINDS.has(ED.placing)) {
      const p = { x: snap(w.x), y: snap(w.y) };
      ED.shapeDraft = { kind: ED.placing, x0: p.x, y0: p.y,
                        x1: p.x, y1: p.y };
      draw();
      return;
    }

    if (ED.placing === 'AARROW' || ED.arrowDraft) {
      const p = { x: snap(w.x), y: snap(w.y) };
      if (!ED.arrowDraft) {
        ED.arrowDraft = { pts: [p] };
        setStatus('Arrow/line: click each corner; Enter or double-click finishes; Esc cancels.');
      } else {
        const last = ED.arrowDraft.pts[ED.arrowDraft.pts.length - 1];
        if (Math.hypot(p.x - last.x, p.y - last.y) > 0.5)
          ED.arrowDraft.pts.push(p);
      }
      draw();
      return;
    }

    if (ED.placing) {
      const x = snap(w.x), y = snap(w.y);
      const op = { op: 'add', kind: ED.placing, x: x, y: y,
                   rot: ED.placeRot,
                   flip_h: ED.placeFlipH ? 1 : 0,
                   flip_v: ED.placeFlipV ? 1 : 0 };
      const kindInfo = ED.palette.find((k) => k.token === ED.placing);
      if (kindInfo && (kindInfo.token === 'V' || kindInfo.token === 'I'))
        op.value = '';
      docSet([op]);
      return;   // stay armed: several can be dropped in a row
    }

    if (ED.tool === 'wire') {
      // In the wire tool a click always wires: it starts a wire, or commits
      // the next segment. Moving a wire is the select tool's job.
      const started = !ED.wireFrom;
      wireClick(w);
      if (started) {
        ED.wireDrag = { sx: ED.wireFrom.x, sy: ED.wireFrom.y, moved: false };
      }
      return;
    }

    // Placing net names: every click on a net takes the next name.
    if (ED.labelQueue.length) {
      placeLabelAt(w);
      return;
    }

    // A net label: click it to select it (Del removes it).
    const li = hitLabel(w);
    if (li >= 0) {
      ED.selection.clear();
      ED.selWire = -1;
      ED.selLabel = li;
      const l = ED.doc.labels[li];
      ED.drag = {
        mode: 'label', i: li, sx: w.x, sy: w.y,
        ox: l.x, oy: l.y,
      };
      docSet([{ op: 'begin' }]);
      afterChange();
      return;
    }
    ED.selLabel = -1;

    // A reference/value label: select its component and drag the annotation
    // block. This is hit-tested before the component body so grabbing "R1"
    // does not start moving the part itself.
    const labelRef = hitComponentRef(w);
    if (labelRef) {
      const cc = (ED.doc.components || []).find((x) => x.ref === labelRef);
      if (cc) {
        ED.selection.clear();
        ED.selection.add(labelRef);
        ED.selWire = -1;
        ED.drag = {
          mode: 'ref', ref: labelRef, sx: w.x, sy: w.y,
          ox: Number(cc.label_dx) || 0, oy: Number(cc.label_dy) || 0,
        };
        docSet([{ op: 'begin' }]);
        afterChange();
        return;
      }
    }
    const valueRef = hitComponentValue(w);
    if (valueRef) {
      const cc = (ED.doc.components || []).find((x) => x.ref === valueRef);
      if (cc) {
        ED.selection.clear();
        ED.selection.add(valueRef);
        ED.selWire = -1;
        ED.drag = {
          mode: 'value', ref: valueRef, sx: w.x, sy: w.y,
          ox: Number(cc.value_dx) || 0, oy: Number(cc.value_dy) || 0,
        };
        docSet([{ op: 'begin' }]);
        afterChange();
        return;
      }
    }

    // Resize handles belong to the selected shape and sit above everything else.
    const sh = selectedShape();
    if (sh) {
      const handle = hitShapeHandle(w, sh);
      if (handle) {
        ED.shapeResize = {
          ref: sh.ref, handle: handle, kind: sh.kind,
          rot: sh.rot || 0, flip_h: !!sh.flip_h, flip_v: !!sh.flip_v,
          x0: sh.x, y0: sh.y, w0: sh.w || 44, h0: sh.h || 32,
        };
        docSet([{ op: 'begin' }]);
        return;
      }
    }

    // select / start a move
    const comp = hitComponent(w);
    if (comp) {
      if (e.shiftKey) {
        if (ED.selection.has(comp.ref)) ED.selection.delete(comp.ref);
        else ED.selection.add(comp.ref);
      } else if (!ED.selection.has(comp.ref)) {
        // Replacing the selection drops the wires that belonged to the old
        // group. Clicking a component that is *already* selected keeps them,
        // which is what makes a marquee-selected circuit move as one unit.
        ED.selection.clear();
        ED.selection.add(comp.ref);
        ED.wireSel.clear();
      }
      ED.selWire = -1;
      ED.drag = {
        mode: 'move', sx: w.x, sy: w.y,        origin: new Map(Array.from(ED.selection).map((r) => {
          const cc = (ED.doc.components || []).find((x) => x.ref === r);
          return [r, { x: cc.x, y: cc.y }];
        })),
        moved: false,
      };
      // One undo step for the whole drag, not one per mouse move.
      docSet([{ op: 'begin' }]);
      afterChange();
      return;
    }
    // A grab on a wire's *vertex* (a bend or a free end) moves that vertex
    // in 2D while its neighbours stretch -- the Virtuoso corner grab. The
    // carry (other wires' vertices and labels sharing the point) is recorded
    // by identity at drag start, so it tracks the whole gesture instead of
    // freezing after the first step.
    const vhit = hitWireVertex(w);
    if (vhit) {
      const wire = (ED.doc.wires || []).find((x) => x.i === vhit.wire);
      if (wire) {
        const vx = wire.pts[vhit.vertex][0], vy = wire.pts[vhit.vertex][1];
        const carry = [];
        const lab = [];
        for (const ow of ED.doc.wires || []) {
          if (ow.i === vhit.wire) continue;
          for (let q = 0; q < ow.pts.length; ++q) {
            if (q === 0 && ow.a && ow.a.pin) continue;
            if (q + 1 === ow.pts.length && ow.b && ow.b.pin) continue;
            if (ow.pts[q][0] === vx && ow.pts[q][1] === vy)
              carry.push(ow.i + ':' + q);
          }
        }
        for (const l of ED.doc.labels || [])
          if (l.ax === vx && l.ay === vy) lab.push(String(l.i));
        ED.selection.clear();
        ED.wireSel.clear();
        ED.wireSel.add(vhit.wire);
        ED.selWire = vhit.wire;
        ED.drag = {
          mode: 'wvertex', wire: vhit.wire, vertex: vhit.vertex,
          sx: w.x, sy: w.y, lastDx: 0, lastDy: 0,
          carry: carry.join(','), labels: lab.join(','),
        };
        docSet([{ op: 'begin' }]);
        afterChange();
        return;
      }
    }
    const wh = hitWireSeg(w);
    if (wh) {
      // A wire that is part of a marquee selection moves with the group. Only
      // a wire clicked outside the current selection starts a segment drag.
      if (ED.wireSel.has(wh.wire) &&
          (ED.selection.size > 0 || ED.wireSel.size > 1)) {
        ED.drag = {
          mode: 'move', sx: w.x, sy: w.y,
          origin: new Map(Array.from(ED.selection).map((r) => {
            const cc = (ED.doc.components || []).find((x) => x.ref === r);
            return [r, { x: cc.x, y: cc.y }];
          })),
          moved: false,
        };
        docSet([{ op: 'begin' }]);
        afterChange();
        return;
      }
      ED.selection.clear();
      ED.wireSel.clear();
      ED.selWire = wh.wire;
      // Grabbing a wire drags the *segment* under the cursor: it moves
      // perpendicular to itself, so its neighbours stretch instead of the
      // whole route going diagonal.
      ED.drag = { mode: 'wire', wire: wh.wire, seg: wh.seg, sx: w.x, sy: w.y };
      docSet([{ op: 'begin' }]);
      afterChange();
      return;
    }
    ED.selection.clear();
    ED.wireSel.clear();
    ED.selWire = -1;
    ED.drag = { mode: 'marquee', sx: w.x, sy: w.y, x0: w.x, y0: w.y, x1: w.x, y1: w.y };
    afterChange();
  });

  c.addEventListener('dblclick', (e) => {
    if (ED.arrowDraft) {
      e.preventDefault();
      finishArrowDraft();
      return;
    }
    const li = hitLabel(toWorld(e.clientX, e.clientY));
    if (li < 0) return;
    e.preventDefault();
    ED.selLabel = li;
    afterChange();
    const input = document.querySelector('#props input[type=text]');
    if (input) { input.focus(); input.select(); }
  });

  c.addEventListener('mousemove', (e) => {
    const w = toWorld(e.clientX, e.clientY);
    ED.mouse = { x: snap(w.x), y: snap(w.y) };
    ED.mouseRaw = { x: w.x, y: w.y };
    if (ED.wireDrag) {
      // A drag in the wire tool: the wire follows the cursor, and releasing
      // commits it.
      if (Math.hypot(ED.mouse.x - ED.wireDrag.sx, ED.mouse.y - ED.wireDrag.sy) > 4)
        ED.wireDrag.moved = true;
      draw();
      return;
    }
    if (ED.shapeResize) {
      const g = resizeShapeGeometry(ED.shapeResize, ED.mouse);
      docSet([{ op: 'shape_geom', ref: ED.shapeResize.ref,
                x: g.x, y: g.y, w: g.w, h: g.h }]);
      return;
    }
    if (ED.shapeDraft) {
      ED.shapeDraft.x1 = ED.mouse.x;
      ED.shapeDraft.y1 = ED.mouse.y;
      draw();
      return;
    }
    if (!ED.drag) {
      // The ghost follows the cursor, and the wire preview follows it too.
      if (ED.wireFrom || ED.placing || ED.labelQueue.length) draw();
      return;
    }
    if (ED.drag.mode === 'pan') {
      ED.pan.x = ED.drag.px + (e.clientX - ED.drag.sx);
      ED.pan.y = ED.drag.py + (e.clientY - ED.drag.sy);
      draw();
      return;
    }
    if (ED.drag.mode === 'move') {
      const dx = snap(w.x - ED.drag.sx), dy = snap(w.y - ED.drag.sy);
      if (!dx && !dy) return;
      ED.drag.moved = true;
      const ops = [];
      for (const [ref, o] of ED.drag.origin)
        ops.push({ op: 'move', ref: ref, x: o.x + dx, y: o.y + dy });
      // The selected wires come along with the components.
      const ddx = dx - (ED.drag.lastDx || 0), ddy = dy - (ED.drag.lastDy || 0);
      if (ddx || ddy) {
        ED.drag.lastDx = dx;
        ED.drag.lastDy = dy;
        for (const wi of ED.wireSel)
          ops.push({ op: 'move_wire', wire: wi, seg: -1, dx: ddx, dy: ddy,
                     move_pins: true });
      }
      docSet(ops);
      return;
    }
    if (ED.drag.mode === 'wire') {
      const dx = snap(w.x - ED.drag.sx), dy = snap(w.y - ED.drag.sy);
      if (!dx && !dy) return;
      // The move is relative, so send only what has changed since the last
      // step -- otherwise the drag compounds and the wire flies away.
      const ddx = dx - (ED.drag.lastDx || 0);
      const ddy = dy - (ED.drag.lastDy || 0);
      if (!ddx && !ddy) return;
      ED.drag.lastDx = dx;
      ED.drag.lastDy = dy;
      docSet([{ op: 'move_wire', wire: ED.drag.wire, seg: ED.drag.seg, dx: ddx, dy: ddy }]);
      return;
    }
    if (ED.drag.mode === 'wvertex') {
      // The vertex drag: send the step since the last event. The backend
      // moves the vertex and the carry list by it -- by identity, so the
      // carry keeps tracking for the whole gesture.
      const dx = snap(w.x - ED.drag.sx), dy = snap(w.y - ED.drag.sy);
      if (!dx && !dy) return;
      const ddx = dx - ED.drag.lastDx;
      const ddy = dy - ED.drag.lastDy;
      if (!ddx && !ddy) return;
      ED.drag.lastDx = dx;
      ED.drag.lastDy = dy;
      docSet([{ op: 'move_vertex', wire: ED.drag.wire,
                vertex: ED.drag.vertex, dx: ddx, dy: ddy,
                carry: ED.drag.carry, labels: ED.drag.labels }]);
      return;
    }
    if (ED.drag.mode === 'label') {
      // Move only the displayed text point; its anchor stays attached to the
      // net, so dragging a name never changes connectivity.
      const dx = snap(w.x - ED.drag.sx), dy = snap(w.y - ED.drag.sy);
      if (!dx && !dy) return;
      docSet([{ op: 'move_label', i: ED.drag.i,
                x: ED.drag.ox + dx, y: ED.drag.oy + dy }]);
      return;
    }
    if (ED.drag.mode === 'ref' || ED.drag.mode === 'value') {
      // One schematic unit granularity; the component itself does not move.
      const dx = Math.round(w.x - ED.drag.sx);
      const dy = Math.round(w.y - ED.drag.sy);
      const op = ED.drag.mode === 'ref' ? 'label_offset' : 'value_offset';
      docSet([{ op: op, ref: ED.drag.ref,
                x: ED.drag.ox + dx, y: ED.drag.oy + dy }]);
      return;
    }
    if (ED.drag.mode === 'marquee') {
      ED.drag.x1 = w.x; ED.drag.y1 = w.y;
      const ctx = canvas().getContext('2d');
      draw();
      ctx.save();
      ctx.translate(ED.pan.x, ED.pan.y);
      ctx.scale(ED.zoom, ED.zoom);
      ctx.strokeStyle = '#2f6fed';
      ctx.fillStyle = 'rgba(47,111,237,0.08)';
      const x = Math.min(ED.drag.x0, ED.drag.x1), y = Math.min(ED.drag.y0, ED.drag.y1);
      const ww = Math.abs(ED.drag.x1 - ED.drag.x0), hh = Math.abs(ED.drag.y1 - ED.drag.y0);
      ctx.fillRect(x, y, ww, hh);
      ctx.strokeRect(x, y, ww, hh);
      ctx.restore();
    }
  });

  window.addEventListener('mouseup', () => {
    if (ED.shapeResize) {
      ED.shapeResize = null;
      docSet([{ op: 'end' }]);
      afterChange();
      return;
    }
    if (ED.shapeDraft) {
      finishShapeDraft();
      return;
    }
    if (ED.wireDrag) {
      // Releasing the mouse after a drag in the wire tool commits the wire.
      const drag = ED.wireDrag;
      ED.wireDrag = null;
      if (drag.moved) {
        // The same magnetic target a click uses (pin > nearby wire > grid),
        // so the drag-release lands exactly where the click path would.
        wireCommit(snapWireTarget(ED.mouseRaw));
        endWiring();
      }
      return;
    }
    if (ED.drag && ED.drag.mode === 'marquee') {
      // A marquee takes the components *and* the wires it sweeps over.
      const x0 = Math.min(ED.drag.x0, ED.drag.x1), x1 = Math.max(ED.drag.x0, ED.drag.x1);
      const y0 = Math.min(ED.drag.y0, ED.drag.y1), y1 = Math.max(ED.drag.y0, ED.drag.y1);
      const inBox = (x, y) => x >= x0 && x <= x1 && y >= y0 && y <= y1;
      for (const c of ED.doc.components || [])
        if (inBox(c.bbox[0], c.bbox[1]) || inBox(c.bbox[2], c.bbox[3]) ||
            inBox((c.bbox[0] + c.bbox[2]) / 2, (c.bbox[1] + c.bbox[3]) / 2))
          ED.selection.add(c.ref);
      for (const w of ED.doc.wires || []) {
        let hit = false;
        for (let i = 1; i < w.pts.length && !hit; ++i)
          hit = segRectHit(w.pts[i - 1], w.pts[i], x0, y0, x1, y1);
        if (hit) ED.wireSel.add(w.i);
      }
      afterChange();
    }
    if (ED.drag && ED.drag.mode === 'move') docSet([{ op: 'end' }]);
    if (ED.drag && ED.drag.mode === 'wire') docSet([{ op: 'end' }]);
    if (ED.drag && ED.drag.mode === 'wvertex') docSet([{ op: 'end' }]);
    if (ED.drag && ED.drag.mode === 'label') docSet([{ op: 'end' }]);
    if (ED.drag && ED.drag.mode === 'ref') docSet([{ op: 'end' }]);
    if (ED.drag && ED.drag.mode === 'value') docSet([{ op: 'end' }]);
    if (ED.drag) { ED.drag = null; afterChange(); }
  });

  c.addEventListener('wheel', (e) => {
    e.preventDefault();
    const before = toWorld(e.clientX, e.clientY);
    ED.zoom = Math.max(0.2, Math.min(4, ED.zoom * (e.deltaY < 0 ? 1.12 : 1 / 1.12)));
    const after = toWorld(e.clientX, e.clientY);
    ED.pan.x += (after.x - before.x) * ED.zoom;
    ED.pan.y += (after.y - before.y) * ED.zoom;
    draw();
  }, { passive: false });

  c.addEventListener('contextmenu', (e) => e.preventDefault());
}

/* The letter keys place parts, exactly as in the desktop app -- so the two
 * front-ends feel the same. "g" is ground, Shift+G the supply rail, and
 * "m"/"q" toggle between the two transistor polarities. */
const PLACE_KEYS = {
  r: 'R', c: 'C', l: 'L', v: 'V', b: 'I', d: 'D',
  t: 'T', k: 'K', o: 'OPAMP', g: 'GND',
};

function bindKeys() {
  document.addEventListener('keydown', (e) => {
    // A modal dialog (the help) owns the keyboard while it is open.
    const dlg = document.querySelector('dialog[open]');
    if (dlg) {
      if (e.key === 'Escape') { e.preventDefault(); dlg.close(); }
      return;
    }
    // Text fields keep their own keystrokes.
    const tag = (document.activeElement || {}).tagName;
    if (['INPUT', 'TEXTAREA', 'SELECT'].includes(tag)) return;

    const ctrl = e.ctrlKey || e.metaKey;
    const shift = e.shiftKey;
    const k = e.key;

    if (k === 'Escape') {
      // Cancel whatever is in progress: the armed part, the wire being
      // drawn, the queued net names and the selection -- the desktop's Esc.
      ED.arrowDraft = null;
      ED.shapeDraft = null;
      ED.shapeResize = null;
      ED.placing = null;
      endWiring();
      ED.labelQueue = [];
      ED.tool = 'select';
      ED.selection.clear();
      ED.selWire = -1; ED.selLabel = -1;
      setStatus('');
      syncTools(); syncPalette(); afterChange();
      return;
    }
    if (k === 'Delete' || k === 'Backspace') {
      e.preventDefault();
      if (ED.selLabel >= 0) {
        docSet([{ op: 'delete_label', i: ED.selLabel }]);
        ED.selLabel = -1;
        return;
      }
      deleteSel();
      return;
    }
    if (k === 'Enter' && ED.arrowDraft) {
      e.preventDefault();
      finishArrowDraft();
      return;
    }
    if (k === 'Enter' && ED.tool === 'wire' && ED.wireFrom) {
      e.preventDefault();
      // Enter ends the wire. The last click already committed the segment; the
      // rubber band is only a preview. Committing it here used to add a
      // segment to wherever the cursor had drifted, pulling the endpoint away
      // from the wire it had just reached.
      endWiring();
      return;
    }
    if (k === 'F1') { e.preventDefault(); showHelp(); return; }
    if (ctrl && k === 'Enter') { e.preventDefault(); window.runAnalysis(); return; }
    if (ctrl && (k === 'z' || k === 'Z')) { e.preventDefault(); docUndo(); return; }
    if (ctrl && (k === 'y' || k === 'Y' || (shift && (k === 'z' || k === 'Z')))) {
      e.preventDefault(); docRedo(); return;
    }
    if (ctrl && (k === 'c' || k === 'C')) {
      e.preventDefault();
      copySelection();
      return;
    }
    if (ctrl && (k === 'v' || k === 'V')) {
      e.preventDefault();
      pasteClipboard();
      return;
    }

    // Space rotates, Shift+Space flips horizontally, Ctrl+Space flips
    // vertically -- the desktop's scheme. The armed part is rotated while
    // placing, otherwise the selection is. While wiring, Space swaps the
    // route (horizontal-first or vertical-first).
    if (k === ' ') {
      e.preventDefault();
      if (ED.tool === 'wire' && ED.wireFrom) {
        ED.wireHFirst = !ED.wireHFirst;
        setStatus('Wire route: press Space again to swap.');
        draw();
        return;
      }
      if (ctrl) flipGhost(false);
      else if (shift) flipGhost(true);
      else rotateGhost(90);
      return;
    }
    if (ctrl || e.altKey) return;   // leave the other combos to the browser

    const lower = k.length === 1 ? k.toLowerCase() : '';
    if (!lower) return;

    // "?" opens the help as well.
    if (k === '?') { showHelp(); return; }

    // Undo / redo, the desktop's bare letters.
    if (lower === 'u') { shift ? docRedo() : docUndo(); return; }

    // Wire and net labels.
    if (lower === 'w') {
      ED.tool = 'wire'; ED.placing = null;
      syncTools(); syncPalette(); draw();
      return;
    }
    if (lower === 'n') {
      // The dialog focuses its text field synchronously; without this the
      // browser's default action would insert the triggering "n" into it.
      e.preventDefault();
      labelWire();
      return;
    }
    // The component menu: every part, as a list.
    if (lower === 'i') { openComponentList(); return; }

    // Frame every component.
    if (lower === 'f' && !shift) { frameAll(); return; }

    // Parts.
    if (shift) {
      if (lower === 'g') { armPlacement('VDD'); return; }
      // Shift+M / Shift+Q pick the P-type straight away; pressing M or Q
      // again while placing switches to the P-type.
      if (lower === 'm') { armPlacement('PMOS'); return; }
      if (lower === 'q') { armPlacement('PNP'); return; }
      return;
    }
    if (lower === 'm') {
      armPlacement(ED.placing === 'NMOS' ? 'PMOS' : 'NMOS'); return;
    }
    if (lower === 'q') {
      armPlacement(ED.placing === 'NPN' ? 'PNP' : 'NPN'); return;
    }
    if (PLACE_KEYS[lower]) { armPlacement(PLACE_KEYS[lower]); return; }
  });
}

// Arm a part for placement (the palette does the same by click).
function finishShapeDraft() {
  const d = ED.shapeDraft;
  ED.shapeDraft = null;
  if (!d) return;
  let w = Math.abs(d.x1 - d.x0);
  let h = Math.abs(d.y1 - d.y0);
  if (w < 6 && h < 6) {
    // A plain click still places the familiar default-sized object.
    const x = snap(d.x0), y = snap(d.y0);
    const defW = (d.kind === 'ACIRC' || d.kind === 'ADIAM') ? 44 : 44;
    const defH = (d.kind === 'ACIRC' || d.kind === 'ADIAM') ? 44 :
                 (d.kind === 'ATRI' ? 38 : 32);
    docSet([{ op: 'add', kind: d.kind, x: x, y: y,
              w: defW, h: defH, opacity: 100, layer: 'foreground' }]);
    draw();
    return;
  }
  w = Math.max(6, w);
  h = Math.max(6, h);
  const cx = snap((d.x0 + d.x1) / 2), cy = snap((d.y0 + d.y1) / 2);
  docSet([{ op: 'add', kind: d.kind, x: cx, y: cy,
            w: w, h: h, opacity: 100, layer: 'foreground' }]);
  draw();
}

function finishArrowDraft() {
  const draft = ED.arrowDraft;
  ED.arrowDraft = null;
  if (!draft || draft.pts.length < 2) {
    ED.placing = null;
    setStatus('');
    syncPalette();
    draw();
    return;
  }
  const origin = draft.pts[0];
  const points = draft.pts
    .map((p) => (p.x - origin.x) + ',' + (p.y - origin.y))
    .join(';');
  docSet([{ op: 'add', kind: 'AARROW', x: origin.x, y: origin.y,
            points: points, stroke: '#10141a',
            arrow_start: false, arrow_end: true }]);
  ED.placing = null;
  syncPalette();
  setStatus('');
}

function armPlacement(token) {
  // Leaving the wire tool finishes the wire (and joins it to a neighbour it
  // meets end to end), exactly like the desktop's tool switch.
  if (ED.tool === 'wire') endWiring();
  ED.arrowDraft = null;
  ED.shapeDraft = null;
  ED.shapeResize = null;
  ED.labelQueue = [];
  ED.placing = token;
  ED.placeRot = 0; ED.placeFlipH = false; ED.placeFlipV = false;
  ED.tool = 'select';
  syncTools(); syncPalette(); draw();
}

// Rotate / flip the armed part, or the selection when nothing is armed.
function rotateGhost(delta) {
  if (ED.placing) {
    ED.placeRot = ((ED.placeRot + delta) % 360 + 360) % 360;
    draw();
    return;
  }
  if (ED.selection.size) rotateSel(1);
}
function flipGhost(horizontal) {
  if (ED.placing) {
    if (horizontal) ED.placeFlipH = !ED.placeFlipH;
    else ED.placeFlipV = !ED.placeFlipV;
    draw();
    return;
  }
  if (ED.selection.size) flipSel(horizontal ? 'h' : 'v');
}

function rotateSel(dir) {
  const ops = [];
  ED.selection.forEach((r) => ops.push({ op: 'rotate', ref: r, dir: dir }));
  docSet(ops);
}
function flipSel(axis) {
  const ops = [];
  ED.selection.forEach((r) => ops.push({ op: 'flip', ref: r, axis: axis }));
  docSet(ops);
}
function deleteSel() {
  const ops = [];
  // Deleting a wire shifts the indices above it, so go from the highest
  // index down. Ascending order deleted only the first wire of a marquee.
  const wires = Array.from(new Set([
    ...Array.from(ED.wireSel),
    ...(ED.selWire >= 0 ? [ED.selWire] : []),
  ])).sort((a, b) => b - a);
  for (const i of wires) ops.push({ op: 'delete_wire', i: i });
  ED.selection.forEach((r) => ops.push({ op: 'remove', ref: r }));
  ED.selection.clear();
  ED.wireSel.clear();
  ED.selWire = -1;
  docSet(ops);
}

// Copy the selection (and the wires between it) into the engine's clipboard.
function copySelection() {
  if (!ED.selection.size) { setStatus('nothing selected to copy', true); return; }
  docSet([{ op: 'copy', refs: Array.from(ED.selection).join(',') }]);
  setStatus('Copied ' + ED.selection.size + ' component(s)');
}

// Paste the clipboard at the cursor, the way the desktop does.
function pasteClipboard() {
  const x = snap(ED.mouse.x), y = snap(ED.mouse.y);
  docSet([{ op: 'paste', x: x, y: y }]);
  // The engine selects what it pasted.
  const sel = (ED.doc && ED.doc.selected) || [];
  ED.selection.clear();
  sel.forEach((r) => ED.selection.add(r));
  afterChange();
  if (sel.length) setStatus('Pasted ' + sel.length + ' component(s)');
}
function labelWire() {
  // The desktop's flow, in an in-app dialog: type the names (space
  // separated), then click each net to place them one by one.
  if (ED.tool === 'wire') endWiring();
  const dlg = document.getElementById('netlabel');
  if (!dlg) return;
  const input = $('netlabel-input');
  input.value = '';
  dlg.showModal();
  input.focus();
}

// Place the next queued net name on the net under the cursor.
function placeLabelAt(w) {
  const wi = hitWire(w);
  if (wi < 0) {
    setStatus('click a wire to place the net name', true);
    return;
  }
  const name = ED.labelQueue.shift();
  docSet([{ op: 'label', i: wi, name: name, x: ED.mouse.x, y: ED.mouse.y }]);
  if (!ED.labelQueue.length) {
    setStatus('');
    draw();
  } else {
    setStatus('Net label: click a net to place "' + ED.labelQueue[0] + '".');
  }
}

// Leave wiring mode. Whatever is already committed stays on the canvas; only
// the segment in progress is dropped. The finished wire is then joined to any
// other wire it meets end to end, so the two become one shape (Virtuoso).
function endWiring() {
  const wi = ED.wireIndex;
  ED.wireFrom = null;
  ED.wireIndex = -1;
  ED.wirePts = [];
  // A join can remove a wire and shift the indices, so any wire selection is
  // no longer meaningful.
  ED.wireSel.clear();
  ED.selWire = -1;
  // Always run the join normaliser on finish. It is global: it merges every
  // collinear overlap, including L+L and overlaps that are not at an endpoint.
  if (wi >= 0) docSet([{ op: 'join', wire: wi }]);
  else draw();
}

// A click in the wire tool: the first one starts the wire, every later one
// commits a segment and continues from there (the desktop's behaviour).
function wireClick(w) {
  // Magnetic target: a pin under the cursor, else a point on a nearby wire,
  // else the grid point -- the same rule the preview shows.
  const target = snapWireTarget(w);
  if (!ED.wireFrom) {
    ED.wireFrom = target;
    ED.wirePts = [{ x: target.x, y: target.y }];
    ED.wireIndex = -1;
    draw();
    return;
  }
  wireCommit(target);
}

// Commit the segment from the last point to the target.
function wireCommit(target) {
  const last = ED.wirePts[ED.wirePts.length - 1];
  if (target.x === last.x && target.y === last.y) return;

  const endPin = {
    end_pin: target.pin ? 'true' : 'false',
    end_ref: target.pin ? target.pin.ref : '',
    end_index: target.pin ? String(target.pin.index) : '0',
  };
  let op;
  if (ED.wireIndex < 0) {
    op = Object.assign({
      op: 'wire',
      x0: ED.wireFrom.x, y0: ED.wireFrom.y,
      x1: target.x, y1: target.y,
      h_first: ED.wireHFirst ? 1 : 0,
      start_pin: ED.wireFrom.pin ? 'true' : 'false',
      start_ref: ED.wireFrom.pin ? ED.wireFrom.pin.ref : '',
      start_index: ED.wireFrom.pin ? String(ED.wireFrom.pin.index) : '0',
    }, endPin);
  } else {
    op = Object.assign({
      op: 'wire_extend',
      wire: ED.wireIndex,
      x: target.x, y: target.y,
      h_first: ED.wireHFirst ? 1 : 0,
    }, endPin);
  }
  docSet([op]);
  if (ED.wireIndex < 0) ED.wireIndex = (ED.doc.wires || []).length - 1;
  // The engine reports the wire it kept. End-to-end joins happen in
  // endWiring(), so while a route is still being drawn this is just the wire
  // being extended.
  if (typeof ED.doc.last_wire === 'number' && ED.doc.last_wire >= 0)
    ED.wireIndex = ED.doc.last_wire;
  const wire = ED.doc.wires && ED.doc.wires[ED.wireIndex];
  ED.wirePts = wire
    ? wire.pts.map((p) => ({ x: p[0], y: p[1] }))
    : [{ x: target.x, y: target.y }];
  ED.wireFrom = { x: target.x, y: target.y, pin: target.pin };

  // Only a component terminal finishes the wire. Landing on another wire's
  // vertex must NOT finish it: an L-shaped wire often turns exactly on the
  // endpoint of a straight wire, and the next click must be able to add the
  // perpendicular leg. The overlap/join is resolved on Enter/Esc/double-click.
  if (target.pin) {
    endWiring();
  } else {
    draw();
  }
}

/* ------------------------------------------------------------ palette --- */

// The parts that really have a shortcut key (the desktop's set). Only these
// are shown with one -- the op-amp is "O", not "U" (U is undo).
const PALETTE_SHORTCUTS = {
  R: 'R', C: 'C', L: 'L', V: 'V', I: 'B', D: 'D',
  NMOS: 'M', PMOS: 'Shift+M', NPN: 'Q', PNP: 'Shift+Q',
  OPAMP: 'O', GND: 'G', VDD: 'Shift+G', T: 'T', K: 'K',
};

function buildPalette() {
  const p = backend('envlp_doc_palette');
  ED.palette = p.kinds;
  const host = document.getElementById('palette-list');
  for (const k of p.kinds) {
    const b = document.createElement('button');
    b.className = 'part';
    b.dataset.token = k.token;
    b.dataset.group = k.group || 'part';
    b.title = k.label + (k.group === 'note' ? ' — notation' : ' — reference prefix ' + k.prefix);
    const cv = document.createElement('canvas');
    // The backing store must be dpr times the CSS size; scaling a 74x44
    // backing store by dpr drew the symbol twice as large and clipped it to
    // the top-left corner on a HiDPI screen.
    const dpr = window.devicePixelRatio || 1;
    const cw = 74, ch = 44;
    cv.width = Math.round(cw * dpr);
    cv.height = Math.round(ch * dpr);
    cv.style.width = cw + 'px';
    cv.style.height = ch + 'px';
    const ctx = cv.getContext('2d');
    ctx.scale(dpr, dpr);
    const art = ED.art[k.token];
    ctx.save();
    ctx.translate(37, 22);
    const s = 0.42;
    ctx.scale(s, s);
    if (art) {
      ctx.fillStyle = '#10141a';
      for (const f of art.fill) ctx.fill(f);
      ctx.lineCap = 'round';
      for (const st of art.stroke) {
        ctx.strokeStyle = '#10141a';
        ctx.lineWidth = st.w;
        ctx.stroke(st.p);
      }
    }
    ctx.restore();
    // The text note has no fixed artwork; show a "T" preview so the palette
    // tile is not blank.
    if (k.token === 'ATEXT') {
      ctx.fillStyle = '#10141a';
      ctx.font = "bold 18px Helvetica Neue Condensed, HelveticaNeue-Condensed, Helvetica Condensed, Arial Narrow, Helvetica, Arial, sans-serif";
      ctx.textAlign = 'center';
      ctx.textBaseline = 'middle';
      ctx.fillText('T', 37, 22);
    }
    b.appendChild(cv);
    const t = document.createElement('span');
    // The name of the part, and its shortcut when it has one: "Resistor (R)".
    // A bare "U" under the op-amp read like a shortcut, and U is undo.
    const sc = PALETTE_SHORTCUTS[k.token];
    t.textContent = sc ? k.label + ' (' + sc + ')' : k.label;
    b.appendChild(t);
    b.addEventListener('click', () => {
      armPlacement(k.token);
    });
    host.appendChild(b);
  }
}

function showPaletteGroup(group) {
  ED.paletteGroup = group;
  document.querySelectorAll('.palette-tabs button').forEach((b) => {
    b.classList.toggle('active', b.dataset.group === group);
  });
  document.querySelectorAll('#palette-list .part').forEach((b) => {
    b.hidden = b.dataset.group !== group;
  });
  // The palette itself scrolls; a switch should start at the top of the
  // newly shown set rather than at the old scroll position.
  const pal = document.getElementById('palette');
  if (pal) pal.scrollTop = 0;
}

function syncPalette() {
  document.querySelectorAll('#palette-list .part').forEach((b) => {
    b.classList.toggle('armed', b.dataset.token === ED.placing);
  });
}
function syncTools() {
  document.querySelectorAll('.tool').forEach((b) => {
    b.classList.toggle('armed', b.dataset.tool === ED.tool);
  });
}

// The component menu (the I key): the electrical parts only. Notation has its
// own palette tab and must not shadow the real symbolic components here.
function openComponentList() {
  const dlg = document.getElementById('components');
  if (!dlg) return;
  const host = dlg.querySelector('.clist');
  host.innerHTML = '';
  for (const k of ED.palette) {
    if ((k.group || 'part') !== 'part') continue;
    const b = document.createElement('button');
    b.className = 'citem';
    b.textContent = k.label;
    b.title = 'reference prefix ' + k.prefix;
    b.addEventListener('click', () => {
      armPlacement(k.token);
      dlg.close();
    });
    host.appendChild(b);
  }
  if (!dlg.open) dlg.showModal();
}

/* --------------------------------------------------------- properties --- */

// The SI suffixes, the same list (and the same labels) as the desktop's
// value editor.
const SI_SUFFIXES = [
  { s: 'T', label: 'T  tera  (e+12)' },
  { s: 'G', label: 'G  giga  (e+9)' },
  { s: 'M', label: 'M  mega  (e+6)' },
  { s: 'k', label: 'k  kilo  (e+3)' },
  { s: '', label: '(none)  (e0)' },
  { s: 'm', label: 'm  milli (e-3)' },
  { s: 'µ', label: 'µ  micro (e-6)' },
  { s: 'n', label: 'n  nano  (e-9)' },
  { s: 'p', label: 'p  pico  (e-12)' },
  { s: 'f', label: 'f  femto (e-15)' },
];

// Split a value into its number and its SI suffix ("10k" -> ["10", "k"]).
function splitSi(text) {
  const m = /^([-+]?[0-9]*\.?[0-9]+(?:[eE][-+]?[0-9]+)?)\s*(.*)$/.exec(text || '');
  if (!m) return [text || '', ''];
  const num = m[1];
  let suf = (m[2] || '').trim();
  const alias = { Meg: 'M', meg: 'M', MEG: 'M', u: 'µ', K: 'k', T: 'T' };
  if (alias[suf]) suf = alias[suf];
  const known = SI_SUFFIXES.some((x) => x.s === suf);
  return known ? [num, suf] : [num, suf];
}

const isSource = (kind) => kind === 'V' || kind === 'I';

// Source waveform editor. The engine stores one canonical waveform string in
// `value_text`, but the user edits it as a type plus ordinary parameter fields
// (never as a SPICE directive).
const WAVE_DEFAULTS = {
  STEP: ['0', '1', '0'],
  PULSE: ['0', '1', '0', '1n', '1n', '10u', '20u'],
  SIN: ['0', '1', '1k', '0', '0'],
  PWL: ['0', '0', '1u', '1'],
};
const WAVE_LABELS = {
  STEP: ['Initial', 'Final', 'Delay'],
  PULSE: ['V1', 'V2', 'Delay', 'Rise', 'Fall', 'Width', 'Period'],
  SIN: ['Offset', 'Amplitude', 'Freq', 'Delay', 'Theta'],
};
function parseSourceWave(text) {
  const raw = String(text || '').trim();
  if (!raw) return { type: 'DC', args: [] };
  const m = /^([A-Za-z]+)\s*\((.*)\)\s*$/s.exec(raw);
  if (m) {
    let type = m[1].toUpperCase();
    if (type === 'SINE') type = 'SIN';
    const args = m[2].split(/[\s,]+/).filter(Boolean);
    if (type === 'STEP' || type === 'PULSE' || type === 'SIN' ||
        type === 'PWL')
      return { type: type, args: args };
    return { type: 'CUSTOM', args: args, raw: raw };
  }
  if (/^(dc|ac)\b/i.test(raw) || /^[-+]?[0-9.]/.test(raw))
    return { type: 'DC', args: [] };
  return { type: 'CUSTOM', args: [], raw: raw };
}
function waveString(type, args) {
  if (type === 'DC') return '';
  return type + '(' + args.join(' ') + ')';
}

function renderProps() {
  const host = document.getElementById('props');
  host.innerHTML = '';
  if (ED.selLabel >= 0 && ED.doc.labels && ED.doc.labels[ED.selLabel]) {
    const l = ED.doc.labels[ED.selLabel];
    const title = document.createElement('div');
    title.className = 'ttl';
    title.textContent = 'Net label';
    host.appendChild(title);
    const row = document.createElement('div');
    row.className = 'prow';
    const lab = document.createElement('span');
    lab.textContent = 'Name';
    const name = document.createElement('input');
    name.type = 'text';
    name.value = l.name || '';
    name.addEventListener('change', () =>
      docSet([{ op: 'rename_label', i: ED.selLabel, name: name.value }]));
    row.appendChild(lab);
    row.appendChild(name);
    host.appendChild(row);
    const hint = document.createElement('div');
    hint.className = 'status';
    hint.textContent = 'Drag the name to move it; its net connection stays put.';
    host.appendChild(hint);
    return;
  }
  if (ED.selection.size === 1) {
    const ref = Array.from(ED.selection)[0];
    const c = (ED.doc.components || []).find((x) => x.ref === ref);
    if (!c) return;
    // A copy inherits its unit's value and model parameters, so the editor
    // hides those rows exactly as the desktop app does.
    const isCopy = !!c.mirror;
    const row = (label, html) => {
      const d = document.createElement('div');
      d.className = 'prow';
      d.innerHTML = '<span>' + label + '</span>';
      d.appendChild(html);
      host.appendChild(d);
    };
    if (SHAPE_KINDS.has(c.kind) || c.kind === 'AARROW') {
      const stroke = document.createElement('input');
      stroke.type = 'color';
      stroke.value = c.stroke || '#10141a';
      stroke.addEventListener('change', () =>
        docSet([{ op: 'note', ref: ref, field: 'stroke', value: stroke.value }]));
      row('Border', stroke);
      if (SHAPE_KINDS.has(c.kind)) {
        const fillWrap = document.createElement('label');
        fillWrap.className = 'refshow';
        const filled = document.createElement('input');
        filled.type = 'checkbox';
        filled.checked = !!c.filled;
        const fill = document.createElement('input');
        fill.type = 'color';
        fill.value = c.fill || '#ffffff';
        fill.disabled = !filled.checked;
        filled.addEventListener('change', () => {
          fill.disabled = !filled.checked;
          docSet([{ op: 'note', ref: ref, field: 'filled',
                    value: filled.checked ? 'true' : 'false' }]);
        });
        fill.addEventListener('change', () =>
          docSet([{ op: 'note', ref: ref, field: 'fill', value: fill.value }]));
        fillWrap.appendChild(filled);
        fillWrap.appendChild(document.createTextNode(' Fill '));
        fillWrap.appendChild(fill);
        const fillRow = document.createElement('div');
        fillRow.className = 'prow';
        const fl = document.createElement('span');
        fl.textContent = 'Fill';
        fillRow.appendChild(fl);
        fillRow.appendChild(fillWrap);
        host.appendChild(fillRow);
        const makeSize = (label, field, value) => {
          const input = document.createElement('input');
          input.type = 'number';
          input.min = '6';
          input.max = '2000';
          input.step = '1';
          input.value = String(Math.round(value));
          input.addEventListener('change', () => {
            const v = Math.max(6, Math.min(2000, Number(input.value) || 6));
            docSet([{ op: 'note', ref: ref, field: field, value: String(v) }]);
          });
          row(label, input);
        };
        makeSize('Width', 'w', c.w || 44);
        makeSize('Height', 'h', c.h || 32);
        const text = document.createElement('input');
        text.type = 'text';
        text.value = c.value || '';
        text.placeholder = 'Text';
        text.addEventListener('change', () =>
          docSet([{ op: 'value', ref: ref, field: 'value', text: text.value }]));
        row('Text', text);
        makeSize('Text size', 'font_size', c.font_size || 14);
        const align = document.createElement('select');
        align.innerHTML =
          '<option value="lt">Top left</option>' +
          '<option value="ct">Top center</option>' +
          '<option value="rt">Top right</option>' +
          '<option value="lc">Center left</option>' +
          '<option value="cc">Center center</option>' +
          '<option value="rc">Center right</option>' +
          '<option value="lb">Bottom left</option>' +
          '<option value="cb">Bottom center</option>' +
          '<option value="rb">Bottom right</option>';
        align.value = c.text_align || 'cc';
        align.addEventListener('change', () =>
          docSet([{ op: 'note', ref: ref, field: 'align', value: align.value }]));
        row('Text align', align);
      } else if (c.points && c.points.length) {
        const info = document.createElement('div');
        info.className = 'status';
        info.textContent = c.points.length + ' segment point(s)';
        host.appendChild(info);
        const heads = document.createElement('span');
        heads.className = 'refshow';
        const start = document.createElement('input');
        start.type = 'checkbox';
        start.checked = !!c.arrow_start;
        start.title = 'Arrowhead at the start of the line';
        start.addEventListener('change', () =>
          docSet([{ op: 'note', ref: ref, field: 'arrow_start',
                    value: start.checked }]));
        const end = document.createElement('input');
        end.type = 'checkbox';
        end.checked = c.arrow_end !== false;
        end.title = 'Arrowhead at the end of the line';
        end.addEventListener('change', () =>
          docSet([{ op: 'note', ref: ref, field: 'arrow_end',
                    value: end.checked }]));
        heads.appendChild(start);
        heads.appendChild(document.createTextNode(' Start '));
        heads.appendChild(end);
        heads.appendChild(document.createTextNode(' End'));
        row('Arrowheads', heads);
      }
      const opacity = document.createElement('input');
      opacity.type = 'number';
      opacity.min = '0';
      opacity.max = '100';
      opacity.step = '1';
      opacity.value = String(c.opacity ?? 100);
      opacity.addEventListener('change', () => {
        const v = Math.max(0, Math.min(100, Number(opacity.value) || 0));
        docSet([{ op: 'note', ref: ref, field: 'opacity', value: String(v) }]);
      });
      row('Opacity', opacity);
      if (SHAPE_KINDS.has(c.kind)) {
        const layer = document.createElement('select');
        layer.innerHTML =
          '<option value="foreground">In front of circuit</option>' +
          '<option value="background">Behind circuit</option>';
        layer.value = c.layer === 'background' ? 'background' : 'foreground';
        layer.addEventListener('change', () =>
          docSet([{ op: 'note', ref: ref, field: 'layer', value: layer.value }]));
        row('Layer', layer);
        const order = document.createElement('span');
        order.className = 'refshow';
        const up = document.createElement('button');
        up.textContent = 'Move up';
        up.title = 'Move this shape one step toward the viewer';
        up.addEventListener('click', () =>
          docSet([{ op: 'shape_order', ref: ref, dir: 1 }]));
        const down = document.createElement('button');
        down.textContent = 'Move down';
        down.title = 'Move this shape one step away from the viewer';
        down.addEventListener('click', () =>
          docSet([{ op: 'shape_order', ref: ref, dir: -1 }]));
        order.appendChild(up);
        order.appendChild(down);
        row('Order', order);
      }
      return;
    }
    const componentColor = document.createElement('input');
    componentColor.type = 'color';
    componentColor.value = c.stroke || '#10141a';
    componentColor.title = 'Component colour';
    componentColor.addEventListener('change', () =>
      docSet([{ op: 'note', ref: ref, field: 'stroke',
                value: componentColor.value }]));
    row('Color', componentColor);
    // The value: the gain of an amplifier, the DC level of a source, the
    // resistance of a resistor -- the desktop names it the same way, and
    // edits it as a number plus an SI suffix.
    const siField = (text, commit, unit) => {
      const wrap = document.createElement('span');
      wrap.className = 'si';
      const [num, suf] = splitSi(text || '');
      const val = document.createElement('input');
      val.className = 'mantissa';
      val.value = num;
      const sel = document.createElement('select');
      sel.className = 'suffix';
      for (const s of SI_SUFFIXES) {
        const o = document.createElement('option');
        o.value = s.s;
        o.textContent = s.label;
        sel.appendChild(o);
      }
      sel.value = suf;
      const fire = () => commit(val.value.trim() + sel.value);
      val.addEventListener('change', fire);
      sel.addEventListener('change', fire);
      wrap.appendChild(val);
      wrap.appendChild(sel);
      // The physical unit, as on the desktop's value editor.
      if (unit) {
        const u = document.createElement('span');
        u.className = 'unit';
        u.textContent = unit;
        wrap.appendChild(u);
      }
      return wrap;
    };
    if (c.kind === 'ATEXT' || c.kind === 'APIN') {
      // Cosmetic text: the content is a plain string (not a numeric value),
      // and a free text note also carries its own type styling.
      const text = document.createElement('input');
      text.type = 'text';
      text.value = c.value || '';
      text.placeholder = c.kind === 'ATEXT' ? 'Text or $formula$' : 'Port name';
      text.title = c.kind === 'ATEXT'
        ? 'Wrap math in $...$ or \\(...\\) to render it as LaTeX'
        : 'Port name';
      text.addEventListener('change', () =>
        docSet([{ op: 'value', ref: ref, field: 'value', text: text.value }]));
      row(c.kind === 'ATEXT' ? 'Text' : 'Port', text);
      if (c.kind === 'ATEXT') {
        const size = document.createElement('input');
        size.type = 'number';
        size.min = '6';
        size.max = '72';
        size.step = '1';
        size.value = String(c.font_size || 14);
        size.addEventListener('change', () => {
          let n = parseInt(size.value, 10);
          if (!isFinite(n)) n = 14;
          n = Math.max(6, Math.min(72, n));
          size.value = String(n);
          docSet([{ op: 'note', ref: ref, field: 'font_size', value: n }]);
        });
        row('Size', size);
        const styleToggle = (label, field, checked) => {
          const cb = document.createElement('input');
          cb.type = 'checkbox';
          cb.checked = !!checked;
          cb.addEventListener('change', () =>
            docSet([{ op: 'note', ref: ref, field: field, value: cb.checked }]));
          row(label, cb);
        };
        styleToggle('Bold', 'bold', c.bold);
        styleToggle('Italic', 'italic', c.italic);
        styleToggle('Underline', 'underline', c.underline);
        const mathHint = document.createElement('div');
        mathHint.className = 'status';
        mathHint.textContent = 'Use $...$ or \\(...\\) for LaTeX math.';
        host.appendChild(mathHint);
      }
      return;
    }
    if (!c.note && c.kind !== 'GND' && c.kind !== 'VDD') {
      const prefix = c.prefix || '';
      let suffix = c.ref || '';
      if (prefix && suffix.startsWith(prefix)) suffix = suffix.slice(prefix.length);
      const wrap = document.createElement('span');
      wrap.className = 'refname';
      const pre = document.createElement('span');
      pre.className = 'refprefix';
      pre.textContent = prefix;
      const name = document.createElement('input');
      name.className = 'refsuffix';
      name.value = suffix;
      name.title = 'The ' + prefix + ' prefix is fixed';
      name.addEventListener('change', () => {
        const tail = name.value.trim();
        if (!tail) {
          setStatus('name cannot be empty', true);
          name.value = suffix;
          return;
        }
        const next = prefix + tail;
        if (next === c.ref) return;
        if ((ED.doc.components || []).some((o) => o.ref === next)) {
          setStatus('name already in use', true);
          name.value = suffix;
          return;
        }
        const old = c.ref;
        docSet([{ op: 'rename', ref: old, name: next }]);
        if (ED.doc.error) {
          setStatus(ED.doc.error, true);
          name.value = suffix;
          return;
        }
        ED.selection.clear();
        ED.selection.add(next);
        afterChange();
      });
      wrap.appendChild(pre);
      wrap.appendChild(name);

      // Name, its size and visibility on one flexible line; the row wraps
      // naturally when the dock is made very narrow.
      const refrow = document.createElement('div');
      refrow.className = 'prow refrow';
      const lab = document.createElement('span');
      lab.textContent = 'Name';
      refrow.appendChild(lab);
      refrow.appendChild(wrap);

      const refSize = document.createElement('input');
      refSize.type = 'number';
      refSize.className = 'refsize';
      refSize.min = '6';
      refSize.max = '72';
      refSize.step = '1';
      refSize.value = String(c.ref_font_size || 16);
      refSize.title = 'Component name size';
      refSize.addEventListener('change', () => {
        let n = parseInt(refSize.value, 10);
        if (!isFinite(n)) n = 16;
        n = Math.max(6, Math.min(72, n));
        refSize.value = String(n);
        docSet([{ op: 'ref_font', ref: c.ref, value: n }]);
      });
      refrow.appendChild(refSize);

      const showWrap = document.createElement('label');
      showWrap.className = 'refshow';
      const visible = document.createElement('input');
      visible.type = 'checkbox';
      visible.checked = c.show_ref !== false;
      visible.addEventListener('change', () => {
        docSet([{ op: 'show_ref', ref: c.ref, on: visible.checked }]);
      });
      showWrap.appendChild(visible);
      showWrap.appendChild(document.createTextNode('Show'));
      refrow.appendChild(showWrap);
      host.appendChild(refrow);
    }
    if (c.kind === 'IS' || c.kind === 'SBLK') {
      const coeffs = (c.poly && c.poly.length) ? c.poly.slice() : ['0', '1'];
      const note = document.createElement('div');
      note.className = 'status';
      note.textContent = c.kind === 'IS'
        ? 'H(s) = 1 / (c0 + c1*s + ...)'
        : 'H(s) = c0 + c1*s + ...';
      host.appendChild(note);
      const order = document.createElement('select');
      for (let i = 0; i <= 10; ++i) {
        const o = document.createElement('option');
        o.value = String(i);
        o.textContent = String(i);
        order.appendChild(o);
      }
      order.value = String(Math.max(0, coeffs.length - 1));
      order.addEventListener('change', () => {
        const n = Math.max(0, Math.min(10, parseInt(order.value, 10) || 0));
        const next = coeffs.slice(0, n + 1);
        while (next.length < n + 1) next.push(next.length === n ? '1' : '0');
        docSet([{ op: 'note', ref: ref, field: 'poly', value: next.join(';') }]);
      });
      row('Order', order);
      const inputs = [];
      const commit = () => docSet([{ op: 'note', ref: ref, field: 'poly',
                                     value: inputs.map((x) => x.value).join(';') }]);
      for (let i = 0; i < coeffs.length; ++i) {
        const input = document.createElement('input');
        input.type = 'text';
        input.value = coeffs[i] || '0';
        input.title = 'Coefficient of s^' + i;
        input.addEventListener('change', commit);
        inputs.push(input);
        row('s^' + i, input);
      }
    } else if (c.kind === 'K') {
      // A coupling marker names the two inductors it ties together; it has
      // no value of its own.
      const inductors = (ED.doc.components || []).filter((o) => o.kind === 'L');
      const links = c.links || [];
      const picker = (which) => {
        const s = document.createElement('select');
        s.innerHTML = '<option value="">(none)</option>' +
          inductors.map((o) => '<option value="' + o.ref + '">' + o.ref + '</option>').join('');
        s.value = links[which] || '';
        s.addEventListener('change', () => {
          const a = which === 0 ? s.value : (links[0] || '');
          const b = which === 1 ? s.value : (links[1] || '');
          docSet([{ op: 'links', ref: ref, a: a, b: b }]);
        });
        return s;
      };
      row('Couples L:', picker(0));
      row('with L:', picker(1));
    } else if (c.kind === 'BSUM') {
      const sub = document.createElement('label');
      sub.className = 'refshow';
      const cb = document.createElement('input');
      cb.type = 'checkbox';
      cb.checked = !!c.sum_subtract_b;
      cb.addEventListener('change', () =>
        docSet([{ op: 'note', ref: ref, field: 'subtract',
                  value: cb.checked ? 'true' : 'false' }]));
      sub.appendChild(cb);
      sub.appendChild(document.createTextNode(' Subtract B'));
      host.appendChild(sub);
    } else if (c.kind === 'VDD') {
      // The supply rail has no per-symbol value; its level is a DC analysis
      // setting. Show the same note as the desktop, even for a copy.
      const note = document.createElement('div');
      note.className = 'status';
      note.textContent = 'Supply rail. Its voltage is set in the DC ' +
        'operating-point card.';
      host.appendChild(note);
    } else if (isCopy) {
      // No value or parameter rows: they belong to the unit being copied.
    } else if (isSource(c.kind)) {
      const unit = c.kind === 'V' ? 'V' : 'A';
      row('DC', siField(c.dc || '', (t) =>
        docSet([{ op: 'value', ref: ref, field: 'dc', text: t }]), unit));
      row('AC', siField(c.ac || '', (t) =>
        docSet([{ op: 'value', ref: ref, field: 'ac', text: t }]), unit));
      const parsed = parseSourceWave(c.value);
      const waveType = document.createElement('select');
      waveType.innerHTML =
        '<option value="DC">Constant / DC</option>' +
        '<option value="STEP">Step</option>' +
        '<option value="PULSE">Pulse</option>' +
        '<option value="SIN">Sine</option>' +
        '<option value="PWL">Piecewise linear</option>' +
        (parsed.type === 'CUSTOM'
          ? '<option value="CUSTOM">Imported waveform</option>' : '');
      waveType.value = parsed.type;
      const setWave = (type, args) =>
        docSet([{ op: 'value', ref: ref, field: 'value',
                  text: waveString(type, args) }]);
      waveType.addEventListener('change', () => {
        const t = waveType.value;
        if (t === 'DC') setWave('DC', []);
        else setWave(t, (WAVE_DEFAULTS[t] || []).slice());
      });
      row('Waveform', waveType);

      if (parsed.type === 'CUSTOM') {
        const note = document.createElement('div');
        note.className = 'status';
        note.textContent = 'This imported waveform is kept as-is.';
        host.appendChild(note);
      } else if (parsed.type === 'STEP' || parsed.type === 'PULSE' ||
                 parsed.type === 'SIN') {
        const labels = WAVE_LABELS[parsed.type];
        const args = (WAVE_DEFAULTS[parsed.type] || []).slice();
        for (let i = 0; i < labels.length; ++i)
          if (parsed.args[i] !== undefined) args[i] = parsed.args[i];
        for (let i = 0; i < labels.length; ++i) {
          const input = document.createElement('input');
          input.type = 'text';
          input.value = args[i] || '';
          input.title = labels[i];
          input.addEventListener('change', () => {
            args[i] = input.value.trim();
            setWave(parsed.type, args);
          });
          row(labels[i], input);
        }
      } else if (parsed.type === 'PWL') {
        const args = parsed.args.slice();
        const pairs = [];
        for (let i = 0; i + 1 < args.length; i += 2)
          pairs.push([args[i], args[i + 1]]);
        if (!pairs.length) pairs.push(['0', '0'], ['1u', '1']);
        const sendPairs = () => {
          const flat = [];
          for (const p of pairs) flat.push(p[0], p[1]);
          setWave('PWL', flat);
        };
        for (let pi = 0; pi < pairs.length; ++pi) {
          const wrap = document.createElement('span');
          wrap.className = 'refshow';
          const ti = document.createElement('input');
          ti.type = 'text';
          ti.value = pairs[pi][0];
          ti.title = 'time';
          const vi = document.createElement('input');
          vi.type = 'text';
          vi.value = pairs[pi][1];
          vi.title = 'value';
          const rm = document.createElement('button');
          rm.type = 'button';
          rm.textContent = '×';
          rm.title = 'Remove this point';
          ti.addEventListener('change', () => {
            pairs[pi][0] = ti.value.trim();
            sendPairs();
          });
          vi.addEventListener('change', () => {
            pairs[pi][1] = vi.value.trim();
            sendPairs();
          });
          rm.addEventListener('click', () => {
            if (pairs.length > 1) pairs.splice(pi, 1);
            sendPairs();
          });
          wrap.appendChild(ti);
          wrap.appendChild(vi);
          wrap.appendChild(rm);
          row('PWL point', wrap);
        }
        const add = document.createElement('button');
        add.type = 'button';
        add.textContent = 'Add point';
        add.addEventListener('click', () => {
          const last = pairs[pairs.length - 1] || ['0', '0'];
          pairs.push([last[0], '0']);
          sendPairs();
        });
        row('PWL', add);
      }
    } else if (c.has_value) {
      // Only the kinds whose single value is meaningful get this row: a
      // nullor, transistor, diode, transformer or coupling marker does not.
      const valueWrap = document.createElement('label');
      valueWrap.className = 'refshow';
      valueWrap.appendChild(siField(c.value || '', (t) =>
        docSet([{ op: 'value', ref: ref, field: 'value', text: t }]),
        c.value_unit));
      const showValue = document.createElement('input');
      showValue.type = 'checkbox';
      showValue.checked = !!c.show_value;
      showValue.title = 'Show this value even when Values is off';
      showValue.addEventListener('change', () =>
        docSet([{ op: 'show_value', ref: ref, on: showValue.checked }]));
      valueWrap.appendChild(showValue);
      valueWrap.appendChild(document.createTextNode(' Show'));
      row(c.value_label || 'Value', valueWrap);
    }

    // copies: only real electrical components can be copied/ratioed.
    const noCopies = ['NULLOR', 'E', 'G', 'CCCS', 'CCVS',
                      'IS', 'SBLK', 'BSUM', 'BMUL'].includes(c.kind);
    if (!c.note && !noCopies) {
      const units = (ED.doc.components || []).filter((o) => o.ref !== ref && o.kind === c.kind);
      const sel = document.createElement('select');
      sel.innerHTML = '<option value="">(none)</option>' +
        units.map((o) => '<option value="' + o.ref + '">copy of ' + o.ref + '</option>').join('');
      sel.value = c.mirror || '';
      sel.addEventListener('change', () => docSet([{ op: 'mirror', ref: ref, unit: sel.value, mult: c.mult, den: c.den }]));
      row('copies', sel);

      if (c.mirror) {
        const m = document.createElement('input');
        m.value = c.den > 1 ? c.mult + '/' + c.den : String(c.mult);
        m.title = 'n or n/d';
        m.addEventListener('change', () => {
          const m2 = m.value.trim().split('/');
          docSet([{ op: 'mirror', ref: ref, unit: c.mirror,
                    mult: parseInt(m2[0], 10) || 1,
                    den: parseInt(m2[1] || '1', 10) || 1 }]);
        });
        row('×', m);
      }
    }

    // The model parameters: gm, ro, Cgs, and the passives' parasitics. They
    // are off by default (a component is ideal unless you ask otherwise), so
    // each one has its own switch, exactly as in the desktop app -- and the
    // value is a number plus an SI suffix, as it is there.
    const params = c.params || [];
    if (params.length && !isCopy) {
      const h = document.createElement('div');
      h.className = 'ttl';
      h.textContent = 'model';
      host.appendChild(h);
      for (const p of params) {
        const d = document.createElement('div');
        d.className = 'prow param';
        const name = document.createElement('span');
        name.textContent = p.name;
        name.title = p.desc || p.name;
        d.appendChild(name);
        if (p.parasitic) {
          const sw = document.createElement('input');
          sw.type = 'checkbox';
          sw.checked = !!p.on;
          sw.title = 'switch ' + p.name + ' on or off';
          sw.addEventListener('change', () =>
            docSet([{ op: 'param_on', ref: ref, name: p.name, on: sw.checked ? 'true' : 'false' }]));
          d.appendChild(sw);
        }
        const [num, suf] = splitSi(p.text || '');
        // The coupling coefficient is a plain number between -1 and +1: no
        // unit, no suffix, and a value outside the range snaps to the nearer
        // end.
        const coupling = (c.kind === 'K' && p.name === 'K');
        const val = document.createElement('input');
        val.className = coupling ? 'coupling' : 'mantissa';
        if (coupling) {
          val.type = 'number';
          val.min = '-1';
          val.max = '1';
          val.step = '0.01';
          val.title = 'The coupling coefficient, between -1 and +1';
        }
        val.value = coupling ? (num || '0.9') : num;
        val.disabled = p.parasitic && !p.on;
        d.appendChild(val);
        if (!coupling) {
          const sel = document.createElement('select');
          sel.className = 'suffix';
          for (const s of SI_SUFFIXES) {
            const o = document.createElement('option');
            o.value = s.s;
            o.textContent = s.label;
            sel.appendChild(o);
          }
          sel.value = suf;
          sel.disabled = p.parasitic && !p.on;
          d.appendChild(sel);
          if (p.unit) {
            const u = document.createElement('span');
            u.className = 'unit';
            u.textContent = p.unit;
            d.appendChild(u);
          }
          const commit = () => docSet([{ op: 'param', ref: ref, name: p.name,
                                         text: val.value.trim() + sel.value }]);
          val.addEventListener('change', commit);
          sel.addEventListener('change', commit);
        } else {
          val.addEventListener('change', () => {
            let v = parseFloat(val.value);
            if (!isFinite(v)) v = 0;
            if (v > 1) v = 1;
            if (v < -1) v = -1;
            val.value = String(v);
            docSet([{ op: 'param', ref: ref, name: p.name, text: String(v) }]);
          });
        }
        const show = document.createElement('input');
        show.type = 'checkbox';
        show.checked = !!p.show;
        show.disabled = p.parasitic && !p.on;
        show.title = 'Show ' + p.name + ' on the drawing even when Values is off';
        show.addEventListener('change', () =>
          docSet([{ op: 'param_show', ref: ref, name: p.name,
                    on: show.checked }]));
        const showWrap = document.createElement('label');
        showWrap.className = 'refshow';
        showWrap.appendChild(show);
        showWrap.appendChild(document.createTextNode(' Show'));
        d.appendChild(showWrap);
        host.appendChild(d);
      }
    }
  } else if (ED.selWire >= 0) {
    const w = (ED.doc.wires || [])[ED.selWire];
    const d = document.createElement('div');
    d.className = 'status';
    d.textContent = 'wire ' + w.i + ' — net "' + (w.net || '(unnamed)') +
                    '" (press N to name it)';
    host.appendChild(d);
  } else {
    const d = document.createElement('div');
    d.className = 'status';
    d.textContent = 'nothing selected';
    host.appendChild(d);
  }
}

/* --------------------------------------------------------------- wiring --- */
function bindViewOptions() {
  const grid = document.getElementById('view-grid');
  const values = document.getElementById('view-values');
  try {
    const g = localStorage.getItem('envlpShowGrid');
    const v = localStorage.getItem('envlpShowValues');
    if (g !== null) ED.showGrid = g === '1';
    if (v !== null) ED.showValues = v === '1';
  } catch (e) { /* private mode: keep the defaults */ }
  if (grid) {
    grid.checked = ED.showGrid;
    grid.addEventListener('change', () => {
      ED.showGrid = grid.checked;
      try { localStorage.setItem('envlpShowGrid', ED.showGrid ? '1' : '0'); } catch (e) {}
      draw();
    });
  }
  if (values) {
    values.checked = ED.showValues;
    values.addEventListener('change', () => {
      ED.showValues = values.checked;
      try { localStorage.setItem('envlpShowValues', ED.showValues ? '1' : '0'); } catch (e) {}
      draw();
    });
  }
}

function bindPaletteTabs() {
  document.querySelectorAll('.palette-tabs button').forEach((b) => {
    b.addEventListener('click', () => showPaletteGroup(b.dataset.group));
  });
  showPaletteGroup(ED.paletteGroup);
}

function startEditor() {
  buildArt();
  buildPalette();
  bindPaletteTabs();
  bindViewOptions();
  syncTools();
  bindCanvas();
  bindKeys();
  resize();
}

window.addEventListener('load', () => {
  // app.js boots the module and calls startEditor() when it is ready.
});
