// The main screen: the map, the exemplar cards either side of it, the sidebar, and the keys, as in
// the window app. The world is the daemon's, shared by every viewer; what this viewer has selected,
// its export list and its exemplar cards stay in this browser.

import { startLanguages, tr } from './i18n.js';
import { api, binary, element, dialog, copyText, download, remembered, remember, pad3, pad5, plural, upper } from './common.js';
import { drawBitzkey, drawReticle, zoneColour, seaColour, mapDotRadii, dotRadius, bitzkeyCanvas, portraitCanvas, iconCanvas, css, pyRound,
         GRASS, SEA_GRASS, NIGHT, GRID, TEXTURE_FROM, GROUND_VARIANTS, GROUNDS, groundTile, grassTuft, drawPile, drawMaterials, drawGear, drawCrown, drawMarks, MAP_MARKS_RADIUS, EXPORTING, RING_WIDTH, SPECIES, settings, heat, ringPlaces, drawRock, drawBush, lightWay, sunAt, sunLight, daylight, twilight, shadowLength } from './draw.js';
import { details, look } from './inspector.js';
import { openGraph } from './graph.js';
import { openSetup, openCatalog, openRules } from './setup.js';
import { saveWorld } from './worlds.js';
import { openWorkers, showWorkerPanel } from './workers.js';
import { quakeHeard } from './sound.js';  // a button pressed clicks; disasters rumble and crash

await startLanguages();  // before anything is drawn, so it appears in the chosen language

const MAP_ZOOM_STEP = 1.25;
const MAP_ZOOM_MAX = 12;
// The level of detail: zoomed out all the way, only the largest Bitzkeys (size 7) are drawn, and each step in shows
// the next size down, until from ALL_SIZES_AT of the way in (on the wheel's scale) every size shows. The one chosen,
// those picked and those to export are drawn whatever their size.
const ALL_SIZES_AT = 0.85;
const TRAIT_MAX = 7;
const TOO_FAR = 'Zoomed out too far to see anybody';
// The smallest size drawn at `zoom`, between `least` (all the way out) and `most` (all the way in).
function smallestShown(zoom, least, most) {
  const inward = Math.log(zoom / least) / Math.log(most / least);  // 0 all the way out, 1 all the way in
  return Math.max(0, Math.min(TRAIT_MAX, Math.ceil(TRAIT_MAX * (1 - inward / ALL_SIZES_AT) - 1e-9)));
}
// Whether a Bitzkey is drawn whatever its size: the one chosen, one picked, or one to export.
function marked(agent) {
  return agent.identifier === app.selectedId || app.selection.has(agent.identifier) ||
    app.exportList.some(entry => entry.identifier === agent.identifier);
}
// Whether a Bitzkey is drawn, `least` the smallest size the zoom shows: only while its species and terrain are both
// shown, and every size while LOD MANAGER is off.
function shownAt(agent, least) {
  if (marked(agent)) return true;
  if (filteredOut(agent)) return false;
  return !lod || agent.size >= least;
}
// Hidden by the filters: its species or its terrain off.
const filteredOut = agent => !speciesShown[agent.species] || !terrainShown[agent.terrain];
// Whether one not drawn counts as too small to see from this far out, rather than filtered out.
const tooSmall = agent => !filteredOut(agent);
// Every Bitzkey in view too small to draw from this far out: say so, in the middle of the view.
function sayTooFar(ctx, view) {
  const text = tr(TOO_FAR);
  ctx.save();
  ctx.font = '15px "Segoe UI", sans-serif';
  const width = ctx.measureText(text).width + 28;
  ctx.fillStyle = 'rgba(19,26,27,0.86)';
  ctx.fillRect(view.w / 2 - width / 2, view.h / 2 - 17, width, 34);
  ctx.fillStyle = 'rgb(238,183,110)';
  ctx.textAlign = 'center';
  ctx.textBaseline = 'middle';
  ctx.fillText(text, view.w / 2, view.h / 2);
  ctx.restore();
}
const MAP_DRAG_THRESHOLD = 5;
const TRAIL_OPACITY = 0.5;
const POLL_MS = 120;
const SLOW_POLL_MS = 1000;
const FRAME_MS = 250;  // the map and the graph refresh at most four times a second, however fast the world runs
const MESSAGE_MS = 5000;
const SPEED_COUNT = 5;

const $ = id => document.getElementById(id);

export const app = {
  state: null,          // the latest /api/state
  frame: null,          // the latest map frame, parsed
  selection: new Set(), // picked on the map or the graph: one viewer's own
  selectedId: null,     // the one the inspector shows, when one is picked
  showInsights: false,
  exportList: [],       // {identifier, dna, saved}
  overlay: null,        // the graph or a setup screen, while open
  say,
  refresh: () => poll(true),
  select,
  selectAll,
  catalogIdentifiers,
  exportIdentifiers,
  renew,
  browseCatalog,
};

let shownVersion = -1;
let heardVersion = -1;  // the latest version the daemon has told of
let shownWorld = -1;
let mapZoom = 1;
let mapCentre = null;     // [x, y] in cells, or null for the middle
// The globe (see drawGlobe):
const GLOBE_SHARE = 0.46;     // its radius, this share of the view's smaller side at no zoom
const GLOBE_ZOOM_MAX = 8;
// Sunlight (see sunAt): by night the land keeps NIGHT_LIGHT of its light on the globe, and on the map is veiled
// NIGHT_DARK (of 255) in NIGHT_TINT, its blue; dawn and dusk warm it up to TWILIGHT_GLOW. Shadows fall SHADOW_ALPHA dark;
// a ridge stands RIDGE_TALL of a square high and a thicket THICKET_TALL. A fire lights the ground round it by night,
// FIRE_GLOW squares out, FIRE_GLOW_STRENGTH at most.
const NIGHT_LIGHT = 0.3, NIGHT_DARK = 150, TWILIGHT_GLOW = 46, SHADOW_ALPHA = 105, RIDGE_TALL = 0.6, THICKET_TALL = 0.3;
const NIGHT_TINT = [10, 16, 46], FIRE_GLOW = 2.5, FIRE_GLOW_STRENGTH = 0.5;
const SUN_REDRAW_MS = 150;  // while the sun glides between slow turns, the map is drawn again this often
const PROP_DETAIL = 12;       // the globe's squares this many pixels across or more, what lies on them stands there
const GLOBE_TEXTURE = 1600;   // the map drawn onto it from a picture about this many pixels across
let globe = false;
let blind = false;            // neither map nor globe drawn, to spare the time
let landsShown = true;        // each group's land shaded in its colour, contested land striped
let lod = true;               // the level of detail hides the smaller Bitzkeys zoomed out; off, every size shows from any altitude
const speciesShown = [true, true, true, true];  // each species drawn, or filtered out: plants, grazers, omnivores, predators
const terrainShown = [true, true, true, true];  // each terrain drawn, or filtered out: terrestrial, aquatic, avian, amphibious
let globeYaw = 0, globeTilt = 0.35, globeZoom = 1;
let turnFrom = null;          // a drag on the globe: where it began, and its turn then
let globeLook = null;         // where each pixel of the disc lies on the map, kept while its size and tilt stay
let globeHits = [];           // each living Bitzkey drawn on the globe: x, y, reach, identifier
let mapHits = [];             // and on the map, in its ring
let globeShade = null;        // the land's slope at each pixel of the globe's ground (see drawGlobe)
let sunClock = null;          // when the turn shown arrived, and how long turns have been taking, for the sun to glide
const shadowCanvas = document.createElement('canvas');

// The sun now: the turn shown, and as far toward the next as the time since it came and the turns' pace say.
function sunNow(frame) {
  let turn = frame.turn;
  if (sunClock && sunClock.turn === frame.turn && sunClock.interval > 0) turn += Math.min(1, (performance.now() - sunClock.at) / sunClock.interval);
  return sunAt(turn, frame.width, app.state?.day_length || 24, app.state?.year_length || 0);
}

// A shadow's outline: from a foot at (x0, y0) to (x1, y1), `half` wide each side, rounded at both ends.
function capsule(x0, y0, x1, y1, half) {
  const base = (x1 !== x0 || y1 !== y0) ? Math.atan2(y1 - y0, x1 - x0) : 0, corners = [];
  for (const [x, y, from] of [[x1, y1, base - Math.PI / 2], [x0, y0, base + Math.PI / 2]]) {
    for (let step = 0; step <= 6; ++step) corners.push([x + half * Math.cos(from + Math.PI * step / 6), y + half * Math.sin(from + Math.PI * step / 6)]);
  }
  return corners;
}

// A square block's shadow: the square, `half` each way from its middle, swept along (wayX, wayY).
function sweptSquare(midX, midY, half, wayX, wayY) {
  const points = [];
  for (const shift of [0, 1]) for (const [sx, sy] of [[-1, -1], [1, -1], [1, 1], [-1, 1]]) points.push([midX + sx * half + wayX * shift, midY + sy * half + wayY * shift]);
  points.sort((a, b) => a[0] - b[0] || a[1] - b[1]);
  const turn = (o, a, b) => (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0]);
  const hull = [];
  for (let pass = 0; pass < 2; ++pass) {  // the lower and upper halves of its outline
    const start = hull.length;
    for (const point of points) {
      while (hull.length >= start + 2 && turn(hull[hull.length - 2], hull[hull.length - 1], point) <= 0) hull.pop();
      hull.push(point);
    }
    hull.pop();
    points.reverse();
  }
  return hull;
}

// The canvas every shadow this frame is drawn on, cleared, as large as the view.
function shadowMask(view) {
  const w = Math.ceil(view.w * view.scale), h = Math.ceil(view.h * view.scale);
  if (shadowCanvas.width !== w || shadowCanvas.height !== h) { shadowCanvas.width = w; shadowCanvas.height = h; }
  const ctx = shadowCanvas.getContext('2d');
  ctx.setTransform(1, 0, 0, 1, 0, 0);
  ctx.clearRect(0, 0, w, h);
  ctx.setTransform(view.scale, 0, 0, view.scale, 0, 0);
  return { canvas: shadowCanvas, ctx };
}

// Firelight laid over the ground round a fire, by night.
function glowAt(ctx, x, y, radius, strength) {
  if (strength <= 0.01) return;
  const glow = ctx.createRadialGradient(x, y, 0, x, y, radius);
  glow.addColorStop(0, `rgba(255,150,60,${strength})`);
  glow.addColorStop(0.5, `rgba(255,150,60,${strength / 4})`);
  glow.addColorStop(1, 'rgba(255,150,60,0)');
  ctx.fillStyle = glow;
  ctx.fillRect(x - radius, y - radius, 2 * radius, 2 * radius);
}

// While turns come slowly enough to see the sun move between them, it glides: the map is drawn again as it does.
setInterval(() => {
  if (!app.frame || document.hidden || blind || !sunClock || sunClock.interval < 2 * SUN_REDRAW_MS) return;
  if (performance.now() - sunClock.at < sunClock.interval + SUN_REDRAW_MS) drawMap();
}, SUN_REDRAW_MS);
let marquee = null;       // {x, y, adding, nowX, nowY}
let panFrom = null;
let messageTimer = null;
let exemplarChoices = remembered('exemplars', null);
let frameLoading = false;
let lastSlow = 0;
let lastFrame = 0;
let agentCache = null;    // the selected Bitzkey's details, with the version they are of

// ---------------------------------------------------------------------------------------------
// Messages

function say(text) {
  const message = $('message');
  message.textContent = text;
  message.classList.add('note');
  clearTimeout(messageTimer);
  messageTimer = setTimeout(() => {
    message.classList.remove('note');
    message.textContent = HINT;
  }, MESSAGE_MS);
}

const HINT = 'SPACE  pause   -/+  speed   RIGHT  step   WHEEL / Z  zoom   I  insights   B  report   ' +
             'G  graph   E  export   R  restart   TAB  next   F8  colour-blind   F9  text size   ESC  new world';

// ---------------------------------------------------------------------------------------------
// Fetching the world

async function control(action, extra = {}) {
  try {
    const result = await api('/api/control', { action, ...extra });
    if (result.note) say(result.note);
    applyState(result);
    return result;
  } catch (error) {
    say(error.message);
  }
}

let wasEnded = null;

function applyState(state) {
  app.state = state;
  if (wasEnded === false && state.ended && state.world === shownWorld) {  // the run has just ended: show its graph
    say(state.end_note);
    setTimeout(graph, 0);
  }
  wasEnded = state.ended;
  if (state.world !== shownWorld) {  // a new world: what this viewer knew of the last is let go
    if (shownWorld !== -1) {
      app.selection.clear();
      app.selectedId = null;
      mapZoom = 1;
      mapCentre = null;
    }
    shownWorld = state.world;
    app.exportList = remembered(`export.${state.world}`, []);
    updateExportButton();
  }
  drawHeader();
}

let workerMode = false;  // a worker shows only its own panel, and fetches nothing of a world

async function poll(force = false) {
  try {
    // The next state as soon as the world has one (the daemon waits a while for it), or this one when asked to
    // (only once what it shows is all it has heard of: a frame held back is fetched without waiting)
    const waiting = !force && shownVersion >= 0 && shownVersion === heardVersion;
    const state = await api(waiting ? `/api/state?after=${shownVersion}` : '/api/state');
    heardVersion = state.version;
    $('lost').hidden = true;
    if (state.about && window.bitzkeyAbout !== state.about) {  // the version running and the cores it thinks on
      window.bitzkeyAbout = state.about;
      $('about').textContent = `/  ${state.about}`;
    }
    if (state.mode === 'worker') {
      workerMode = true;
      app.overlay = { update() {} };  // the keys steer nothing
      showWorkerPanel();
      return;
    }
    applyState(state);
    const now = performance.now();
    if (force || (state.version !== shownVersion && now - lastFrame >= FRAME_MS)) {
      shownVersion = state.version;
      lastFrame = now;
      if (!blind) await loadFrame();  // blind, no map is asked for, nor made
      app.overlay?.update?.(state);
    }
    if (force || now - lastSlow > SLOW_POLL_MS) {
      lastSlow = now;
      await Promise.all([loadExemplars(), drawSidebar()]);
    }
  } catch (error) {
    $('lost').hidden = false;
  }
}

async function loop() {
  await poll();
  if (!workerMode) setTimeout(loop, POLL_MS);
}

let disastersSeen = null;  // the disasters begun as of the last frame; null before the first

async function loadFrame() {
  if (frameLoading) return;
  frameLoading = true;
  try {
    const was = app.frame?.turn;
    app.frame = parseFrame(await binary('/api/frame'));
    const quakes = app.frame.disasters;  // a disaster begun since the last frame: a tremor rumbles, the land crashes as it opens or closes
    if (quakes) {
      if (disastersSeen !== null && quakes.count > disastersSeen) {
        if (quakes.kind === 2) quakeHeard('rumble');
        if (quakes.kind === 1 || (quakes.kind === 2 && quakes.closed)) quakeHeard('rocks');
      }
      disastersSeen = quakes.count;
    }
    const now = performance.now();
    if (app.frame.turn !== was) {  // the sun's pace: the time turns have been taking, kept while they come steadily
      const pace = sunClock && was !== undefined && app.frame.turn > was ? (now - sunClock.at) / (app.frame.turn - was) : 0;
      sunClock = { turn: app.frame.turn, at: now, interval: pace > 0 && pace < 10000 ? (sunClock.interval ? 0.6 * sunClock.interval + 0.4 * pace : pace) : 0 };
    }
    forgetTheDead();
    drawMap();
    showSquare();  // the list follows the square as Bitzkeys come and go
  } finally {
    frameLoading = false;
  }
}

// A genome word's colour: its four bytes as cyan, magenta, yellow and black ink, as the daemon reads them.
const wordColours = new Map();
function colourOfWord(word) {
  let colour = wordColours.get(word);
  if (!colour) {
    const black = word & 255;
    const channel = ink => pyRound((255 - ink) * (255 - black) / 255);
    colour = [channel(word >>> 24), channel((word >>> 16) & 255), channel((word >>> 8) & 255)];
    if (wordColours.size > 50000) wordColours.clear();
    wordColours.set(word, colour);
  }
  return colour;
}

function parseFrame(view) {
  const width = view.getUint32(4, true), height = view.getUint32(8, true);
  const turn = view.getUint32(12, true), count = view.getUint32(16, true), trailCount = view.getUint32(20, true);
  let offset = 24;
  const temperatures = new Float32Array(height);
  for (let y = 0; y < height; ++y, offset += 4) temperatures[y] = view.getFloat32(offset, true);
  const grass = new Uint8Array(view.buffer, offset, width * height);  // a byte a square: 1 for grass, and 2 for the sea
  offset += width * height;
  const agents = new Array(count);
  const living = new Map();
  for (let index = 0; index < count; ++index, offset += 24) {
    const social = view.getUint32(offset + 20, true);
    const agent = {
      identifier: view.getUint32(offset, true),
      x: view.getUint16(offset + 4, true),
      y: view.getUint16(offset + 6, true),
      species: view.getUint8(offset + 8),
      size: view.getUint8(offset + 9) & 15,
      rank: view.getUint8(offset + 9) >> 4 & 7,  // as a leader: 0 none, 1 a chief, up to 6 a king
      alive: (view.getUint8(offset + 10) & 1) === 1,
      wields: view.getUint8(offset + 10) >> 1 & 7,
      wears: view.getUint8(offset + 10) >> 4 & 7,
      leader: (view.getUint8(offset + 10) >> 7) === 1,
      opacity: view.getUint8(offset + 11) / 255,
      dot: colourOfWord(view.getUint32(offset + 12, true)),  // its colours, from its genome's words
      ring: colourOfWord(view.getUint32(offset + 16, true)),
      social: colourOfWord(social),
      terrain: (social >>> TERRAIN_SHIFT) & 3,
      trail: [],
    };
    agents[index] = agent;
    if (agent.alive) living.set(agent.identifier, agent);
  }
  for (let index = 0; index < trailCount; ++index, offset += 8) {
    agents[view.getUint32(offset, true)]?.trail.push([view.getUint16(offset + 4, true), view.getUint16(offset + 6, true)]);
  }
  const piles = new Array(view.getUint32(offset, true));
  offset += 4;
  for (let index = 0; index < piles.length; ++index, offset += 20) {
    piles[index] = { x: view.getUint16(offset, true), y: view.getUint16(offset + 2, true),
                     meat: view.getUint16(offset + 4, true), fruit: view.getUint16(offset + 6, true),
                     stone: view.getUint16(offset + 8, true), bone: view.getUint16(offset + 10, true), wood: view.getUint16(offset + 12, true),
                     gear: view.getUint16(offset + 14, true), fire: view.getUint16(offset + 16, true), cooked: view.getUint16(offset + 18, true) & 32767, arable: view.getUint16(offset + 18, true) >> 15 };
  }
  // The lands, from a daemon new enough to send them: each claimed square's claimants' colours, and whether contested
  // with the colour groups (members, species) and each Bitzkey's group
  const lands = { patch: 0, columns: 0, squares: [], groups: new Map() };
  if (offset + 8 <= view.byteLength) {
    lands.patch = view.getUint16(offset, true);
    lands.columns = view.getUint16(offset + 2, true);
    const count = view.getUint32(offset + 4, true);
    offset += 8;
    for (let index = 0; index < count; ++index, offset += 20) {
      lands.squares.push({ patch: view.getUint32(offset, true), realms: [view.getInt32(offset + 4, true), view.getInt32(offset + 8, true)],
                           first: [0, 1, 2].map((at) => view.getUint8(offset + 12 + at)),
                           second: [0, 1, 2].map((at) => view.getUint8(offset + 15 + at)), contested: view.getUint8(offset + 18) === 1 });
    }
    const groups = view.getUint32(offset, true);
    offset += 4;
    for (let index = 0; index < groups; ++index, offset += 12) {
      lands.groups.set(view.getInt32(offset, true), { members: view.getUint32(offset + 4, true), species: view.getUint8(offset + 8),
                                                      colour: [9, 10, 11].map(at => view.getUint8(offset + at)) });  // its flag's colour
    }
    for (const agent of agents) {
      agent.realm = view.getInt32(offset, true);
      offset += 4;
    }
    if (offset + 8 * agents.length <= view.byteLength) {  // from a daemon new enough: the hide each wears, and whom each follows
      for (const agent of agents) {
        agent.hide = view.getUint8(offset);
        agent.follows = view.getInt32(offset + 4, true);
        offset += 8;
      }
    }
  }
  let disasters = null;  // from a daemon new enough: how many disasters so far, and the latest's kind (1 crevasse, 2 tremor) and whether it closed land
  if (offset + 8 <= view.byteLength) disasters = { count: view.getUint32(offset, true), kind: view.getUint8(offset + 4), closed: view.getUint8(offset + 5) === 1 };
  return { width, height, turn, temperatures, grass, agents, living, piles, lands, disasters };
}

// Let go of any Bitzkey selected or picked that has died, so the sidebar returns to its neutral state.
function forgetTheDead() {
  const living = app.frame.living;
  for (const identifier of [...app.selection]) {
    if (!living.has(identifier)) app.selection.delete(identifier);
  }
  if (app.selectedId !== null && !living.has(app.selectedId)) app.selectedId = null;
}

// ---------------------------------------------------------------------------------------------
// The header and footer

function drawHeader() {
  const state = app.state;
  const status = state.playing ? 'RUNNING' : state.ended ? 'ENDED' : 'PAUSED';
  $('status').textContent = status;
  $('status').style.color = state.playing ? 'var(--green)' : 'var(--amber)';
  $('speed').textContent = `SPEED ${state.speeds[state.speed]}`;
  $('play').innerHTML = state.playing ? '&#10074;&#10074;' : '&#9654;';
  showRulesChanged(state.rules_changed ?? 0);
  const gpu = $('gpu');
  gpu.textContent = upper(state.gpu_status || '');
  gpu.className = `gpu ${state.on_gpu ? 'on' : 'off'}`;
  gpu.title = state.gpu_status || '';
  $('turn').textContent = `TURN  ${pad5(state.turn)}`;
  $('alive').textContent = `${state.alive} ALIVE    ${state.lost} LOST`;
  $('year').textContent = `MONTH ${state.month}, YEAR ${state.year}`;
  $('season').textContent = upper(state.season);
  $('season').classList.toggle('winter', state.winter);
  const population = $('population');
  if (population.childElementCount !== SPECIES.length) {
    population.replaceChildren(...SPECIES.map(name => element('div', { class: 'row' }, element('span', {}, upper(name)), element('span', {}, '0'))));
  }
  SPECIES.forEach((name, index) => { population.children[index].lastChild.textContent = state.species[index]; });
  $('history').textContent = `TURN  ${state.turn}`;
}

function updateExportButton() {
  const button = $('export-all');
  button.textContent = `EXPORT ALL SELECTED (${app.exportList.length})`;
  button.classList.toggle('any', app.exportList.length > 0);
  remember(`export.${shownWorld}`, app.exportList);
}

// ---------------------------------------------------------------------------------------------
// The map

const map = $('map');
const mapContext = map.getContext('2d');
const grassCanvas = document.createElement('canvas');  // the zones and grass, a pixel a cell, for small cells

function viewRect() {
  const scale = window.devicePixelRatio || 1;
  const width = map.clientWidth, height = map.clientHeight;
  if (map.width !== Math.round(width * scale) || map.height !== Math.round(height * scale)) {
    map.width = Math.round(width * scale);
    map.height = Math.round(height * scale);
  }
  return { x: 0, y: 0, w: width, h: height, scale };
}

function clampedCentre([cx, cy], view, scale) {
  const clamp = (middle, cells, pixels) => {
    const half = pixels / 2 / scale;
    return cells <= 2 * half ? cells / 2 : Math.min(cells - half, Math.max(half, middle));
  };
  return [clamp(cx, app.frame.width, view.w), clamp(cy, app.frame.height, view.h)];
}

function board() {
  const view = viewRect();
  const fit = Math.min(view.w / app.frame.width, view.h / app.frame.height);
  const scale = fit * mapZoom;
  const [cx, cy] = clampedCentre(mapCentre ?? [app.frame.width / 2, app.frame.height / 2], view, scale);
  return {
    view, fit, cell: scale,
    x: view.w / 2 - cx * scale,
    y: view.h / 2 - cy * scale,
    w: scale * app.frame.width,
    h: scale * app.frame.height,
  };
}

function drawMap() {
  if (!app.frame) return;
  const frame = app.frame;
  const geometry = board();
  const { view, cell } = geometry;
  const ctx = mapContext;
  ctx.setTransform(view.scale, 0, 0, view.scale, 0, 0);
  ctx.clearRect(0, 0, view.w, view.h);
  if (blind) {
    ctx.fillStyle = 'rgb(116,139,124)';
    ctx.font = '15px sans-serif';
    ctx.textAlign = 'center';
    ctx.fillText("BLIND: the map isn't drawn", view.w / 2, view.h / 2);
    ctx.textAlign = 'start';
    return;
  }
  if (globe) {
    drawGlobe(frame, ctx, view);
    return;
  }
  const sun = sunNow(frame);
  // Each row in its temperature's colour, and the grass: a pixel a cell when cells are small.
  if (cell < 4) {
    if (grassCanvas.width !== frame.width || grassCanvas.height !== frame.height) {
      grassCanvas.width = frame.width;
      grassCanvas.height = frame.height;
    }
    const gctx = grassCanvas.getContext('2d');
    const image = gctx.createImageData(frame.width, frame.height);
    const data = image.data;
    const mix = (ground, tuft) => ground.map((value, c) => Math.round(value + (tuft[c] - value) * Math.min(1, 0.4 * cell)));
    for (let y = 0; y < frame.height; ++y) {
      const zone = zoneColour(frame.temperatures[y]), sea = seaColour(frame.temperatures[y]);
      const colours = [zone, mix(zone, GRASS), sea, mix(sea, SEA_GRASS)];  // by the square's byte
      for (let x = 0; x < frame.width; ++x) {
        const at = (y * frame.width + x) * 4, colour = colours[frame.grass[y * frame.width + x] & 3];
        data[at] = colour[0]; data[at + 1] = colour[1]; data[at + 2] = colour[2]; data[at + 3] = 255;
      }
    }
    gctx.putImageData(image, 0, 0);
    ctx.imageSmoothingEnabled = false;
    ctx.drawImage(grassCanvas, geometry.x, geometry.y, geometry.w, geometry.h);
  } else {
    for (let y = 0; y < frame.height; ++y) {
      const top = pyRound(geometry.y + y * cell), bottom = pyRound(geometry.y + (y + 1) * cell);
      if (bottom < 0 || top > view.h) continue;
      ctx.fillStyle = css(zoneColour(frame.temperatures[y]));
      ctx.fillRect(geometry.x, top, geometry.w, bottom - top);
      ctx.fillStyle = css(seaColour(frame.temperatures[y]));
      for (let x = 0; x < frame.width;) {  // each stretch of sea along the row at once
        if (!(frame.grass[y * frame.width + x] & 2)) { ++x; continue; }
        let end = x;
        while (end < frame.width && frame.grass[y * frame.width + end] & 2) ++end;
        const left = pyRound(geometry.x + x * cell), right = pyRound(geometry.x + end * cell);
        ctx.fillRect(left, top, right - left, bottom - top);
        x = end;
      }
    }
    const radius = Math.max(1, pyRound(cell * 0.18));
    const [x0, x1] = [Math.max(0, Math.floor(-geometry.x / cell) - 1), Math.min(frame.width, Math.ceil((view.w - geometry.x) / cell) + 1)];
    const [y0, y1] = [Math.max(0, Math.floor(-geometry.y / cell) - 1), Math.min(frame.height, Math.ceil((view.h - geometry.y) / cell) + 1)];
    const size = Math.round(cell);
    const ridge = (x, y) => x >= 0 && y >= 0 && x < frame.width && y < frame.height && (frame.grass[y * frame.width + x] & 4) !== 0;
    const terrain = (x, y, square) => {  // thickets dark green; ridges grey-brown, their slopes lit by the sun
      const left = geometry.x + x * cell, top = geometry.y + y * cell;
      if (square & 48) {  // a crevasse, dark; a river, blue
        ctx.fillStyle = square & 32 ? 'rgba(52,110,190,0.92)' : 'rgba(24,20,16,0.96)';
        ctx.fillRect(left, top, cell, cell);
        return;
      }
      if (!(square & 12)) return;
      ctx.fillStyle = square & 4 ? 'rgba(112,104,98,0.8)' : 'rgba(34,82,40,0.7)';
      ctx.fillRect(left, top, cell, cell);
      if (!(square & 4)) return;
      const light = sunLight(sun, x + 0.5, y + 0.5, frame.width, frame.height), day = daylight(light.rise);
      if (day <= 0.02) return;
      const edge = Math.max(1, cell / 5);
      for (const [dx, dy] of [[0, -1], [-1, 0], [0, 1], [1, 0]]) {  // each open side: lit as it faces the sun, shaded as it faces away
        if (ridge(x + dx, y + dy)) continue;
        const facing = dx * light.east - dy * light.north;
        ctx.fillStyle = facing > 0 ? `rgba(238,230,212,${Math.min(1, facing) * 0.59 * day})` : `rgba(30,24,20,${Math.min(1, -facing) * 0.67 * day})`;
        if (dy) ctx.fillRect(left, dy < 0 ? top : top + cell - edge, cell, edge);
        else ctx.fillRect(dx < 0 ? left : left + cell - edge, top, edge, cell);
      }
    };
    if (cell < TEXTURE_FROM) for (let y = y0; y < y1; ++y) for (let x = x0; x < x1; ++x) terrain(x, y, frame.grass[y * frame.width + x]);
    if (cell >= TEXTURE_FROM) {  // the ground's texture by the temperature now (sand to ice), or waves at sea; grass as tufts
      for (let y = y0; y < y1; ++y) {
        const land = GROUNDS[Math.max(0, Math.min(3, Math.round(frame.temperatures[y])))];
        for (let x = x0; x < x1; ++x) {
          const square = frame.grass[y * frame.width + x];
          const variant = ((Math.imul(x, 73856093) ^ Math.imul(y, 19349663)) >>> 0) % GROUND_VARIANTS;
          ctx.drawImage(groundTile(square & 2 ? 'sea' : land, size, variant), geometry.x + x * cell, geometry.y + y * cell, cell, cell);
          terrain(x, y, square);
          if (square & 1) ctx.drawImage(grassTuft(size, (square & 2) !== 0), geometry.x + x * cell, geometry.y + y * cell, cell, cell);
        }
      }
    } else for (const [under, colour] of [[0, GRASS], [2, SEA_GRASS]]) {  // grass on the land, then in the sea
      ctx.fillStyle = css(colour);
      ctx.beginPath();
      for (let y = y0; y < y1; ++y) {
        for (let x = x0; x < x1; ++x) {
          const square = frame.grass[y * frame.width + x];
          if (!(square & 1) || (square & 2) !== under) continue;
          const px = geometry.x + (x + 0.5) * cell, py = geometry.y + (y + 0.5) * cell;
          ctx.moveTo(px + radius, py);
          ctx.arc(px, py, radius, 0, Math.PI * 2);
        }
      }
      ctx.fill();
    }
  }
  if (landsShown && frame.lands?.patch) {  // each group's land in its colour, faintly; contested land striped in both
    const { patch, columns } = frame.lands;
    for (const { patch: square, first, second, contested } of frame.lands.squares) {
      const left = geometry.x + (square % columns) * patch * cell, top = geometry.y + Math.floor(square / columns) * patch * cell;
      const wide = Math.min(patch, frame.width - (square % columns) * patch) * cell, high = Math.min(patch, frame.height - Math.floor(square / columns) * patch) * cell;
      ctx.fillStyle = `rgba(${first.join(',')},0.27)`;
      ctx.fillRect(left, top, wide, high);
      if (contested) {
        ctx.save();
        ctx.beginPath();
        ctx.rect(left, top, wide, high);
        ctx.clip();
        ctx.strokeStyle = `rgba(${second.join(',')},0.5)`;
        ctx.lineWidth = Math.max(2, cell);
        ctx.beginPath();
        for (let along = -high; along < wide; along += 4 * cell) {
          ctx.moveTo(left + along, top + high);
          ctx.lineTo(left + along + high, top);
        }
        ctx.stroke();
        ctx.restore();
      }
      ctx.strokeStyle = `rgba(${first.join(',')},0.8)`;
      ctx.lineWidth = Math.max(1, cell / 8);
      ctx.strokeRect(left, top, wide, high);
      if (contested) {  // WAR, in red, across it
        ctx.save();
        ctx.font = `bold ${Math.max(8, Math.min(72, Math.floor(wide / 16) * 4))}px sans-serif`;
        ctx.textAlign = 'center';
        ctx.textBaseline = 'middle';
        ctx.fillStyle = 'rgb(220,36,36)';
        ctx.fillText(tr('WAR'), left + wide / 2, top + high / 2, wide);
        ctx.restore();
      }
    }
  }
  for (const pile of frame.piles) drawThings(ctx, pile, geometry.x + (pile.x + 0.5) * cell, geometry.y + (pile.y + 0.5) * cell, cell);  // what lies on each square
  {  // each climate band named where it starts, at the left of what is seen, so the zones read without colour
    ctx.font = '11px "Segoe UI", sans-serif';
    ctx.textBaseline = 'top';
    let lastZone = -1;
    for (let y = 0; y < frame.height; ++y) {
      const zone = Math.max(0, Math.min(HOMES.length - 1, Math.round(frame.temperatures[y])));
      if (zone === lastZone) continue;
      lastZone = zone;
      const top = Math.max(geometry.y + y * cell, 0) + 2, left = Math.max(geometry.x, 0) + 4;
      ctx.fillStyle = 'rgb(0,0,0)';
      ctx.fillText(HOMES[zone], left + 1, top + 1);
      ctx.fillStyle = 'rgb(240,244,236)';
      ctx.fillText(HOMES[zone], left, top);
    }
  }
  const [smallest, largest] = mapDotRadii(cell);
  const least = smallestShown(mapZoom, 1, MAP_ZOOM_MAX);
  const shown = agent => shownAt(agent, least);
  const reach = (px, py) => px > -largest * 3 && py > -largest * 3 && px < view.w + largest * 3 && py < view.h + largest * 3;
  const centre = (x, y) => [geometry.x + (x + 0.5) * cell, geometry.y + (y + 0.5) * cell];
  const lightOn = light => lightWay(light.east, -light.north);  // the sun's way on the screen
  ctx.save();
  ctx.globalAlpha = TRAIL_OPACITY;  // the way each came this turn, faint, beneath them all
  for (const agent of frame.agents) {
    if (!agent.trail.length || !shown(agent)) continue;
    const radius = dotRadius(agent.size, largest, smallest);
    for (const [x, y] of agent.trail) {
      const [px, py] = centre(x, y);
      if (reach(px, py)) drawBitzkey(ctx, agent, px, py, radius, RING_WIDTH, agent.alive, 1, lightOn(sunLight(sun, x + 0.5, y + 0.5, frame.width, frame.height)));
    }
  }
  ctx.restore();
  let drawn = 0, hidden = 0;
  const squares = new Map();  // those to draw, by square
  for (const agent of frame.agents) {
    const [px, py] = centre(agent.x, agent.y);
    if (!reach(px, py)) continue;
    if (!shown(agent)) {  // too small to see from this far out, or a plant hidden
      if (tooSmall(agent)) hidden += 1;
      continue;
    }
    drawn += 1;
    const key = agent.y * frame.width + agent.x;
    if (!squares.has(key)) squares.set(key, []);
    squares.get(key).push(agent);
  }
  const placed = [];  // each square's in rings round its largest, so none hides another
  for (const [key, members] of squares) {
    members.sort((a, b) => b.size - a.size);
    const reaches = members.map(agent => dotRadius(agent.size, largest, smallest) + RING_WIDTH);
    const places = ringPlaces(reaches);
    const x = key % frame.width, y = Math.floor(key / frame.width), [px0, py0] = centre(x, y), light = sunLight(sun, x + 0.5, y + 0.5, frame.width, frame.height);
    members.forEach((agent, index) => placed.push([agent, Math.round(px0 + places[index][0]), Math.round(py0 + places[index][1]), reaches[index], light]));
  }
  const [x0, x1] = [Math.max(0, Math.floor(-geometry.x / cell) - 1), Math.min(frame.width, Math.ceil((view.w - geometry.x) / cell) + 1)];
  const [y0, y1] = [Math.max(0, Math.floor(-geometry.y / cell) - 1), Math.min(frame.height, Math.ceil((view.h - geometry.y) / cell) + 1)];
  {  // shadows, all drawn at once so where they cross the ground is no darker: away from the sun, as long as it is low
    const mask = shadowMask(view), shapes = [];
    const away = (light, tall) => {
      const length = shadowLength(light) * tall, flat = Math.hypot(light.east, light.north);
      return length > 0.5 && flat > 0 ? [-light.east / flat * length, light.north / flat * length] : null;
    };
    const block = (x, y, share, tall) => {
      const way = away(sunLight(sun, x + 0.5, y + 0.5, frame.width, frame.height), tall);
      if (way) shapes.push(sweptSquare(geometry.x + (x + 0.5) * cell, geometry.y + (y + 0.5) * cell, cell * share / 2, way[0], way[1]));
    };
    for (let y = y0; y < y1; ++y) {
      for (let x = x0; x < x1; ++x) {
        const square = frame.grass[y * frame.width + x];
        if (square & 4) block(x, y, 1, RIDGE_TALL * cell);
        else if (square & 8) block(x, y, 1, THICKET_TALL * cell);
      }
    }
    for (const pile of frame.piles) {
      if ((pile.fire >> 1 & 3) >= 2) block(pile.x, pile.y, 0.8, 0.7 * cell);
      else if (pile.fire >> 1 & 3) block(pile.x, pile.y, 0.7, 0.3 * cell);
      else if (pile.meat || pile.fruit) block(pile.x, pile.y, 0.5, 0.2 * cell);
    }
    for (const [agent, px, py, reach, light] of placed) {
      const way = away(light, reach * 2 * agent.opacity);
      if (way) shapes.push(capsule(px, py, px + way[0], py + way[1], reach * 0.85));
    }
    if (shapes.length) {
      mask.ctx.fillStyle = 'rgb(0,0,0)';
      for (const corners of shapes) {
        mask.ctx.beginPath();
        corners.forEach(([px, py], index) => mask.ctx[index ? 'lineTo' : 'moveTo'](px, py));
        mask.ctx.closePath();
        mask.ctx.fill();
      }
      ctx.save();
      ctx.globalAlpha = SHADOW_ALPHA / 255;
      ctx.drawImage(mask.canvas, 0, 0, view.w, view.h);
      ctx.restore();
    }
  }
  mapHits = [];
  for (const [agent, px, py, reach, light] of placed) {
    drawFigure(ctx, frame, agent, px, py, reach - RING_WIDTH, agent.opacity, lightOn(light));
    if (agent.alive) mapHits.push([px, py, reach, agent.identifier]);
  }
  {  // the light over it all: full by day, a dim blue by night, warm at dawn and dusk; finer where squares are large
    const split = Math.max(1, Math.min(6, Math.floor(cell / 8))), part = cell / split;
    for (let y = y0; y < y1; ++y) {
      for (let x = x0; x < x1; ++x) {
        for (let sy = 0; sy < split; ++sy) {
          for (let sx = 0; sx < split; ++sx) {
            const light = sunLight(sun, x + (sx + 0.5) / split, y + (sy + 0.5) / split, frame.width, frame.height);
            const day = daylight(light.rise), glow = twilight(light.rise);
            if (day >= 1 && glow <= 0) continue;
            const left = geometry.x + x * cell + sx * part, top = geometry.y + y * cell + sy * part;
            if (day < 1) {
              ctx.fillStyle = `rgba(${NIGHT_TINT.join(',')},${NIGHT_DARK * (1 - day) / 255})`;
              ctx.fillRect(left, top, part + 0.5, part + 0.5);
            }
            if (glow > 0) {
              ctx.fillStyle = `rgba(255,128,48,${TWILIGHT_GLOW * glow / 255})`;
              ctx.fillRect(left, top, part + 0.5, part + 0.5);
            }
          }
        }
      }
    }
    for (const pile of frame.piles) {  // fires glow round them, by night
      if (!(pile.fire & 1)) continue;
      const [px, py] = centre(pile.x, pile.y);
      glowAt(ctx, px, py, Math.max(6, FIRE_GLOW * cell), FIRE_GLOW_STRENGTH * (1 - daylight(sunLight(sun, pile.x + 0.5, pile.y + 0.5, frame.width, frame.height).rise)));
    }
  }
  for (const [agent, px, py, reach] of placed) drawHalos(ctx, agent, px, py, reach - RING_WIDTH);
  if (!drawn && hidden) sayTooFar(ctx, view);
  if (marquee && Math.max(Math.abs(marquee.nowX - marquee.x), Math.abs(marquee.nowY - marquee.y)) >= MAP_DRAG_THRESHOLD) {
    const x = Math.min(marquee.x, marquee.nowX), y = Math.min(marquee.y, marquee.nowY);
    const w = Math.abs(marquee.nowX - marquee.x) + 1, h = Math.abs(marquee.nowY - marquee.y) + 1;
    ctx.fillStyle = 'rgba(245,238,206,0.16)';
    ctx.fillRect(x, y, w, h);
    ctx.strokeStyle = 'rgb(245,238,206)';
    ctx.lineWidth = 1;
    ctx.strokeRect(x + 0.5, y + 0.5, w, h);
  }
  ctx.strokeStyle = css(GRID);
  ctx.lineWidth = 1;
  ctx.beginPath();
  if (cell * 10 >= 6) {
    for (let x = 0; x <= frame.width; x += 10) {
      const px = pyRound(geometry.x + x * cell) + 0.5;
      ctx.moveTo(px, geometry.y); ctx.lineTo(px, geometry.y + geometry.h);
    }
    for (let y = 0; y <= frame.height; y += 10) {
      const py = pyRound(geometry.y + y * cell) + 0.5;
      ctx.moveTo(geometry.x, py); ctx.lineTo(geometry.x + geometry.w, py);
    }
  }
  ctx.stroke();
  ctx.strokeStyle = 'rgb(80,99,85)';
  ctx.strokeRect(geometry.x + 0.5, geometry.y + 0.5, geometry.w, geometry.h);
}

// A Bitzkey as itself, with its hide, gear, herd's flag, leader and crown; and the rings round it if selected or on the export list.
function drawFigure(ctx, frame, agent, px, py, radius, opacity = 1, light = -1) {
  drawBitzkey(ctx, agent, px, py, radius, RING_WIDTH, agent.alive, opacity, light);
  if (agent.species) {  // its hide; near enough, its herd's flag and the one it follows
    const near = radius >= MAP_MARKS_RADIUS && agent.alive;
    const leader = near && agent.follows >= 0 && agent.follows !== agent.identifier ? frame.living.get(agent.follows) : null;
    drawMarks(ctx, px, py, radius, { hide: agent.hide || 0, herd: near ? frame.lands.groups.get(agent.realm)?.colour ?? null : null, leader });
  }
  drawGear(ctx, agent.wields, agent.wears, px, py, radius);
  if (agent.alive && agent.leader) drawCrown(ctx, px, py, radius, agent.rank);  // recognised a leader, a star for each rank
}

function drawHalos(ctx, agent, px, py, radius) {
  if (agent.identifier === app.selectedId || (agent.alive && app.selection.has(agent.identifier))) {
    drawReticle(ctx, px, py, (radius + RING_WIDTH + 3) * reticlePulse());
  }
  if (app.exportList.some(entry => entry.identifier === agent.identifier)) {
    ctx.strokeStyle = css(EXPORTING);
    ctx.lineWidth = 1;
    ctx.beginPath();
    ctx.arc(px, py, radius + RING_WIDTH + 6, 0, Math.PI * 2);
    ctx.stroke();
  }
}

// What lies on a square, drawn centred on (px, py) in a square `cell` across: worked land, piles, materials, gear, a
// shelter or one building, and a fire.
function drawThings(ctx, { meat, fruit, stone, bone, wood, gear, fire, arable }, px, py, cell) {
  const half = Math.max(2, pyRound(cell * 0.25));
  if (arable) {  // worked land, brown
    ctx.fillStyle = 'rgb(122,84,48)';
    ctx.fillRect(px - cell / 2, py - cell / 2, cell, cell);
  }
  if (meat) drawPile(ctx, true, meat, fruit ? px - half : px, py, half);
  if (fruit) drawPile(ctx, false, fruit, meat ? px + half : px, py, half);
  drawMaterials(ctx, stone, bone, wood, px, py, half);
  if (gear) {  // gear, a steel mark at the head of the square
    ctx.fillStyle = 'rgb(96,130,160)';
    ctx.fillRect(px - half / 2, py - half, half, Math.max(2, half / 2));
  }
  if (fire >> 1 & 3) {  // a shelter, or a dotted one still building
    ctx.strokeStyle = 'rgb(150,110,70)';
    ctx.lineWidth = Math.max(1, half / 4);
    ctx.setLineDash((fire >> 1 & 3) === 1 ? [2, 2] : []);
    ctx.strokeRect(px - half * 1.6, py - half * 1.6, half * 3.2, half * 3.2);
    ctx.setLineDash([]);
  }
  if (fire & 1) {  // a fire, a flame on the square
    ctx.fillStyle = 'rgb(255,120,20)';
    ctx.beginPath();
    ctx.arc(px, py, Math.max(2, half * 0.7), 0, Math.PI * 2);
    ctx.fill();
  }
}

function mousePoint(event) {
  const rect = map.getBoundingClientRect();
  return [event.clientX - rect.left, event.clientY - rect.top];
}

function livingAt(x, y) {
  const geometry = board();
  if (mapHits.length) {  // as drawn, in rings: the one under the pointer, the last drawn on top, else the nearest
    const inside = x >= geometry.x && y >= geometry.y && x < geometry.x + geometry.w && y < geometry.y + geometry.h;
    let nearest = null, distance = Math.max(9, geometry.cell * 1.6);
    for (let index = mapHits.length - 1; index >= 0; --index) {
      const [hx, hy, reach, identifier] = mapHits[index];
      const d = Math.hypot(x - hx, y - hy);
      if (d <= reach) return inside ? identifier : null;
      if (d < distance) { nearest = identifier; distance = d; }
    }
    if (nearest !== null) return inside ? nearest : null;
    // none drawn near: one too small to draw at this zoom, by its square, as before
  }
  let nearest = null, distance = Infinity;
  for (const agent of app.frame.living.values()) {
    const d = Math.hypot(x - (geometry.x + (agent.x + 0.5) * geometry.cell), y - (geometry.y + (agent.y + 0.5) * geometry.cell));
    if (d < distance) { nearest = agent; distance = d; }
  }
  const inside = x >= geometry.x && y >= geometry.y && x < geometry.x + geometry.w && y < geometry.y + geometry.h;
  return nearest && inside && distance < Math.max(9, geometry.cell * 1.6) ? nearest.identifier : null;
}

function pickOnMap(startX, startY, endX, endY, adding) {
  let picked = new Set();
  if (Math.max(Math.abs(endX - startX), Math.abs(endY - startY)) < MAP_DRAG_THRESHOLD) {
    const hit = livingAt(startX, startY);
    if (adding) {
      picked = new Set(app.selection);
      if (hit !== null && !picked.delete(hit)) picked.add(hit);
    } else if (hit !== null) {
      picked.add(hit);
    }
  } else {
    const geometry = board();
    const [left, right] = [Math.min(startX, endX), Math.max(startX, endX)];
    const [top, bottom] = [Math.min(startY, endY), Math.max(startY, endY)];
    if (adding) picked = new Set(app.selection);
    const points = mapHits.length ? mapHits : [...app.frame.living.values()].map(agent =>
      [geometry.x + (agent.x + 0.5) * geometry.cell, geometry.y + (agent.y + 0.5) * geometry.cell, 0, agent.identifier]);
    for (const [px, py, , identifier] of points) {
      if (px >= left && px <= right && py >= top && py <= bottom) picked.add(identifier);
    }
  }
  selectAll(picked);
}

// Exactly these picked, on the map and the graph alike; one picked shows in the inspector.
function selectAll(picked) {
  app.selection = new Set(picked);
  if (app.selection.size === 1) {
    app.selectedId = [...app.selection][0];
    app.showInsights = false;
  } else {
    app.selectedId = null;
  }
  agentCache = null;
  drawMap();
  drawSidebar();
  drawExemplars();
}

const HOMES = ['hot', 'medium', 'cold', 'very cold'];

function select(identifier) {
  selectAll(new Set([identifier]));
}

// Its whole herd (colour group) picked on the map, it still in the inspector.
function selectHerd(identifier, realm) {
  if (realm === undefined || realm < 0) return;
  selectAll(app.frame.agents.filter(agent => agent.alive && agent.realm === realm).map(agent => agent.identifier));
  app.selectedId = identifier;
  app.showInsights = false;
  drawSidebar();
}

// The look of the one a Bitzkey follows, as the daemon sends it, to draw small.
function leaderLook(found) {
  const leader = found.leader_look;
  return leader ? { dot: leader.dot_rgb, ring: leader.ring_rgb, social: leader.social_rgb, species: leader.species_index } : null;
}

// A portrait whose herd flag selects the herd and whose leader selects that leader, on a click there.
function clickableMarks(canvas, found) {
  const inside = (spot, event) => spot && event.offsetX >= spot.x && event.offsetX <= spot.x + spot.w && event.offsetY >= spot.y && event.offsetY <= spot.y + spot.h;
  canvas.addEventListener('click', event => {
    if (inside(canvas.spots.flag, event)) {
      event.stopPropagation();
      selectHerd(found.identifier, found.realm);
    } else if (inside(canvas.spots.leader, event)) {
      event.stopPropagation();
      select(found.leader_look.identifier);
    }
  });
  return canvas;
}

// Tab: the next living Bitzkey by identifier after the one selected, Shift+Tab the one before, round to the first
function stepSelection(way) {
  const identifiers = (app.frame?.agents ?? []).filter(agent => agent.alive).map(agent => agent.identifier).sort((a, b) => a - b);
  if (!identifiers.length) return;
  const at = app.selectedId;
  let next = identifiers[0];
  if (at !== null && at !== undefined) {
    if (way > 0) next = identifiers.find(identifier => identifier > at) ?? identifiers[0];
    else next = [...identifiers].reverse().find(identifier => identifier < at) ?? identifiers[identifiers.length - 1];
  }
  select(next);
}

const TEXT_SIZES = [1, 1.25, 1.5, 2];
let textSize = 0;

map.addEventListener('mousedown', event => {
  if (!app.frame || blind) return;
  const [x, y] = mousePoint(event);
  if (globe) {  // a right or middle drag turns the globe; a click picks the Bitzkey there
    if (event.button === 0) {
      const hit = [...globeHits].reverse().find(([hx, hy, reach]) => (x - hx) ** 2 + (y - hy) ** 2 <= (reach + 2) ** 2);
      if (hit) select(hit[3]);
      else selectAll(new Set());
    } else {
      turnFrom = { x, y, yaw: globeYaw, tilt: globeTilt };
    }
    event.preventDefault();
    return;
  }
  if (deploying && event.button === 2) {
    stopDeploying();
    event.preventDefault();
  } else if (deploying && event.button === 0) {
    const cell = cellAt(x, y);
    if (cell) deployAt(cell);
  } else if (event.button === 0) {
    marquee = { x, y, nowX: x, nowY: y, adding: event.ctrlKey || event.metaKey };
  } else if (event.button === 1 || event.button === 2) {
    const geometry = board();
    panFrom = { x, y, centre: clampedCentre(mapCentre ?? [app.frame.width / 2, app.frame.height / 2], geometry.view, geometry.cell) };
    event.preventDefault();
  }
});
// The square popup: moving the pointer over a map square lists the Bitzkeys stacked there, and the list stays
// while the pointer is over it; clicking a name selects that Bitzkey.
let square = null;
const squarePanel = element('div', { class: 'square-popup', hidden: true });
const SQUARE_DELAY = 400;  // milliseconds on a square before its popup
let squareTimer = 0;
$('map-holder').append(squarePanel);

function showSquare() {
  const here = square && app.frame ? app.frame.agents.filter(agent => agent.alive && agent.x === square[0] && agent.y === square[1]) : [];
  if (!square || !app.frame) {
    squarePanel.hidden = true;
    return;
  }
  const pile = app.frame.piles.find(({ x, y }) => x === square[0] && y === square[1]);
  const flags = pile?.fire ?? 0, building = flags >> 1 & 3;
  const zone = Math.max(0, Math.min(HOMES.length - 1, Math.round(app.frame.temperatures[square[1]])));
  const notes = [`WEATHER: ${HOMES[zone]}, ${app.state?.season ?? ''}`];
  if (building === 2) notes.push('SHELTER');
  else if (building === 1) notes.push(`SHELTER SITE ${flags >> 3 & 31}/${app.state?.shelter_units ?? 7}`);
  if (flags & 1) notes.push(`FIRE: ${flags >> 8} TURNS LEFT`);
  if (pile?.meat || pile?.fruit || pile?.cooked) notes.push(`MEAT ${pile.meat}  FRUIT ${pile.fruit}  COOKED ${pile.cooked}`);
  if (pile?.stone || pile?.bone || pile?.wood || pile?.gear) notes.push(`STONE ${pile.stone}  BONE ${pile.bone}  WOOD ${pile.wood}  GEAR ${pile.gear}`);
  // The groups claiming its land, each a row with its colour, to pick the group by; and WAR, contested
  const lands = app.frame.lands;
  const claim = lands?.patch ? lands.squares.find(({ patch }) => patch === Math.floor(square[1] / lands.patch) * lands.columns + Math.floor(square[0] / lands.patch)) : null;
  const claims = claim ? claim.realms.map((realm, at) => [realm, at === 0 ? claim.first : claim.second]).filter(([realm]) => realm >= 0 && lands.groups.has(realm)) : [];
  const GROUPS = ['PLANTS', 'GRAZERS', 'OMNIVORES', 'PREDATORS'];
  const geometry = board();
  const used = here.reduce((total, agent) => total + 1 + agent.size, 0);
  squarePanel.replaceChildren(
    element('div', { class: 'square-title' }, `SQUARE (${square[0]}, ${square[1]})   ${used}/${app.state?.cell_space ?? 10} SPACES`),
    ...notes.map(note => element('div', { class: 'square-title' }, note)),
    ...claims.map(([realm, colour]) => element('div', {
      class: 'square-row',
      onclick: () => { selectAll(app.frame.agents.filter(agent => agent.alive && agent.realm === realm).map(agent => agent.identifier)); showSquare(); },
    }, element('span', { class: 'land-chip', style: `background: rgb(${colour.join(',')})` }),
       `LAND OF ${GROUPS[lands.groups.get(realm).species]}: ${lands.groups.get(realm).members} STRONG`)),
    ...(claims.length > 1 ? [element('div', { class: 'square-title square-war' }, 'WAR')] : []),
    ...here.map(agent => element('div', {
      class: agent.identifier === app.selectedId ? 'square-row chosen' : 'square-row',
      onclick: () => { select(agent.identifier); showSquare(); },
    }, `#${pad3(agent.identifier)}  ${upper(SPECIES[agent.species])}   size ${agent.size}  ·  ${1 + agent.size} spaces`)));
  squarePanel.hidden = false;
  const holder = $('map-holder');
  let left = geometry.x + (square[0] + 1) * geometry.cell;  // touching the square, to reach it
  if (left + squarePanel.offsetWidth > holder.clientWidth - 4) left = geometry.x + square[0] * geometry.cell - squarePanel.offsetWidth;
  const top = Math.max(4, Math.min(holder.clientHeight - squarePanel.offsetHeight - 4, geometry.y + square[1] * geometry.cell));
  squarePanel.style.left = `${left}px`;
  squarePanel.style.top = `${top}px`;
}

window.addEventListener('mousemove', event => {
  if (!app.frame) return;
  const [x, y] = mousePoint(event);
  if (turnFrom) {  // dragged across, the globe turns about its axis; up or down, it tips
    const geometry = board(), radius = Math.min(geometry.view.w, geometry.view.h) * GLOBE_SHARE * globeZoom;
    globeYaw = turnFrom.yaw - (x - turnFrom.x) / radius;
    globeTilt = Math.max(-1.3, Math.min(1.3, turnFrom.tilt + (y - turnFrom.y) / radius));
    drawMap();
    return;
  }
  if (!squarePanel.contains(event.target)) {
    const cell = event.buttons === 0 && !deploying && !globe && event.target === map ? cellAt(x, y) : null;
    if (String(cell) !== String(square)) {  // its popup waits a moment on the square
      square = cell;
      squarePanel.hidden = true;
      clearTimeout(squareTimer);
      if (cell) squareTimer = setTimeout(showSquare, SQUARE_DELAY);
    }
  }
  if (deploying && painted && event.buttons & 1) {  // painting: another group every DEPLOY_GROUP cells
    const cell = cellAt(x, y);
    if (cell && Math.max(Math.abs(cell[0] - painted[0]), Math.abs(cell[1] - painted[1])) >= DEPLOY_GROUP) deployAt(cell);
  } else if (marquee) {
    marquee.nowX = x;
    marquee.nowY = y;
    drawMap();
  } else if (panFrom) {
    const geometry = board();
    mapCentre = clampedCentre([panFrom.centre[0] - (x - panFrom.x) / geometry.cell, panFrom.centre[1] - (y - panFrom.y) / geometry.cell],
                              geometry.view, geometry.cell);
    drawMap();
  }
});
window.addEventListener('mouseup', event => {
  turnFrom = null;
  if (deploying && event.button === 0) painted = null;
  if (marquee && event.button === 0) {
    const [x, y] = mousePoint(event);
    const { x: startX, y: startY, adding } = marquee;
    marquee = null;
    pickOnMap(startX, startY, x, y, adding);
  }
  if (panFrom && (event.button === 1 || event.button === 2)) panFrom = null;
});
map.addEventListener('contextmenu', event => event.preventDefault());
map.addEventListener('wheel', event => {
  if (!app.frame) return;
  event.preventDefault();
  if (globe) {
    globeZoom = Math.max(0.5, Math.min(GLOBE_ZOOM_MAX, globeZoom * MAP_ZOOM_STEP ** (event.deltaY < 0 ? 1 : -1)));
    drawMap();
    return;
  }
  const [x, y] = mousePoint(event);
  const geometry = board();
  const cellX = (x - geometry.x) / geometry.cell, cellY = (y - geometry.y) / geometry.cell;  // stays under the pointer
  const notches = event.deltaY < 0 ? 1 : -1;
  mapZoom = Math.max(1, Math.min(MAP_ZOOM_MAX, mapZoom * MAP_ZOOM_STEP ** notches));
  const scale = geometry.fit * mapZoom;
  mapCentre = clampedCentre([cellX - (x - geometry.view.w / 2) / scale, cellY - (y - geometry.view.h / 2) / scale], geometry.view, scale);
  drawMap();
}, { passive: false });
new ResizeObserver(() => drawMap()).observe($('map-holder'));
// ---------------------------------------------------------------------------------------------
// The globe: the map wrapped round a sphere, turned about its axis by dragging and tipped up or down, zoomed by the
// wheel, with each square's Bitzkeys stacked on it, the largest at the bottom, as in the window app.

const globeGround = document.createElement('canvas');
const globeFrame = document.createElement('canvas');

const TERRAIN_SHIFT = 25;  // the terrain's two bits in the social word, after the traits and neurodivergence
const filterRow = (labels, shown) => element('div', { class: 'filter-row' }, labels.map((label, kind) =>
  element('button', { class: shown[kind] ? 'on' : '', onclick: event => {
    shown[kind] = !shown[kind];
    event.currentTarget.classList.toggle('on', shown[kind]);
    drawMap();
  } }, label)));
const viewButtons = element('div', { class: 'view-buttons' },
  element('button', { class: 'view-map', onclick: () => { globe = blind = false; showViewButtons(); drawMap(); loadFrame(); } }, 'MAP'),
  element('button', { class: 'view-globe', onclick: () => { globe = true; blind = false; showViewButtons(); drawMap(); loadFrame(); } }, 'GLOBE'),
  element('button', { class: 'view-blind', onclick: () => { blind = true; selectAll(new Set()); showViewButtons(); drawMap(); } }, 'BLIND'),
  element('button', { class: 'view-lod', onclick: () => { lod = !lod; showViewButtons(); drawMap(); } }, 'LOD MANAGER'),
  element('button', { class: 'view-lands', onclick: () => { landsShown = !landsShown; showViewButtons(); drawMap(); } }, 'LANDS'));
// Beneath them, the filters: a row by species, a row by terrain
const filterButtons = element('div', { class: 'filter-buttons' },
  filterRow(['PLANTS', 'GRAZERS', 'OMNIVORES', 'PREDATORS'], speciesShown),
  filterRow(['TERRESTRIAL', 'AQUATIC', 'AVIAN', 'AMPHIBIOUS'], terrainShown));
$('map-holder').append(viewButtons, filterButtons);
function showViewButtons() {
  viewButtons.querySelector('.view-map').classList.toggle('on', !globe && !blind);
  viewButtons.querySelector('.view-globe').classList.toggle('on', globe && !blind);
  viewButtons.querySelector('.view-blind').classList.toggle('on', blind);
  viewButtons.querySelector('.view-lod').classList.toggle('on', lod);
  viewButtons.querySelector('.view-lands').classList.toggle('on', landsShown);
}
showViewButtons();

function drawGlobeGround(frame, thingsStand) {
  // The map flat, a few pixels a square: the rows' colours, the sea, their textures and grass, and the night.
  const per = Math.max(2, Math.min(12, Math.floor(GLOBE_TEXTURE / Math.max(frame.width, frame.height))));
  if (globeGround.width !== frame.width * per || globeGround.height !== frame.height * per) {
    globeGround.width = frame.width * per;
    globeGround.height = frame.height * per;
  }
  const ctx = globeGround.getContext('2d');
  for (let y = 0; y < frame.height; ++y) {
    const land = GROUNDS[Math.max(0, Math.min(3, Math.round(frame.temperatures[y])))];
    const zone = css(zoneColour(frame.temperatures[y])), sea = css(seaColour(frame.temperatures[y]));
    for (let x = 0; x < frame.width; ++x) {
      const square = frame.grass[y * frame.width + x];
      ctx.fillStyle = square & 2 ? sea : zone;
      ctx.fillRect(x * per, y * per, per, per);
      if (square & 12) {  // terrain
        ctx.fillStyle = square & 4 ? 'rgb(112,104,98)' : 'rgb(34,82,40)';
        ctx.fillRect(x * per, y * per, per, per);
      }
      if (square & 48) {  // a crevasse, dark; a river, blue
        ctx.fillStyle = square & 32 ? 'rgb(52,110,190)' : 'rgb(24,20,16)';
        ctx.fillRect(x * per, y * per, per, per);
      }
      if (per >= TEXTURE_FROM) {
        const variant = ((Math.imul(x, 73856093) ^ Math.imul(y, 19349663)) >>> 0) % GROUND_VARIANTS;
        ctx.drawImage(groundTile(square & 2 ? 'sea' : land, per, variant), x * per, y * per, per, per);
        if (square & 1) ctx.drawImage(grassTuft(per, (square & 2) !== 0), x * per, y * per, per, per);
      } else if (square & 1) {
        ctx.fillStyle = css(square & 2 ? SEA_GRASS : GRASS);
        ctx.fillRect(x * per + per / 4, y * per + per / 4, per / 2, per / 2);
      }
    }
  }
  if (landsShown && frame.lands?.patch) {  // each group's land in its colour, faintly
    const { patch, columns } = frame.lands;
    for (const { patch: square, first } of frame.lands.squares) {
      ctx.fillStyle = `rgba(${first.join(',')},0.27)`;
      ctx.fillRect((square % columns) * patch * per, Math.floor(square / columns) * patch * per, patch * per, patch * per);
    }
  }
  if (!thingsStand) for (const pile of frame.piles) drawThings(ctx, pile, (pile.x + 0.5) * per, (pile.y + 0.5) * per, per);
}

function drawGlobe(frame, ctx, view) {
  const scale = view.scale;
  const radius = Math.min(view.w, view.h) * GLOBE_SHARE * globeZoom;
  const cell = Math.PI * radius / frame.height;  // a square's height at the globe's face
  const thingsStand = cell >= PROP_DETAIL;  // close enough that what lies on a square stands on it
  drawGlobeGround(frame, thingsStand);
  const width = frame.width, height = frame.height;
  const gw = globeGround.width, gh = globeGround.height, per = gw / width;
  const sun = sunNow(frame);
  let reliefKey = 0;
  for (let at = 0; at < frame.grass.length; ++at) if (frame.grass[at] & 12) reliefKey += at + 1;
  const rise = (x, y) => {
    const square = frame.grass[Math.max(0, Math.min(height - 1, y)) * width + (((x % width) + width) % width)];
    return square & 4 ? 1 : square & 8 ? 0.3 : 0;
  };
  if (!globeShade || globeShade.key !== reliefKey || globeShade.gw !== gw || globeShade.gh !== gh) {
    // Ridges and thickets in relief: the slope of the land at each pixel of the ground, ridges high and thickets a
    // little raised and rough, worked out again only as the terrain changes; lit by the sun as it moves.
    const lie = (tx, ty) => {
      const sx = tx / per - 0.5, sy = ty / per - 0.5, ix = Math.floor(sx), iy = Math.floor(sy), fx = sx - ix, fy = sy - iy;
      return (rise(ix, iy) * (1 - fx) + rise(ix + 1, iy) * fx) * (1 - fy) + (rise(ix, iy + 1) * (1 - fx) + rise(ix + 1, iy + 1) * fx) * fy;
    };
    let slopeX = null, slopeY = null, rough = null;
    if (reliefKey) {
      slopeX = new Float32Array(gw * gh); slopeY = new Float32Array(gw * gh); rough = new Float32Array(gw * gh).fill(1);
      for (let ty = 0; ty < gh; ++ty) {
        for (let tx = 0; tx < gw; ++tx) {
          const at = ty * gw + tx;
          slopeX[at] = (lie(tx + 1.5, ty + 0.5) - lie(tx - 0.5, ty + 0.5)) * per / 2;  // rising east
          slopeY[at] = (lie(tx + 0.5, ty + 1.5) - lie(tx + 0.5, ty - 0.5)) * per / 2;  // rising south
          if (rise(Math.floor(tx / per), Math.floor(ty / per)) === 0.3) {  // scrub: rough
            const noise = (Math.imul(tx, 73856093) ^ Math.imul(ty, 19349663)) >>> 0;
            rough[at] = 0.8 + 0.2 * ((noise >>> 7) % 97) / 96;
          }
        }
      }
    }
    globeShade = { key: reliefKey, gw, gh, slopeX, slopeY, rough };
  }
  const { slopeX, slopeY, rough } = globeShade;
  // The shadows ridges cast now, square by square, away from the sun, longer as it is lower.
  let cast = null;
  if (slopeX) {
    cast = new Float32Array(width * height);
    for (let y = 0; y < height; ++y) {
      for (let x = 0; x < width; ++x) {
        if (!(frame.grass[y * width + x] & 4)) continue;
        const light = sunLight(sun, x + 0.5, y + 0.5, width, height), length = shadowLength(light) * RIDGE_TALL, flat = Math.hypot(light.east, light.north);
        if (length <= 0 || flat <= 0) continue;
        const wayX = -light.east / flat, wayY = light.north / flat, strength = daylight(light.rise);
        for (let along = 0.5; along <= length + 0.5; along += 0.5) {
          const sx = Math.floor(x + 0.5 + wayX * along), sy = Math.floor(y + 0.5 + wayY * along);
          if (sy < 0 || sy >= height) break;
          const wx = ((sx % width) + width) % width;
          if (frame.grass[sy * width + wx] & 4) continue;
          cast[sy * width + wx] = Math.max(cast[sy * width + wx], strength * (1 - 0.4 * along / (length + 0.5)));
        }
      }
    }
  }
  const size = 2 * Math.ceil(radius * scale) + 1;  // in device pixels
  const pixelRadius = radius * scale;
  if (!globeLook || globeLook.size !== size || globeLook.tilt !== globeTilt) {
    const n = size * size;
    const longitudeSin = new Float32Array(n), longitudeCos = new Float32Array(n), row = new Float32Array(n).fill(-1), facing = new Float32Array(n);
    const latSin = new Float32Array(n), latCos = new Float32Array(n), longitude = new Float32Array(n);
    const c = Math.cos(globeTilt), sn = Math.sin(globeTilt), half = size / 2;
    for (let py = 0; py < size; ++py) {
      for (let px = 0; px < size; ++px) {
        const nx = (px + 0.5 - half) / pixelRadius, ny = -(py + 0.5 - half) / pixelRadius, rr = nx * nx + ny * ny;
        if (rr >= 1) continue;
        const nz = Math.sqrt(1 - rr), y1 = ny * c + nz * sn, z1 = -ny * sn + nz * c;  // tipped back upright
        const at = py * size + px, lon = Math.atan2(nx, z1), clamped = Math.max(-1, Math.min(1, y1));
        longitude[at] = lon;
        longitudeSin[at] = Math.sin(lon); longitudeCos[at] = Math.cos(lon);
        row[at] = 0.5 - Math.asin(clamped) / Math.PI;
        facing[at] = nz;
        latSin[at] = clamped; latCos[at] = Math.sqrt(Math.max(0, 1 - clamped * clamped));
      }
    }
    globeLook = { size, tilt: globeTilt, longitude, longitudeSin, longitudeCos, row, facing, latSin, latCos };
  }
  const ground = globeGround.getContext('2d').getImageData(0, 0, gw, gh).data;
  // Only the part of the disc in view is worked out: zoomed in, most of it lies outside.
  const cx = view.w / 2, cy = view.h / 2, discLeft = Math.round(cx * scale) - (size - 1) / 2, discTop = Math.round(cy * scale) - (size - 1) / 2;
  const seenX0 = Math.max(0, Math.floor(-discLeft)), seenX1 = Math.min(size, Math.ceil(view.w * scale - discLeft));
  const seenY0 = Math.max(0, Math.floor(-discTop)), seenY1 = Math.min(size, Math.ceil(view.h * scale - discTop));
  const seenW = Math.max(1, seenX1 - seenX0), seenH = Math.max(1, seenY1 - seenY0);
  if (globeFrame.width !== seenW || globeFrame.height !== seenH) { globeFrame.width = seenW; globeFrame.height = seenH; }
  const fctx = globeFrame.getContext('2d');
  const image = fctx.createImageData(seenW, seenH), out = image.data;
  const turn = globeYaw / (2 * Math.PI), yawSin = Math.sin(globeYaw), yawCos = Math.cos(globeYaw);
  for (let py = seenY0; py < seenY1; ++py) for (let px = seenX0; px < seenX1; ++px) {
    const at = py * size + px, o = ((py - seenY0) * seenW + (px - seenX0)) * 4;
    const row = globeLook.row[at];
    if (row < 0) continue;
    let u = globeLook.longitude[at] / (2 * Math.PI) + 0.5 + turn;
    u -= Math.floor(u);
    const texel = Math.min(gh - 1, Math.floor(row * gh)) * gw + Math.min(gw - 1, Math.floor(u * gw)), from = texel * 4;
    // Lit by the sun: how high it stands over this point, the land's slope there, and the shadows on it.
    const sinLong = globeLook.longitudeSin[at] * yawCos + globeLook.longitudeCos[at] * yawSin, cosLong = globeLook.longitudeCos[at] * yawCos - globeLook.longitudeSin[at] * yawSin;
    const sinLat = globeLook.latSin[at], cosLat = globeLook.latCos[at];
    const sunHigh = sun.x * cosLat * sinLong + sun.y * sinLat + sun.z * cosLat * cosLong, day = daylight(sunHigh), glow = twilight(sunHigh);
    let relief = 1;
    if (slopeX) {
      const east = sun.x * cosLong - sun.z * sinLong, north = -sun.x * sinLat * sinLong + sun.y * cosLat - sun.z * sinLat * cosLong;
      const facingSun = Math.max(0.55, Math.min(1.4, 1 - 0.55 * (slopeX[texel] * east - slopeY[texel] * north)));  // a slope rising away from the sun faces it
      relief = (1 + (facingSun - 1) * day) * rough[texel] * (1 - 0.34 * cast[Math.floor(Math.floor(texel / gw) / per) * width + Math.floor((texel % gw) / per)]);
    }
    const lit = (NIGHT_LIGHT + (1 - NIGHT_LIGHT) * day * (0.6 + 0.4 * Math.max(0, sunHigh))) * (0.8 + 0.2 * globeLook.facing[at]) * relief;
    out[o] = ground[from] * lit * (1 + 0.35 * glow) + NIGHT_TINT[0] * (1 - day);
    out[o + 1] = ground[from + 1] * lit * (1 + 0.08 * glow) + NIGHT_TINT[1] * (1 - day);
    out[o + 2] = ground[from + 2] * lit * (1 - 0.15 * glow) + NIGHT_TINT[2] * (1 - day);
    out[o + 3] = 255;
  }
  fctx.putImageData(image, 0, 0);
  if (seenX1 > seenX0 && seenY1 > seenY0) ctx.drawImage(globeFrame, (discLeft + seenX0) / scale, (discTop + seenY0) / scale, seenW / scale, seenH / scale);

  // What stands on the globe, drawn from its back to its front: each square's Bitzkeys in rings round its largest,
  // and close up, its rocks or scrub and what lies on it, each upright on the ground, leaning out with the globe, lit
  // by the sun and casting its shadow on the ground away from it.
  const c = Math.cos(globeTilt), sn = Math.sin(globeTilt);
  const seen = (vx, vy, vz) => {  // a way in the map's frame, on the screen: turned, then tipped
    const x = vx * yawCos - vz * yawSin, z = vx * yawSin + vz * yawCos;
    return [x, -(vy * c - z * sn)];
  };
  const [sunScreenX, sunScreenY] = seen(sun.x, sun.y, sun.z);
  const spot = (mapX, mapY) => {  // a point of the map, in squares: where on the screen, how near the front, its up, its ground's ways, and its light
    const latitude = (0.5 - mapY / height) * Math.PI, longitude = (mapX / width - 0.5) * 2 * Math.PI;
    const sinLat = Math.sin(latitude), cosLat = Math.cos(latitude), sinLong = Math.sin(longitude), cosLong = Math.cos(longitude);
    const [x, down] = seen(cosLat * sinLong, sinLat, cosLat * cosLong), y = -down;
    const depth = sinLat * sn + (cosLat * sinLong * yawSin + cosLat * cosLong * yawCos) * c;
    if (depth < 0.08) return null;  // round the back, or too near the edge to see
    const out = Math.hypot(x, y), upX = x, upY = -y - (1 - out), length = Math.hypot(upX, upY);  // straight up where it faces us
    const [eastX, eastY] = seen(cosLong, 0, -sinLong), [northX, northY] = seen(-sinLat * sinLong, cosLat, -sinLat * cosLong);
    return { x: cx + x * radius, y: cy - y * radius, depth, upX: upX / length, upY: upY / length, eastX, eastY, northX, northY, light: sunLight(sun, mapX, mapY, width, height) };
  };
  const canDim = 'filter' in ctx;
  const stand = (at, foot, draw, alpha = 1) => {  // drawn about (0, 0), stood with its foot `foot` below that on the ground, dimmed by night
    ctx.save();
    ctx.globalAlpha = alpha;
    const day = daylight(at.light.rise);
    if (canDim && day < 0.999) ctx.filter = `brightness(${NIGHT_LIGHT + (1 - NIGHT_LIGHT) * day})`;
    ctx.translate(at.x + at.upX * foot, at.y + at.upY * foot);
    ctx.rotate(Math.atan2(at.upX, -at.upY));
    draw();
    ctx.restore();
  };
  const litWay = (at) => {  // the sun's way on a picture stood there
    const turnBy = -Math.atan2(at.upX, -at.upY), cs = Math.cos(turnBy), ss = Math.sin(turnBy);
    return lightWay(sunScreenX * cs - sunScreenY * ss, sunScreenX * ss + sunScreenY * cs);
  };
  const shadows = [];
  const castShadow = (at, tall, wide) => {  // its shadow on the ground: `tall` and `wide`, from its foot away from the sun
    const length = shadowLength(at.light) * tall, flat = Math.hypot(at.light.east, at.light.north);
    if (length <= 0.5 || flat <= 0) return;
    const awayEast = -at.light.east / flat, awayNorth = -at.light.north / flat;
    shadows.push(capsule(at.x, at.y, at.x + (awayEast * at.eastX + awayNorth * at.northX) * length, at.y + (awayEast * at.eastY + awayNorth * at.northY) * length, wide / 2));
  };
  const things = [];  // [depth, kind (0 rock or bush, 1 what lies there, 2 Bitzkeys), x, y, spot, what]
  const squares = new Map();
  for (const agent of frame.agents) {
    if (agent.opacity <= 0) continue;
    const key = agent.y * width + agent.x;
    if (!squares.has(key)) squares.set(key, []);
    squares.get(key).push(agent);
  }
  for (const [key, members] of squares) {
    const x = key % width, y = Math.floor(key / width), at = spot(x + 0.5, y + 0.5);
    if (at) things.push([at.depth, 2, x, y, at, members]);
  }
  const near = (at) => at && at.x > -4 * cell && at.y > -4 * cell && at.x < view.w + 4 * cell && at.y < view.h + 4 * cell;
  if (cell >= TEXTURE_FROM) {
    for (let y = 0; y < height; ++y) {
      for (let x = 0; x < width; ++x) {
        if (!(frame.grass[y * width + x] & 12)) continue;
        const at = spot(x + 0.5, y + 0.5);
        if (near(at)) things.push([at.depth, 0, x, y, at, frame.grass[y * width + x] & 4]);
      }
    }
  }
  const fires = [];
  for (const pile of frame.piles) {
    const at = (thingsStand || pile.fire & 1) ? spot(pile.x + 0.5, pile.y + 0.5) : null;
    if (!near(at)) continue;
    if (pile.fire & 1) fires.push(at);
    if (thingsStand) things.push([at.depth, 1, pile.x, pile.y, at, pile]);
  }
  things.sort((a, b) => a[0] - b[0] || a[1] - b[1]);
  globeHits = [];
  const [smallest, largest] = mapDotRadii(cell);
  const least = smallestShown(globeZoom, 0.5, GLOBE_ZOOM_MAX);
  let drawn = 0, hidden = 0;
  const placed = new Map();  // each square's Bitzkeys in their rings, laid on the ground, those further back first
  for (const [depth, kind, x, y, at, what] of things) {
    const shrink = 0.55 + 0.45 * depth;  // foreshortened toward the edge
    if (kind === 0) {
      const size = Math.max(3, cell * 0.8 * shrink);
      castShadow(at, size * (what ? 0.8 : 0.6), size * 0.8);
      continue;
    }
    if (kind === 1) {
      const square = cell * shrink;
      if ((what.fire >> 1 & 3) >= 2) castShadow(at, square * 0.7, square * 0.8);
      else if (what.fire >> 1 & 3) castShadow(at, square * 0.3, square * 0.7);
      else if (what.meat || what.fruit) castShadow(at, square * 0.2, square * 0.5);
      continue;
    }
    const members = what.filter(agent => shownAt(agent, least)).sort((a, b) => b.size - a.size);
    drawn += members.length;
    hidden += what.filter(agent => !shownAt(agent, least) && tooSmall(agent)).length;  // too small to see from this far out
    const reaches = members.map(agent => Math.max(2, Math.round(dotRadius(agent.size, largest, smallest) * shrink)) + RING_WIDTH);
    const places = ringPlaces(reaches);
    const acrossX = -at.upY, acrossY = at.upX;
    const order = members.map((agent, index) => index).sort((a, b) => places[a][1] - places[b][1]);
    const here = [];
    for (const index of order) {
      const [dx, dy] = places[index];
      const base = { ...at, x: at.x + acrossX * dx - at.upX * dy * depth, y: at.y + acrossY * dx - at.upY * dy * depth };
      here.push([members[index], base, reaches[index]]);
      castShadow(base, reaches[index] * 2 * members[index].opacity, reaches[index] * 1.7);
    }
    placed.set(y * width + x, here);
  }
  if (shadows.length) {  // all the shadows at once, so where they cross the ground is no darker
    const mask = shadowMask(view);
    mask.ctx.fillStyle = 'rgb(0,0,0)';
    for (const corners of shadows) {
      mask.ctx.beginPath();
      corners.forEach(([px, py], index) => mask.ctx[index ? 'lineTo' : 'moveTo'](px, py));
      mask.ctx.closePath();
      mask.ctx.fill();
    }
    ctx.save();
    ctx.globalAlpha = SHADOW_ALPHA / 255;
    ctx.drawImage(mask.canvas, 0, 0, view.w, view.h);
    ctx.restore();
  }
  for (const agent of frame.agents) {  // the way each came this turn, faint, beneath them all
    if (!agent.trail.length || !shownAt(agent, least)) continue;
    const dot = dotRadius(agent.size, largest, smallest);
    for (const [x, y] of agent.trail) {
      const at = spot(x + 0.5, y + 0.5);
      if (at) stand(at, dot + RING_WIDTH, () => drawBitzkey(ctx, agent, 0, 0, Math.max(2, Math.round(dot * (0.55 + 0.45 * at.depth))), RING_WIDTH, agent.alive, 1, litWay(at)), TRAIL_OPACITY);
    }
  }
  const halos = [];
  for (const [depth, kind, x, y, at, what] of things) {
    const shrink = 0.55 + 0.45 * depth;
    if (kind === 0) {
      const size = Math.max(3, cell * 0.8 * shrink);
      stand(at, size / 2, () => (what ? drawRock : drawBush)(ctx, 0, 0, size, x * 7 + y * 13));
      continue;
    }
    if (kind === 1) {
      const square = cell * shrink;
      stand(at, square / 2, () => drawThings(ctx, what, 0, 0, square));
      continue;
    }
    for (const [agent, base, reach] of placed.get(y * width + x) || []) {
      const dot = reach - RING_WIDTH;
      stand(base, reach, () => drawFigure(ctx, frame, agent, 0, 0, dot, 1, litWay(base)), agent.opacity);
      const fx = base.x + base.upX * reach, fy = base.y + base.upY * reach;
      halos.push([agent, fx, fy, dot]);
      if (agent.alive) globeHits.push([fx, fy, reach, agent.identifier]);  // drawn last, on top
    }
  }
  for (const at of fires) glowAt(ctx, at.x, at.y, Math.max(6, FIRE_GLOW * cell), FIRE_GLOW_STRENGTH * (1 - daylight(at.light.rise)));  // fires glow round them, by night
  for (const [agent, fx, fy, dot] of halos) drawHalos(ctx, agent, fx, fy, dot);
  if (!drawn && hidden) sayTooFar(ctx, view);
}

// H hides everything but the map or globe, which then fill the window; H again brings it all back.
function toggleHud() {
  document.body.classList.toggle('hud-hidden');
  drawMap();
}


// ---------------------------------------------------------------------------------------------
// The exemplar cards

let exemplarStats = null;
let exemplarCards = [];

async function loadExemplars() {
  if (!exemplarStats) {
    const loaded = await api('/api/exemplar_stats');
    exemplarStats = loaded.stats;
    if (!Array.isArray(exemplarChoices) || exemplarChoices.length !== 10) exemplarChoices = loaded.defaults;
  }
  exemplarCards = await api('/api/exemplars', { choices: exemplarChoices });
  drawExemplars();
}

function drawExemplars() {
  if (!exemplarStats) return;
  for (const [side, holder] of [[0, $('exemplars-left')], [1, $('exemplars-right')]]) {
    if (holder.childElementCount !== 5) {
      holder.replaceChildren(...[0, 1, 2, 3, 4].map(index => {
        const slot = side * 5 + index;
        const menu = element('select', { title: 'What this card shows' },
          exemplarStats.map((title, stat) => element('option', { value: stat }, title)));
        menu.addEventListener('change', () => {
          exemplarChoices[slot] = Number(menu.value);
          remember('exemplars', exemplarChoices);
          loadExemplars();
        });
        menu.addEventListener('mousedown', event => event.stopPropagation());
        menu.addEventListener('click', event => event.stopPropagation());
        const card = element('div', { class: 'card' }, menu, element('div', { class: 'card-body' }));
        card.addEventListener('click', () => {
          const identifier = exemplarCards[slot]?.identifier;
          if (identifier !== undefined) select(identifier);
        });
        return card;
      }));
    }
    for (let index = 0; index < 5; ++index) {
      const slot = side * 5 + index, card = holder.children[index], found = exemplarCards[slot];
      const menu = card.firstChild;
      if (document.activeElement !== menu) menu.value = exemplarChoices[slot];
      if (!found) continue;
      card.classList.toggle('chosen', found.identifier !== undefined && found.identifier === app.selectedId);
      const key = JSON.stringify([found.identifier, found.said]);
      const body = card.lastChild;
      if (body.dataset.key === key) continue;
      body.dataset.key = key;
      if (found.identifier === undefined) {
        body.replaceChildren(element('div', { class: 'card-none' }, found.said));
        continue;
      }
      const radius = Math.max(4, Math.min(16, Math.floor(card.clientHeight / 5)));
      body.replaceChildren(
        clickableMarks(portraitCanvas({ dot: found.dot_rgb, ring: found.ring_rgb, social: found.social_rgb, species: found.species_index }, radius, RING_WIDTH, true,
          { wields: found.wields, wears: found.wears, rank: found.rank, hide: found.hide, herd: found.herd_rgb, leader: leaderLook(found) }), found),
        element('div', { class: 'card-text' },
          element('span', { class: 'card-name' }, `#${pad3(found.identifier)}`,
            found.rank > 0 ? element('span', { class: 'card-title' }, `  ${upper(tr(found.rank_title))}`) : ''),
          element('span', { class: 'card-name' }, `${tr(found.terrain)} ${tr(found.species)}`),  // its own line, so a long name fits
          element('span', { class: 'card-said' }, found.said)));
    }
  }
}

// ---------------------------------------------------------------------------------------------
// The sidebar: the selected Bitzkey, the insights, or neither

async function drawSidebar() {
  const holder = $('sidebar-body');
  if (app.showInsights) {
    const data = await api('/api/insights');
    if (!app.showInsights) return;
    const scroll = holder.scrollTop;
    holder.replaceChildren(insightsPanel(data));
    holder.scrollTop = scroll;
    return;
  }
  if (app.selectedId === null) {
    holder.replaceChildren(...[
      element('div', { class: 'heading' }, 'SELECTED BITZKEY'),
      element('div', { class: 'hint' }, 'Click a dot to inspect its genome; drag a box to pick several.'),
      element('div', { class: 'faint' }, 'CTRL+click adds or takes one out.'),
      app.selection.size ? element('div', { class: 'picked' }, `${app.selection.size} picked on the map and the colour graph.`) : null,
      app.selection.size ? element('div', { class: 'sidebar-buttons' },
        element('button', { onclick: () => catalogIdentifiers([...app.selection]) }, 'ADD TO CATALOG'),
        element('button', { onclick: () => exportIdentifiers([...app.selection], false) }, 'COPY')) : null].filter(Boolean));
    return;
  }
  const identifier = app.selectedId;
  let agent;
  try {
    agent = await api(`/api/agent/${identifier}`);
  } catch {
    return;
  }
  if (app.selectedId !== identifier || app.showInsights) return;
  agentCache = agent;
  const listed = app.exportList.some(entry => entry.identifier === identifier);
  holder.replaceChildren(
    element('div', { class: 'heading-row' }, element('div', { class: 'heading' }, 'SELECTED BITZKEY'),
      agent.alive !== false ? element('button', { onclick: () => inspectBrains(identifier) }, 'INSPECT BRAINS') : null),
    details(agent, { behind: true, onFlag: () => selectHerd(agent.identifier, agent.realm), onLeader: () => select(agent.leader_look.identifier),
                     leader: leaderLook(agent) }),
    element('div', { class: 'faint keys', style: { marginTop: '14px' } }, 'C  copy as JSON      A  export      K  catalog'),
    element('div', { class: 'sidebar-buttons' },
      element('button', { class: listed ? 'lit' : '', onclick: toggleExport }, listed ? 'REMOVE FROM EXPORT' : 'ADD TO EXPORT'),
      element('button', { onclick: () => catalogIdentifiers([identifier]) }, 'ADD TO CATALOG')));
}

function insightsPanel(data) {
  const panel = element('div', { class: 'insights' },
    element('div', { class: 'panel-tools' }, element('button', { onclick: openDeathReport }, 'DEATH REPORT')));
  const heads = data.species.map(name => element('th', {}, upper(name.slice(0, 4))));
  const table = (title, note, rows) => {
    panel.append(element('h3', {}, title), element('div', { class: 'sub' }, note));
    panel.append(element('table', {}, element('tr', {}, element('th', {}, ''), heads.map(head => head.cloneNode(true))), rows));
  };
  const topicRow = topic => element('tr', {}, element('td', { class: 'topic', colspan: String(heads.length + 1) }, topic));
  table('BEHAVIOUR', '% of chances taken, recent turns',  // by topic, alphabetically within each, each action's tooltip saying what it is
    data.behaviour.flatMap((row, index) => [
      ...(index === 0 || data.behaviour[index - 1].topic !== row.topic ? [topicRow(row.topic)] : []),
      element('tr', { title: row.about }, element('td', {}, upper(row.action)), row.shares.map(share => element('td', { class: 'num' }, share)))]));
  table('LIFE', 'averages of the living',
    data.life.map(row => element('tr', {}, element('td', {}, row.label), row.values.map(value => element('td', { class: 'num' }, String(value).padStart(4))))));
  table('TEMPERAMENT', 'average now; green above inborn, amber below',
    data.temperament.map(row => element('tr', {}, element('td', {}, upper(row.trait)),
      row.values.map(value => element('td', { class: `num ${value === null ? '' : value.shift > 0 ? 'up' : value.shift < 0 ? 'down' : ''}` },
        value === null ? '   -' : value.value)))));
  panel.append(element('h3', {}, 'KEENEST BY ACTION'), element('div', { class: 'sub' }, 'the group most likely to take each chance'));
  if (!data.keenest.length) panel.append(element('div', { class: 'faint' }, 'not enough chances yet'));
  data.keenest.forEach((row, index) => {
    if (index === 0 || data.keenest[index - 1].topic !== row.topic) panel.append(element('div', { class: 'block-title' }, row.topic));
    panel.append(element('div', { class: 'group', title: row.about },
      element('span', { style: { color: 'var(--muted)', width: '76px', flex: 'none' } }, upper(row.action)),
      element('span', { style: { flex: '1', fontFamily: 'var(--sans)', color: 'var(--soft)', overflow: 'hidden', textOverflow: 'ellipsis' } }, row.label),
      element('span', {}, row.share)));
  });
  return panel;
}

// ---------------------------------------------------------------------------------------------
// The death report and a brain inspected

// A table laid over the page: a title, a note, a header row and rows; ESC or CLOSE closes it.
function showTable(title, note, header, rows) {
  showTables(title, note, [{ header, rows }]);
}

// A report of several tables, each with its own heading (if any) and header row.
function showTables(title, note, tables) {
  const close = () => {
    document.removeEventListener('keydown', onKey, true);
    shade.remove();
  };
  const onKey = event => {
    if (event.key === 'Escape' || event.key === 'Enter') {
      event.stopPropagation();
      event.preventDefault();
      close();
    }
  };
  const shade = element('div', { class: 'shade dialog-shade', onclick: event => { if (event.target === shade) close(); } },
    element('div', { class: 'dialog report' },
      element('h2', {}, title),
      element('p', {}, note),
      element('div', { class: 'report-body scroll' }, tables.map(({ heading, header, rows }) => [
        heading ? element('h3', { class: 'report-heading' }, heading) : null,
        element('table', { class: 'report-table' },
          element('thead', {}, element('tr', {}, header.map(cell => element('th', {}, cell)))),
          element('tbody', {}, rows.map(row => element('tr', {}, row.map(cell =>
            cell instanceof Node ? cell : /%\s*$/.test(String(cell))  // a share shaded by its size: a heatmap
              ? element('td', { style: { background: heat(Math.max(0, Math.min(1, parseFloat(cell) / 100))) } }, cell)
              : element('td', {}, cell))))))])),
      element('div', { class: 'dialog-buttons' }, element('button', { class: 'primary', onclick: close }, 'CLOSE'))));
  document.body.append(shade);
  document.addEventListener('keydown', onKey, true);
}

async function openDeathReport() {
  try {
    const data = await api('/api/deaths');
    const header = first => [first, ...data.species.map(upper), 'ALL'];
    const rows = list => list.map(row => [row.label, ...row.counts.map(String), String(row.total)]);
    const causes = rows(data.causes);
    causes.push([element('td', { class: 'total' }, 'ALL'), ...[...data.all, data.total].map(count => element('td', { class: 'total' }, String(count)))]);
    const tables = [{ header: header('CAUSE'), rows: causes }];
    if (data.ages && data.ages.length) tables.push({ heading: 'Age at death, by species', header: header('AGE'), rows: rows(data.ages) });
    if (data.kills) {
      tables.push(
        { heading: `Who killed whom: ${data.kills} killed, by the species of the dead (rows) and of their killers (columns)`,
          header: header('THE DEAD'), rows: rows(data.whom) },
        { heading: "What the killers were doing, by the killers' species", header: header('ACTIVITY'), rows: rows(data.activities) },
        { heading: `The deadliest killers, ${data.deadliest.length} of ${data.killers}`, header: ['KILLER', 'SPECIES', 'KILLS', 'DOING'],
          rows: data.deadliest.map(killer => [`#${pad3(killer.identifier)}`, killer.species, String(killer.kills),
                                              killer.doing.map(([activity, count]) => `${activity} ${count}`).join(', ')]) });
    }
    showTables('Death report', `Every death in this world up to turn ${data.turn}: ${data.deaths} in all, by cause and species, ` +
               'who killed whom and what the killers were doing, and the deadliest killers.' +
               (data.kills ? '' : ' Nothing has killed anything yet.'), tables);
  } catch (error) {
    say(error.message);
  }
}

async function inspectBrains(identifier) {
  await control('pause');  // the world waits while it is looked at, for everyone viewing it
  try {
    const data = await api(`/api/brain/${identifier}`);
    const rows = data.rows.map(row => {
      const best = Object.entries(row.chances).reduce((most, entry) => entry[1] > most[1] ? entry : most)[0];
      return [element('td', { class: 'situation' }, row.situation), ...data.actions.map(action => {
        const chance = row.chances[action.name];
        if (chance === undefined) return element('td', { class: 'closed' }, '·');
        return element('td', { class: action.name === best ? 'best' : '', style: { background: heat(chance) } }, `${Math.round(chance * 100)}%`);
      })];
    });
    showTable(`Brains of #${pad3(identifier)}, ${data.species}`,
              'Its chance of choosing each action open to it, in each standard situation, with its temperament now. ' +
              'The likeliest is lit; · marks an action not open. The world is paused.',
              ['SITUATION', ...data.actions.map(action => action.short)], rows);
  } catch (error) {
    say(error.message);
  }
}

// ---------------------------------------------------------------------------------------------
// Exporting and the catalog

async function toggleExport() {
  const identifier = app.selectedId;
  if (identifier === null) {
    say('Select a Bitzkey first, then add it to export.');
    return;
  }
  const found = app.exportList.findIndex(entry => entry.identifier === identifier);
  if (found >= 0) {
    app.exportList.splice(found, 1);
    say(`Removed #${pad3(identifier)} from the export list (${app.exportList.length} on it).`);
  } else {
    const records = await api('/api/records', { identifiers: [identifier], living_only: true });
    if (!records.entries.length) {
      say('Only a living Bitzkey can be added to export.');
      return;
    }
    app.exportList.push(records.entries[0]);
    say(`Added #${pad3(identifier)} to the export list (${app.exportList.length} on it).`);
  }
  updateExportButton();
  drawMap();
  drawSidebar();
}

async function openExportDialog() {
  const count = app.exportList.length;
  if (!count) {
    await dialog('Export all selected', ['Nothing has been added to export yet.', 'Select a Bitzkey and press ADD TO EXPORT (or A).'],
                 [['close', 'CLOSE']], 'close');
    return;
  }
  const living = app.frame ? app.exportList.filter(entry => app.frame.living.has(entry.identifier)).length : count;
  const gone = count - living;
  const lines = [`${plural(count)} added to export.`, 'The living export as they are now, with what they have learned since.'];
  if (gone) lines.push(`${gone}${gone !== 1 ? ' have' : ' has'} died; they export as they were when added.`);
  lines.push('Save them to a file in the daemon\'s exports/ (and download it), copy them, or add them to the catalog.');
  const choice = await dialog('Export all selected', lines,
    [['clear', 'CLEAR LIST'], ['cancel', 'CANCEL'], ['catalog', 'CATALOG'], ['copy', 'COPY'], ['save', 'SAVE FILE']], 'cancel');
  if (choice === 'save' || choice === 'copy') {
    const result = await api('/api/export', { list: app.exportList, save: choice === 'save' });
    await deliver(result, choice === 'save');
  } else if (choice === 'catalog') {
    say((await api('/api/catalog/add', { list: app.exportList })).note);
  } else if (choice === 'clear') {
    app.exportList = [];
    updateExportButton();
    drawMap();
    say(`Cleared ${plural(count)} from the export list.`);
  }
}

async function deliver(result, toFile) {
  if (!result.text) {
    say(result.note);
    return;
  }
  if (toFile) {
    download(result.name, `${result.text}\n`);
    say(result.note);
  } else if (await copyText(result.text)) {
    say(result.note);
  }
}

// The Bitzkeys by identifier, or everyone alive if none, copied or saved.
async function exportIdentifiers(identifiers, toFile) {
  try {
    await deliver(await api('/api/export', { identifiers, save: toFile }), toFile);
  } catch (error) {
    say(error.message);
  }
}

async function catalogIdentifiers(identifiers) {
  if (!identifiers.length) {
    say('Select a living Bitzkey first, then add it to the catalog.');
    return;
  }
  try {
    say((await api('/api/catalog/add', { identifiers })).note);
  } catch (error) {
    say(`Couldn't add to the catalog: ${error.message}`);
  }
}

async function copySelected() {
  if (app.selectedId === null) {
    say('Click a Bitzkey first, then press C to copy its genome.');
    return;
  }
  const records = await api('/api/records', { identifiers: [app.selectedId] });
  if (records.text && await copyText(records.text)) say(`Copied #${pad3(app.selectedId)}'s genome and brain to the clipboard.`);
}

async function saveReport() {
  try {
    const result = await api('/api/report', {});
    say(result.note);
    window.open(`/api/reports/${encodeURIComponent(result.name)}`, '_blank');
  } catch (error) {
    say(`Couldn't save the report: ${error.message}`);
  }
}

async function showFiles() {
  const listed = await api('/api/exports');
  const close = () => shade.remove();
  const shade = element('div', { class: 'shade dialog-shade', onclick: event => { if (event.target === shade) close(); } },
    element('div', { class: 'dialog' },
      element('h2', {}, 'Saved exports'),
      listed.files.length ? null : element('p', {}, 'Nothing has been saved yet.'),
      element('div', { class: 'files scroll' }, listed.files.map(file => element('a', { href: `/api/exports/${encodeURIComponent(file.name)}`, download: file.name },
        element('span', {}, file.name), element('span', {}, `${Math.ceil(file.size / 1024)} KB`)))),
      element('div', { class: 'dialog-buttons' }, element('button', { class: 'primary', onclick: close }, 'CLOSE'))));
  document.body.append(shade);
}

// A new world with the Bitzkeys picked, at once: the settings as they were, these alone imported.
async function renew(identifiers) {
  const records = await api('/api/records', { identifiers, living_only: true });
  if (!records.count) {
    say('Pick living Bitzkeys on the graph first, then start a new world with them.');
    return false;
  }
  await copyText(records.text);
  const setup = await api('/api/setup');
  const settings = Object.fromEntries(setup.settings.map(setting => [setting.key, setting.value]));
  settings.import = records.text;
  remember('import', records.text);
  try {
    const result = await api('/api/new_world', { settings, rules: setup.changed });
    applyState(result);
    say(`A new world with ${plural(records.count)}.`);
    await poll(true);
    return true;
  } catch (error) {
    say(error.message);
    return false;
  }
}

// ---------------------------------------------------------------------------------------------
// Keys and buttons

async function confirmRestart() {
  const choice = await dialog('Restart this world?', ['A new world from the same settings replaces this one,', 'for everyone viewing it.'],
                              [['stay', 'CANCEL'], ['restart', 'RESTART']], 'stay');
  if (choice === 'restart') {
    await control('restart');
    poll(true);
  }
}

function graph() {
  if (app.overlay) return;
  app.overlay = openGraph(app, newWorld => {
    app.overlay = null;
    drawMap();
    drawSidebar();
    if (newWorld) setup();
  });
}

function setup() {
  if (app.overlay) return;
  app.overlay = openSetup(app, () => { app.overlay = null; poll(true); });
}

// Look through the catalog, importing and exporting nothing. Over the graph, it returns there.
// Pause, and change the rules this world plays by: applied, they hold from its next turn, and for its restarts.
async function editRules() {
  await control('pause');
  const setup = await api('/api/setup');
  const under = app.overlay;
  app.overlay = { update() {} };
  openRules({
    ruleList: setup.rules, changed: setup.changed, running: true,
    onApply: async values => {
      const result = await api('/api/rules/world', { rules: values });
      if (result.problems.length) return `${result.problems[0]}.`;
      say(result.note);
      showRulesChanged(Object.keys(result.changed).length);
      return null;
    },
    onClose: () => { app.overlay = under; },
  });
}

// The ADVANCED button shows amber while the world plays by changed rules.
function showRulesChanged(count) {
  $('advanced').classList.toggle('any', count > 0);
}

function browseCatalog() {
  const under = app.overlay;
  app.overlay = { update() {} };
  openCatalog({ onDeploy: startDeploying, onClose: () => { app.overlay = under; } });
}

// Deploy mode: the cursor becomes a target, and each click on the map, or each step of a drag, puts DEPLOY_GROUP of
// each catalogued Bitzkey chosen there; a right-click or ESC stops.
const DEPLOY_GROUP = 5;
let deploying = null;  // the chosen entries' places in the catalog, while deploying
let painted = null;    // the cell last painted while the button is held

function startDeploying(indexes) {
  deploying = indexes;
  painted = null;
  map.style.cursor = 'crosshair';
  say(`DEPLOY: click or drag on the map to place ${DEPLOY_GROUP} of ${indexes.length === 1 ? 'it' : `each of the ${indexes.length}`}.  RIGHT-CLICK or ESC  stop`);
}

function stopDeploying() {
  deploying = painted = null;
  map.style.cursor = '';
  say('Deploying stopped.');
}

// The selected Bitzkeys' sights swell to twice their size and back every RETICLE_PULSE_MS, paused or not: while any
// is selected, the map redraws a few times a second to show it.
const RETICLE_PULSE_MS = 2000;
const reticlePulse = () => 1.5 - 0.5 * Math.cos(2 * Math.PI * performance.now() / RETICLE_PULSE_MS);
setInterval(() => {
  if (app.frame && !document.hidden && (app.selectedId !== null || app.selection.size)) drawMap();
}, 66);

function cellAt(x, y) {
  const geometry = board();
  const cellX = Math.floor((x - geometry.x) / geometry.cell), cellY = Math.floor((y - geometry.y) / geometry.cell);
  return cellX >= 0 && cellX < app.frame.width && cellY >= 0 && cellY < app.frame.height ? [cellX, cellY] : null;
}

async function deployAt(cell) {
  painted = cell;
  try {
    say((await api('/api/deploy', { indexes: deploying, x: cell[0], y: cell[1] })).note);
    loadFrame();  // show them at once, even paused
  } catch (error) {
    say(error.message);
  }
}

function toggleInsights() {
  app.showInsights = !app.showInsights;
  $('sidebar-body').scrollTop = 0;
  drawSidebar();
}

document.addEventListener('keydown', event => {
  if (app.overlay || document.querySelector('.dialog-shade')) return;
  if (deploying && event.key === 'Escape') {  // stops deploying, rather than leaving for a new world
    event.preventDefault();
    stopDeploying();
    return;
  }
  if (event.target instanceof HTMLInputElement || event.target instanceof HTMLTextAreaElement || event.target instanceof HTMLSelectElement) return;
  if (event.ctrlKey || event.altKey || event.metaKey) return;
  const state = app.state;
  if (!state) return;
  const key = event.key;
  const handled = () => event.preventDefault();
  if (key === 'F8') { handled(); settings.colourBlindSafe = !settings.colourBlindSafe; drawMap(); }  // colour-blind safe colours
  else if (key === 'F9') {  // larger text: 100, 125, 150, 200%
    handled();
    textSize = (textSize + 1) % TEXT_SIZES.length;
    for (const id of ['details', 'insights', 'sidebar']) {
      const panel = document.getElementById(id);
      if (panel) panel.style.zoom = TEXT_SIZES[textSize];
    }
  }
  else if (key === 'Tab') { handled(); stepSelection(event.shiftKey ? -1 : 1); }
  else if (key === ' ') { handled(); control('toggle'); }
  else if (key === 'ArrowRight') { handled(); control('step'); }
  else if (key === '+' || key === '=') control('speed', { speed: Math.min(state.speed + 1, SPEED_COUNT - 1) });
  else if (key === '-' || key === '_') control('speed', { speed: Math.max(state.speed - 1, 0) });
  else if (key === 'r' || key === 'R') confirmRestart();
  else if (key === 'i' || key === 'I') toggleInsights();
  else if (key === 'b' || key === 'B') saveReport();
  else if (key === 'g' || key === 'G') graph();
  else if (key === 'c' || key === 'C') copySelected();
  else if (key === 'a' || key === 'A') toggleExport();
  else if (key === 'e' || key === 'E') openExportDialog();
  else if (key === 'k' || key === 'K') catalogIdentifiers(app.selectedId !== null ? [app.selectedId] : []);
  else if (key === 'z' || key === 'Z') { mapZoom = 1; mapCentre = null; globeZoom = 1; drawMap(); }
  else if (key === 'h' || key === 'H') toggleHud();
  else if (key === 'Escape') setup();
});

$('play').onclick = () => control('toggle');
$('step').onclick = () => control('step');
$('faster').onclick = () => control('speed', { speed: Math.min(app.state.speed + 1, SPEED_COUNT - 1) });
$('slower').onclick = () => control('speed', { speed: Math.max(app.state.speed - 1, 0) });
$('show-insights').onclick = toggleInsights;
$('show-graph').onclick = graph;
$('save-report').onclick = saveReport;
$('show-files').onclick = showFiles;
$('show-workers').onclick = () => {
  if (app.overlay) return;
  app.overlay = { update() {} };
  openWorkers(() => { app.overlay = null; poll(true); });
};
$('new-world').onclick = setup;
$('export-all').onclick = openExportDialog;
$('open-catalog').onclick = () => { if (!app.overlay) browseCatalog(); };
$('advanced').onclick = () => { if (!app.overlay) editRules(); };
$('save-world').onclick = async () => {
  if (app.overlay || !app.state) return;
  try {
    const note = await saveWorld(app.state.turn);
    if (note) say(note);
  } catch (error) {
    say(error.message);
  }
};
$('message').textContent = HINT;

window.bitzkey = app;  // for looking into from the browser's console
loop();
