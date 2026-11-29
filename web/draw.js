// How a Bitzkey is drawn, as in the window app: an inner dot in its mind word's colour, sized by its
// body, inside a ring in its body word's colour. A dot big enough to hold its species' icon is black,
// with the icon in the dot's colour inside a thin light grey outline.

export const RING_WIDTH = 2;
export const DOT_RADIUS_SMALLEST = 1;
export const DOT_RADIUS_LARGEST = 5;
export const ICON_MIN_RADIUS = 3;
export const TRAIT_MAX = 7;
const CROSS = [225, 55, 55];
const OUTLINE = [190, 190, 190];
const WORLD_GREY = [196, 198, 196];
const ZONE_TINTS = [[150, 85, 55], [110, 170, 90], [255, 255, 255], [170, 210, 250]];
const ZONE_TINT = 0.45;
export const GRASS = [62, 122, 52];
// The sea: its row's temperature tint drawn this far toward deep blue, so the climate's bands show through, and its
// grass, sea grass, in kelp green.
const SEA = [38, 84, 140];
const SEA_TINT = 0.6;
export const SEA_GRASS = [58, 150, 120];
export const NIGHT = 'rgba(10, 16, 40, 0.35)';  // the shadow over the night's half of the map
export const GRID = [140, 146, 142];
export const EXPORTING = [205, 120, 30];
export const SPECIES = ['plant', 'grazer', 'omnivore', 'predator'];
export const TEMPERATURES = ['hot', 'medium', 'cold', 'very cold'];
export const TEMPERATURE_COLOURS = [[238, 160, 110], [175, 192, 172], [140, 185, 230], [200, 225, 250]];
export const MIND_TRAITS = ['aggression', 'libido', 'curiosity', 'fear', 'appetite', 'patience', 'intellect', 'memory', 'resilience', 'moodiness'];
export const SOCIAL_TRAITS = ['sociability', 'empathy', 'tolerance', 'loyalty', 'dominance', 'trust', 'kinship'];
export const BODY_TRAITS = ['species', 'size', 'strength', 'armour', 'weapons', 'speed', 'sight', 'fertility', 'litter', 'carrion'];

// Colour-blind safe colours (F8): genome colours with the red-green differences a deuteranope or protanope loses moved
// into lightness and blue-yellow, where they can be seen (a "daltonize" correction), as the desktop app's.
export const settings = { colourBlindSafe: false };

export function shownColour([r, g, b]) {
  if (!settings.colourBlindSafe) return [r, g, b];
  const seenR = 0.625 * r + 0.375 * g, seenG = 0.7 * r + 0.3 * g, seenB = 0.3 * g + 0.7 * b;  // as a deuteranope sees it
  const lostR = r - seenR, lostG = g - seenG, lostB = b - seenB;
  const clamp = value => Math.round(Math.min(255, Math.max(0, value)));
  return [clamp(r), clamp(g + 0.7 * lostR + lostG), clamp(b + 0.7 * lostR + lostB)];
}

// A share, 0 to 1, as a heatmap cell's shade
export const heat = share => css([30, Math.round(40 + 48 * share), Math.round(40 + 78 * share)]);

export const css = ([r, g, b], alpha = 1) => alpha >= 1 ? `rgb(${r},${g},${b})` : `rgba(${r},${g},${b},${alpha})`;

// Python's round: halves to even.
export function pyRound(value) {
  const floor = Math.floor(value), diff = value - floor;
  if (diff > 0.5) return floor + 1;
  if (diff < 0.5) return floor;
  return floor % 2 === 0 ? floor : floor + 1;
}

// The world's grey tinted for a temperature, part way between two tints while the weather turns.
export function zoneColour(temperature) {
  const top = ZONE_TINTS.length - 1;
  const lower = Math.min(Math.floor(temperature), top), upper = Math.min(lower + 1, top);
  const turned = temperature - lower;
  return [0, 1, 2].map(c => {
    const tint = ZONE_TINTS[lower][c] + (ZONE_TINTS[upper][c] - ZONE_TINTS[lower][c]) * turned;
    return pyRound(WORLD_GREY[c] + (tint - WORLD_GREY[c]) * ZONE_TINT);
  });
}

// The same under the sea.
export function seaColour(temperature) {
  const zone = zoneColour(temperature);
  return zone.map((value, c) => pyRound(value + (SEA[c] - value) * SEA_TINT));
}

export function dotRadius(size, largest = DOT_RADIUS_LARGEST, smallest = DOT_RADIUS_SMALLEST) {
  return pyRound(smallest + (largest - smallest) * size / TRAIT_MAX);
}

// The smallest and largest dots on the map, zoomed with it: the largest body's dot, ring and all,
// fills a cell, and the smallest stays big enough for its icon.
export function mapDotRadii(cell) {
  const largest = Math.max(DOT_RADIUS_LARGEST, pyRound(cell / 2) - RING_WIDTH);
  const smallest = Math.max(ICON_MIN_RADIUS, pyRound(largest * ICON_MIN_RADIUS / DOT_RADIUS_LARGEST));
  return [smallest, largest];
}

function circle(ctx, x, y, radius, colour) {
  ctx.fillStyle = colour;
  ctx.beginPath();
  ctx.arc(x, y, Math.max(0.5, radius), 0, Math.PI * 2);
  ctx.fill();
}

// A species' icon, centred, `half` its half-width: a tree, a leaf, an apple, a drumstick.
export function iconPath(ctx, species, cx, cy, half) {
  const at = (x, y) => [cx + x * half, cy + y * half];
  const polygon = points => {
    ctx.moveTo(...at(...points[0]));
    for (const point of points.slice(1)) ctx.lineTo(...at(...point));
    ctx.closePath();
  };
  const disc = (x, y, r) => {
    const [px, py] = at(x, y);
    ctx.moveTo(px + r * half, py);
    ctx.arc(px, py, Math.max(0.5, r * half), 0, Math.PI * 2);
  };
  const bar = (a, b, width) => {  // a thick line, as a polygon
    const [x1, y1] = at(...a), [x2, y2] = at(...b);
    const length = Math.hypot(x2 - x1, y2 - y1) || 1, w = Math.max(1, width * half) / 2;
    const nx = -(y2 - y1) / length * w, ny = (x2 - x1) / length * w;
    ctx.moveTo(x1 + nx, y1 + ny); ctx.lineTo(x2 + nx, y2 + ny); ctx.lineTo(x2 - nx, y2 - ny); ctx.lineTo(x1 - nx, y1 - ny);
    ctx.closePath();
  };
  ctx.beginPath();
  switch (species) {
    case 0:  // a tree: a canopy over a trunk
      polygon([[0, -1], [0.85, 0.35], [-0.85, 0.35]]);
      ctx.rect(...at(-0.18, 0.3), Math.max(1, 0.36 * half), Math.max(1, 0.7 * half));
      break;
    case 1:  // a leaf on a short stem
      polygon([[-0.65, 0.65], [-0.62, -0.05], [-0.2, -0.58], [0.8, -0.8], [0.58, 0.2], [0.05, 0.62]]);
      bar([-0.6, 0.6], [-0.95, 0.95], 0.18);
      break;
    case 2:  // an apple: two lobes, a stem and a leaf
      disc(-0.28, 0.22, 0.58);
      disc(0.28, 0.22, 0.58);
      bar([0, -0.3], [0.12, -0.9], 0.16);
      polygon([[0.12, -0.7], [0.62, -0.95], [0.4, -0.52]]);
      break;
    default:  // a drumstick: the meat, a bone and its knuckle
      disc(0.25, -0.25, 0.6);
      bar([-0.05, 0.05], [-0.62, 0.62], 0.26);
      disc(-0.8, 0.6, 0.2);
      disc(-0.6, 0.8, 0.2);
  }
}

export function drawIcon(ctx, species, cx, cy, half, colour) {
  iconPath(ctx, species, cx, cy, half);
  ctx.fillStyle = colour;
  ctx.fill('nonzero');
}

// One Bitzkey: `look` holds dot (rgb), ring (rgb), social (rgb, the background behind its icon) and
// species. A dead one is dimmed and crossed in red; with `opacity` below 1, all of it is that faint,
// as a corpse fades.
// A Bitzkey is drawn as a poker chip, as in the window app: its coloured edge CHIP_EDGE of its radius (at least the
// ring's width) with CHIP_INSERTS lighter inserts round it, its face the social background's (or the dot's, too small
// for an icon) carrying the species icon, lit from the top left with a shine and a soft shadow. Each look is drawn
// once, onto a canvas of its own, and kept.
const CHIP_EDGE = 0.32;
const CHIP_INSERTS = 6;
const chips = new Map();  // each look drawn, from the least to the most recently drawn
const LOOKS_KEPT = 20000, LOOK_SHADES = 8;

const scaled = (colour, factor) => colour.map(value => Math.max(0, Math.min(255, Math.round(value * factor))));
const mixed = (from, to, share) => from.map((value, c) => Math.round(value + (to[c] - value) * share));

function drawChip(ctx, look, x, y, radius, ringWidth, alive, light = -1) {
  const outer = radius + ringWidth;
  const edge = Math.max(ringWidth, Math.round(outer * CHIP_EDGE)), face = outer - edge, drop = Math.max(1, outer * 0.14);
  let dot = look.dot, ring = look.ring, outline = OUTLINE, social = look.social || [0, 0, 0];
  if (!alive) [dot, ring, outline, social] = [dot, ring, outline, social].map(c => scaled(c, 1 / 3));
  const icon = radius >= ICON_MIN_RADIUS;
  // Lit from the top left, with its shadow softened at its edge; or from the way the sun lies, the world casting its shadow.
  const way = light < 0 ? -0.75 * Math.PI : light * 2 * Math.PI / LIGHT_WAYS, lightX = Math.cos(way), lightY = Math.sin(way);
  if (light < 0) {
    const shadow = ctx.createRadialGradient(x + drop, y + drop, outer * 0.6, x + drop, y + drop, outer + 1 + outer * 0.35);
    shadow.addColorStop(0, 'rgba(0,0,0,0.38)');
    shadow.addColorStop(1, 'rgba(0,0,0,0)');
    ctx.fillStyle = shadow;
    ctx.beginPath();
    ctx.arc(x + drop, y + drop, outer + 1 + outer * 0.35, 0, Math.PI * 2);
    ctx.fill();
  }
  // The edge, its inserts, the groove and the face.
  circle(ctx, x, y, outer, css(ring));
  if (outer >= 5) {
    ctx.fillStyle = css(mixed(ring, [255, 255, 255], 0.55));
    for (let insert = 0; insert < CHIP_INSERTS; ++insert) {
      const from = -Math.PI + insert * 2 * Math.PI / CHIP_INSERTS, to = from + 0.4 * 2 * Math.PI / CHIP_INSERTS;
      ctx.beginPath();
      ctx.arc(x, y, outer, from, to);
      ctx.arc(x, y, face, to, from, true);
      ctx.closePath();
      ctx.fill();
    }
  }
  circle(ctx, x, y, face, css(icon ? social : dot));
  if (outer >= 5) {
    ctx.strokeStyle = 'rgba(0,0,0,0.3)';
    ctx.lineWidth = 1;
    ctx.beginPath();
    ctx.arc(x, y, face, 0, Math.PI * 2);
    ctx.stroke();
  }
  if (icon) {
    iconPath(ctx, look.species, x, y, face * 0.82);
    ctx.lineJoin = 'round';
    ctx.lineWidth = 2 * Math.max(1, face / 6);
    ctx.strokeStyle = css(outline);
    ctx.stroke();
    ctx.fillStyle = css(dot);
    ctx.fill('nonzero');
  }
  // Light from the top left, and the shine, on the chip alone.
  ctx.save();
  ctx.beginPath();
  ctx.arc(x, y, outer, 0, Math.PI * 2);
  ctx.clip();
  const lit = ctx.createLinearGradient(x + lightX * outer, y + lightY * outer, x - lightX * outer, y - lightY * outer);
  lit.addColorStop(0, 'rgba(255,255,255,0.14)');
  lit.addColorStop(0.5, 'rgba(255,255,255,0)');
  lit.addColorStop(1, 'rgba(0,0,0,0.22)');
  ctx.fillStyle = lit;
  ctx.fillRect(x - outer, y - outer, 2 * outer, 2 * outer);
  const shineX = x + lightX * outer * 0.5, shineY = y + lightY * outer * 0.55, shine = ctx.createRadialGradient(shineX, shineY, 0, shineX, shineY, outer * 0.55);
  shine.addColorStop(0, `rgba(255,255,255,${alive ? 0.42 : 0.15})`);
  shine.addColorStop(1, 'rgba(255,255,255,0)');
  ctx.fillStyle = shine;
  ctx.fillRect(x - outer, y - outer, 2 * outer, 2 * outer);
  ctx.restore();
  if (!alive) {
    ctx.strokeStyle = css(CROSS);
    ctx.lineWidth = Math.max(2, Math.floor(outer / 3));
    ctx.beginPath();
    ctx.moveTo(x - outer, y - outer); ctx.lineTo(x + outer, y + outer);
    ctx.moveTo(x - outer, y + outer); ctx.lineTo(x + outer, y - outer);
    ctx.stroke();
  }
}

export function drawBitzkey(ctx, look, x, y, radius, ringWidth = RING_WIDTH, alive = true, opacity = 1, light = -1) {
  if (opacity <= 0) return;
  look = { ...look, dot: shownColour(look.dot), ring: shownColour(look.ring), social: shownColour(look.social) };
  const scale = window.devicePixelRatio || 1;
  // Each look drawn is kept, up to LOOKS_KEPT, the least recently drawn let go first: its colours to within
  // LOOK_SHADES of each channel, so the nearly alike, as most Bitzkeys are, share one.
  const shades = [look.dot, look.ring, look.social].map((colour) => colour.map((channel) => Math.floor(channel / LOOK_SHADES)).join(','));
  const key = `${shades.join('|')}|${look.species}|${radius}|${ringWidth}|${alive}|${scale}|${light}`;
  let chip = chips.get(key);
  if (chip) chips.delete(key);  // put back below, as the most recently drawn
  else {
    if (chips.size >= LOOKS_KEPT) chips.delete(chips.keys().next().value);
    const outer = radius + ringWidth, reach = Math.ceil(outer + Math.max(1, outer * 0.14) + outer * 0.35 + 3);
    chip = document.createElement('canvas');
    chip.width = chip.height = Math.ceil(2 * reach * scale);
    chip.reach = reach;
    const own = chip.getContext('2d');
    own.scale(scale, scale);
    drawChip(own, look, reach, reach, radius, ringWidth, alive, light);
  }
  chips.set(key, chip);
  ctx.save();
  ctx.globalAlpha *= opacity;
  ctx.drawImage(chip, x - chip.reach, y - chip.reach, 2 * chip.reach, 2 * chip.reach);
  ctx.restore();
}

// Grass as a tuft, or kelp in the sea, and the ground's faint texture, each drawn once for a square's size.
export const TEXTURE_FROM = 6;  // squares this many pixels across or more are textured, and their grass drawn as tufts
export const GROUND_VARIANTS = 4;
const tufts = new Map(), tiles = new Map();

function sprite(size, draw) {
  const scale = window.devicePixelRatio || 1;
  const canvas = document.createElement('canvas');
  canvas.width = canvas.height = Math.max(1, Math.ceil(size * scale));
  const ctx = canvas.getContext('2d');
  ctx.scale(scale, scale);
  ctx.lineCap = 'round';
  draw(ctx);
  return canvas;
}

function strokeLine(ctx, points, colour, width = 1) {
  ctx.strokeStyle = colour;
  ctx.lineWidth = width;
  ctx.beginPath();
  ctx.moveTo(...points[0]);
  for (const point of points.slice(1)) ctx.lineTo(...point);
  ctx.stroke();
}

// A heap of meat or of fruit about (cx, cy), with how many portions it holds once there's room to read it.
export function drawPile(ctx, meat, count, cx, cy, half) {
  const lump = Math.max(1, Math.floor(half * 3 / 5));
  const blob = (x, y, radius, colour) => {
    ctx.fillStyle = colour;
    ctx.beginPath();
    ctx.arc(x, y, radius, 0, Math.PI * 2);
    ctx.fill();
  };
  const dark = meat ? 'rgb(120,34,38)' : 'rgb(176,92,24)', light = meat ? 'rgb(190,62,62)' : 'rgb(230,150,46)';
  blob(cx - lump, cy + lump / 2, lump, dark);
  blob(cx + lump, cy + lump / 2, lump, dark);
  blob(cx, cy - lump / 2, lump, light);
  if (meat) blob(cx, cy - lump / 2, Math.max(1, lump / 2), 'rgb(236,226,205)');  // the bone
  else blob(cx + lump / 2, cy - lump * 1.5, Math.max(1, lump / 3), 'rgb(74,140,60)');  // a leaf
  if (half < 5) return;
  ctx.font = '11px "Segoe UI", sans-serif';
  ctx.textBaseline = 'top';
  ctx.fillStyle = 'black';
  ctx.fillText(String(count), cx + 1, cy + 1);
  ctx.fillStyle = 'white';
  ctx.fillText(String(count), cx, cy);
}

// Stone, bone and wood, small marks along the foot of a square, each with its count once there's room to read it.
export function drawMaterials(ctx, stone, bone, wood, cx, cy, half) {
  const size = Math.max(2, Math.floor(half / 2));
  [[stone, 'rgb(136,138,142)'], [bone, 'rgb(236,226,205)'], [wood, 'rgb(122,80,44)']].forEach(([count, colour], index) => {
    if (!count) return;
    const x = cx + (index - 1) * (size + half / 2) - size / 2, y = cy + half;
    ctx.fillStyle = colour;
    ctx.fillRect(x, y, size, size);
    if (half < 5) return;
    ctx.font = '9px "Segoe UI", sans-serif';
    ctx.textBaseline = 'bottom';
    ctx.fillStyle = 'white';
    ctx.fillText(String(count), x, y);
  });
}

// What a Bitzkey wears and wields: a small shield at its lower left, a small tool at its upper right.
// A leader's mark: a small gold crown above it, and a small star over that for each rank (a chief one, a king six).
export function drawCrown(ctx, x, y, radius, rank = 1) {
  const half = Math.max(3, radius * 0.75), high = Math.max(3, radius * 0.75);
  const foot = y - radius - RING_WIDTH - 1;  // its band just clear of the ring
  // Shaded gold: an outline, the body in a deeper gold, its left lit, a bright band along its foot with a jewel.
  const points = grow => [[x - half - grow, foot + grow], [x + half + grow, foot + grow], [x + half + grow, foot - high - grow],
    [x + half / 2, foot - high / 2 - grow], [x, foot - high - grow], [x - half / 2, foot - high / 2 - grow], [x - half - grow, foot - high - grow]];
  const fill = (corners, colour) => {
    ctx.fillStyle = colour;
    ctx.beginPath();
    corners.forEach(([px, py], index) => (index ? ctx.lineTo(px, py) : ctx.moveTo(px, py)));
    ctx.closePath();
    ctx.fill();
  };
  fill(points(1), 'rgb(92,64,14)');
  fill(points(0), 'rgb(206,152,36)');
  fill([[x - half, foot], [x, foot], [x, foot - high], [x - half / 2, foot - high / 2], [x - half, foot - high]], 'rgb(246,204,82)');  // the lit side
  const band = Math.max(1, high / 4);
  ctx.fillStyle = 'rgb(252,226,128)';
  ctx.fillRect(x - half, foot - band, 2 * half + 1, band + 1);
  for (const [cx, cy, r, colour] of [[x - half, foot - high, half / 5, 'rgb(255,240,170)'], [x, foot - high, half / 5, 'rgb(255,240,170)'],
                                    [x + half, foot - high, half / 5, 'rgb(255,240,170)'], [x, foot - band / 2, half / 4, 'rgb(196,40,52)']]) {
    ctx.fillStyle = colour;  // its points' pearls, and a jewel
    ctx.beginPath();
    ctx.arc(cx, cy, Math.max(1, r), 0, 2 * Math.PI);
    ctx.fill();
  }
  const stars = Math.max(0, Math.min(7, rank)), outer = Math.max(2, radius / 3), inner = Math.max(1, outer * 0.4);
  const cy = foot - high - outer - 2, step = 2 * outer + Math.max(1, outer / 2);
  ctx.fillStyle = 'rgb(250, 228, 140)';
  for (let star = 0; star < stars; ++star) {
    const cx = x + (2 * star - (stars - 1)) * step / 2;
    ctx.beginPath();
    for (let point = 0; point < 10; ++point) {  // its ten points, out and in by turns, the first straight up
      const angle = -Math.PI / 2 + point * Math.PI / 5, reach = point % 2 ? inner : outer;
      ctx[point ? 'lineTo' : 'moveTo'](cx + reach * Math.cos(angle), cy + reach * Math.sin(angle));
    }
    ctx.closePath();
    ctx.fill();
  }
}

export function drawGear(ctx, wields, wears, x, y, radius) {
  const size = Math.max(2, radius * 0.6);
  if (wears) {  // a shield: flat across the top, narrowing to a point below
    const cx = x - radius, cy = y + radius * 0.6;
    ctx.fillStyle = wears === 1 ? 'rgb(236,226,205)' : 'rgb(122,80,44)';
    ctx.beginPath();
    ctx.moveTo(cx - size, cy - size);
    ctx.lineTo(cx + size, cy - size);
    ctx.lineTo(cx + size, cy);
    ctx.lineTo(cx, cy + size);
    ctx.lineTo(cx - size, cy);
    ctx.closePath();
    ctx.fill();
  }
  if (!wields) return;
  const cx = x + radius, cy = y + radius * 0.6;  // at its lower right, the upper right its herd's flag's
  const colour = wields === 2 ? 'rgb(122,80,44)' : wields === 1 ? 'rgb(236,226,205)' : 'rgb(136,138,142)';
  // A point along the tool's handle, from its foot (-1) to its tip (1), and across it.
  const at = (along, across) => [cx + (along + across) * size, cy + (across - along) * size];
  const fill = (...points) => {
    ctx.beginPath();
    points.forEach(([px, py], index) => (index ? ctx.lineTo(px, py) : ctx.moveTo(px, py)));
    ctx.closePath();
    ctx.fill();
  };
  ctx.fillStyle = colour;
  ctx.strokeStyle = colour;
  if (wields === 4) {  // a stone carried: a pebble
    ctx.beginPath();
    ctx.arc(cx, cy, Math.max(2, size * 2 / 3), 0, 2 * Math.PI);
    ctx.fill();
  } else if (wields === 2) {  // a club: thin at the grip, heavy at the head
    fill(at(-1, 0.12), at(1, 0.4), at(1, -0.4), at(-1, -0.12));
    ctx.beginPath();
    ctx.arc(...at(1, 0), Math.max(2, size * 3 / 5), 0, 2 * Math.PI);
    ctx.fill();
  } else {  // an axe, of bone or stone: a handle, and a blade at its tip
    ctx.lineWidth = Math.max(1, size / 2);
    ctx.beginPath();
    ctx.moveTo(...at(-1, 0));
    ctx.lineTo(...at(0.9, 0));
    ctx.stroke();
    fill(at(0.45, 0), at(1, 0), at(1.15, -0.75), at(0.3, -0.75));  // the blade flares from the haft
  }
}

export function grassTuft(size, sea) {
  const key = `${size}|${sea}|${window.devicePixelRatio || 1}`;
  if (!tufts.has(key)) {
    tufts.set(key, sprite(size, ctx => {
      const baseX = size * 0.5, baseY = size * 0.8, tall = size * 0.55, thick = Math.max(1, size / 12);
      if (sea) {  // kelp: a few swaying strands, darker ones behind a light one
        for (let strand = 0; strand < 3; ++strand) {
          const x0 = baseX + (strand - 1) * size * 0.16, points = [[x0, baseY]];
          for (let step = 1; step <= 8; ++step) {
            const t = step / 8;
            points.push([x0 + Math.sin(t * 5.5 + strand) * size * 0.08, baseY - t * tall * (strand === 1 ? 1 : 0.8)]);
          }
          strokeLine(ctx, points, css(strand === 1 ? SEA_GRASS : scaled(SEA_GRASS, 0.7)), thick);
        }
      } else {  // blades fanning from a clump, dark beneath and light at their tips
        const lean = [-0.55, -0.25, 0, 0.3, 0.6], share = [0.7, 0.95, 1, 0.85, 0.65];
        lean.forEach((tilt, blade) => {
          const tip = [baseX + tilt * size * 0.42, baseY - tall * share[blade]];
          const mid = [baseX + tilt * size * 0.12, baseY - tall * share[blade] * 0.55];
          strokeLine(ctx, [[baseX + (blade - 2) * thick * 0.6, baseY], mid], css(scaled(GRASS, 0.75)), thick * 1.3);
          strokeLine(ctx, [mid, tip], css(mixed(GRASS, [170, 220, 120], 0.45)), thick);
        });
      }
    }));
  }
  return tufts.get(key);
}

// The ground's texture: 'sand', 'meadow', 'snow' or 'ice' by a zone's usual temperature (hot to very cold), or 'sea'.
export const GROUNDS = ['sand', 'meadow', 'snow', 'ice'];

export function groundTile(ground, size, variant) {
  const key = `${ground}|${size}|${variant}|${window.devicePixelRatio || 1}`;
  if (!tiles.has(key)) {
    let state = (Math.imul(2654435761, variant * 7 + GROUNDS.concat('sea').indexOf(ground) * 131 + 1) >>> 0) || 1;
    const next = () => {  // the same texture every time
      state ^= state << 13; state >>>= 0;
      state ^= state >>> 17;
      state ^= state << 5; state >>>= 0;
      return (state & 0xFFFFFF) / 0x1000000;
    };
    const speck = (ctx, colour) => ctx.fillRect(Math.floor(next() * size), Math.floor(next() * size), 1, 1, ctx.fillStyle = colour);
    tiles.set(key, sprite(size, ctx => {
      const s = size;
      if (ground === 'sand') {  // ripples drifted by the wind, and grit
        for (let ripple = 0; ripple < 2; ++ripple) {
          const y0 = s * (0.3 + 0.4 * ripple + 0.1 * next()), x0 = s * 0.1 * next(), points = [[x0, y0]];
          for (let step = 1; step <= 6; ++step) points.push([x0 + step * s * 0.13, y0 + Math.sin(step * 1.1 + ripple) * s * 0.05]);
          strokeLine(ctx, points, 'rgba(255,240,205,0.3)');
        }
        for (let grit = 0; grit < 4; ++grit) { ctx.fillStyle = 'rgba(110,75,40,0.3)'; ctx.fillRect(Math.floor(next() * s), Math.floor(next() * s), 1, 1); }
      } else if (ground === 'meadow') {  // short darker strokes, and pale flecks
        for (let mark = 0; mark < 4; ++mark) {
          const x0 = next() * s, y0 = next() * s;
          strokeLine(ctx, [[x0, y0], [x0 + (next() - 0.5) * s * 0.12, y0 - s * 0.12]], 'rgba(45,85,35,0.3)');
        }
        for (let fleck = 0; fleck < 3; ++fleck) { ctx.fillStyle = 'rgba(215,235,160,0.3)'; ctx.fillRect(Math.floor(next() * s), Math.floor(next() * s), 1, 1); }
      } else if (ground === 'snow') {  // a drift's blue shadow, and sparkle
        const x0 = s * (0.1 + 0.3 * next()), y0 = s * (0.4 + 0.4 * next());
        strokeLine(ctx, [[x0, y0], [x0 + s * 0.5, y0 - s * 0.08]], 'rgba(150,175,210,0.35)', Math.max(1, s / 10));
        for (let flake = 0; flake < 6; ++flake) {
          ctx.fillStyle = flake % 2 ? 'rgba(255,255,255,0.6)' : 'rgba(160,190,225,0.6)';
          ctx.fillRect(Math.floor(next() * s), Math.floor(next() * s), 1, 1);
        }
      } else if (ground === 'ice') {  // cracks across the ice, and a glint
        const points = [[next() * s, next() * s]];
        for (let step = 0; step < 3; ++step) {
          const [px, py] = points[points.length - 1];
          points.push([px + (next() - 0.4) * s * 0.4, py + (next() - 0.4) * s * 0.4]);
        }
        strokeLine(ctx, points, 'rgba(245,252,255,0.4)');
        const gx = Math.floor(next() * s), gy = Math.floor(next() * s);
        ctx.fillStyle = 'rgba(255,255,255,0.35)';
        ctx.fillRect(gx - 1, gy, 3, 1);
        ctx.fillRect(gx, gy - 1, 1, 3);
        ctx.fillStyle = 'rgba(255,255,255,0.8)';
        ctx.fillRect(gx, gy, 1, 1);
      } else {  // wave crests, light over the deep
        const crests = 1 + Math.floor(next() * 2);
        for (let crest = 0; crest < crests; ++crest) {
          const cx = s * (0.2 + 0.6 * next()), cy = s * (0.25 + 0.5 * next()), span = s * 0.22, points = [];
          for (let step = 0; step <= 6; ++step) points.push([cx - span + 2 * span * step / 6, cy - Math.sin(step / 6 * Math.PI) * s * 0.08]);
          strokeLine(ctx, points, 'rgba(225,238,255,0.33)');
        }
      }
    }));
  }
  return tiles.get(key);
}

// The ring round a selected Bitzkey, like a target's sights: white inside black, with four pips.
export function drawReticle(ctx, x, y, radius) {
  ctx.save();
  ctx.lineWidth = 2;
  ctx.strokeStyle = '#000';
  ctx.beginPath(); ctx.arc(x, y, radius + 2, 0, Math.PI * 2); ctx.stroke();
  ctx.strokeStyle = '#fff';
  ctx.beginPath(); ctx.arc(x, y, radius, 0, Math.PI * 2); ctx.stroke();
  const reach = radius + 2, length = Math.max(3, Math.floor(radius / 2));
  for (const [width, colour] of [[4, '#000'], [2, '#fff']]) {
    ctx.lineWidth = width;
    ctx.strokeStyle = colour;
    ctx.beginPath();
    for (const [dx, dy] of [[0, -1], [1, 0], [0, 1], [-1, 0]]) {
      ctx.moveTo(x + dx * reach, y + dy * reach);
      ctx.lineTo(x + dx * (reach + length), y + dy * (reach + length));
    }
    ctx.stroke();
  }
  ctx.restore();
}

// A small canvas holding one Bitzkey, for cards and panels; sized for the device's pixels.
export function bitzkeyCanvas(look, radius, ringWidth = RING_WIDTH, alive = true) {
  const canvas = document.createElement('canvas');
  const side = 2 * (radius + ringWidth + 2);
  const scale = window.devicePixelRatio || 1;
  canvas.width = Math.ceil(side * scale);
  canvas.height = Math.ceil(side * scale);
  canvas.style.width = `${side}px`;
  canvas.style.height = `${side}px`;
  const ctx = canvas.getContext('2d');
  ctx.scale(scale, scale);
  drawBitzkey(ctx, look, side / 2, side / 2, radius, ringWidth, alive);
  return canvas;
}

// A Bitzkey as it looks on the map, on a canvas of its own with room around it: its gear, and a leader's crown and stars.
export function portraitCanvas(look, radius, ringWidth = RING_WIDTH, alive = true,
                               { wields = 0, wears = 0, rank = 0, hide = 0, herd = null, leader = null, wagon = false, stars = true } = {}) {
  const canvas = document.createElement('canvas');
  const side = 2 * Math.ceil(radius * 2.4 + ringWidth + 2) + (wagon ? 2 * Math.ceil(radius + ringWidth) : 0);
  const scale = window.devicePixelRatio || 1;
  canvas.width = Math.ceil(side * scale);
  canvas.height = Math.ceil(side * scale);
  canvas.style.width = `${side}px`;
  canvas.style.height = `${side}px`;
  const ctx = canvas.getContext('2d');
  ctx.scale(scale, scale);
  const cx = wagon ? Math.ceil(radius * 2.4 + ringWidth + 2) : side / 2, cy = side / 2 + radius * 0.6;  // lower, leaving room above for its crown
  const reach = radius + ringWidth;
  drawBitzkey(ctx, look, cx, cy, radius, ringWidth, alive);
  canvas.spots = look.species ? drawMarks(ctx, cx, cy, reach, { hide, herd: alive ? herd : null, leader: alive ? leader : null }) : {};
  drawGear(ctx, wields, wears, cx, cy, radius);
  if (alive && rank > 0) drawCrown(ctx, cx, cy, radius, stars ? rank : 0);  // no stars where its title is written beside it
  if (wagon) drawWagon(ctx, cx + reach + Math.max(8, reach * 0.75), cy + reach / 2, Math.max(10, reach));
  return canvas;
}

export function iconCanvas(species, half, colour) {
  const canvas = document.createElement('canvas');
  const side = Math.ceil(2 * half + 4), scale = window.devicePixelRatio || 1;
  canvas.width = Math.ceil(side * scale);
  canvas.height = Math.ceil(side * scale);
  canvas.style.width = `${side}px`;
  canvas.style.height = `${side}px`;
  const ctx = canvas.getContext('2d');
  ctx.scale(scale, scale);
  drawIcon(ctx, species, side / 2, side / 2, half, colour);
  return canvas;
}

// Marks drawn about a Bitzkey, as the desktop draws them: the hide it wears below it, its herd's flag at its upper
// right, the one it follows small at its upper left, and a wagon beside the panel's portrait. A dot on the map this big
// shows its flag and leader.
export const MAP_MARKS_RADIUS = 6;
const DARK_EDGE = 'rgb(24,30,30)';
const PELTS = [[0, 0, 0], [201, 176, 128], [139, 98, 62], [118, 120, 128]];  // by the species a hide came from

function shape(ctx, points, colour) {
  ctx.fillStyle = colour;
  ctx.beginPath();
  points.forEach(([px, py], index) => (index ? ctx.lineTo(px, py) : ctx.moveTo(px, py)));
  ctx.closePath();
  ctx.fill();
}

export function drawHide(ctx, hide, x, y, radius) {
  if (!hide) return;
  const pelt = PELTS[Math.max(1, Math.min(3, hide))], edge = pelt.map(channel => Math.round(channel * 0.6));
  const w = Math.max(3, radius / 2), h = Math.max(2, radius * 3 / 8), cy = y + radius + h / 3;
  const outline = grow => [[x - w / 2 - grow, cy - h - grow], [x - w / 4, cy - h / 2], [x + w / 4, cy - h / 2], [x + w / 2 + grow, cy - h - grow],
    [x + w / 2 - w / 6, cy], [x + w / 2 + grow, cy + h + grow], [x + w / 4, cy + h / 2], [x - w / 4, cy + h / 2], [x - w / 2 - grow, cy + h + grow],
    [x - w / 2 + w / 6, cy]];
  shape(ctx, outline(1), css(edge));
  shape(ctx, outline(0), css(pelt));
  if (hide === 3) {  // a predator's, striped
    ctx.strokeStyle = css(edge);
    ctx.lineWidth = Math.max(1, w / 10);
    for (const dx of [-w / 4, 0, w / 4]) {
      ctx.beginPath();
      ctx.moveTo(x + dx, cy - h / 2);
      ctx.lineTo(x + dx, cy + h / 2);
      ctx.stroke();
    }
  }
}

export function flagBox(x, y, radius) {
  const size = Math.max(4, radius * 0.6);
  return { x: x + radius - size / 4, y: y - radius - size, w: size * 1.5, h: size * 1.5 };
}

export function drawFlag(ctx, colour, x, y, radius) {
  const box = flagBox(x, y, radius), pole = box.x + 1, top = box.y, foot = box.y + box.h, size = box.h * 2 / 3;
  ctx.lineCap = 'butt';
  for (const [stroke, width] of [[DARK_EDGE, Math.max(2, size / 4)], ['rgb(222,214,196)', Math.max(1, size / 8)]]) {
    ctx.strokeStyle = stroke;
    ctx.lineWidth = width;
    ctx.beginPath();
    ctx.moveTo(pole, top);
    ctx.lineTo(pole, foot);
    ctx.stroke();
  }
  shape(ctx, [[pole - 1, top - 1], [pole + size + 2, top + size / 3], [pole - 1, top + size * 2 / 3 + 1]], DARK_EDGE);
  shape(ctx, [[pole, top], [pole + size, top + size / 3], [pole, top + size * 2 / 3]], css(colour));
  shape(ctx, [[pole, top], [pole + size, top + size / 3], [pole, top + size / 3]], css(colour.map(channel => Math.round(channel + (255 - channel) * 0.3))));
}

export function drawWagon(ctx, x, y, size) {
  const w = Math.max(8, size), h = Math.max(4, size * 0.4), left = x - w / 2, top = y - h / 2 - size / 8, r = Math.max(2, size / 5);
  ctx.fillStyle = DARK_EDGE;
  ctx.fillRect(left - 1, top - 1, w + 2, h + 2);
  ctx.fillStyle = 'rgb(150,104,62)';
  ctx.fillRect(left, top, w, h);
  ctx.strokeStyle = 'rgb(96,64,38)';
  ctx.lineWidth = 1;
  for (const plank of [1, 2]) {
    ctx.beginPath();
    ctx.moveTo(left + 1, top + plank * h / 3);
    ctx.lineTo(left + w - 2, top + plank * h / 3);
    ctx.stroke();
  }
  for (const wx of [left + w / 4, left + w * 3 / 4]) {
    for (const [colour, reach] of [[DARK_EDGE, r + 1], ['rgb(70,54,40)', r], ['rgb(196,176,140)', Math.max(1, r / 3)]]) {
      ctx.fillStyle = colour;
      ctx.beginPath();
      ctx.arc(wx, top + h + r / 2, reach, 0, 2 * Math.PI);
      ctx.fill();
    }
  }
  ctx.lineWidth = Math.max(1, size / 10);
  ctx.beginPath();
  ctx.moveTo(left + w, top + h / 2);
  ctx.lineTo(left + w + size / 3, top + h / 2 - size / 6);
  ctx.stroke();
}

// The marks about one drawn at (x, y): its hide, its herd's flag and the one it follows; returns where the flag and the
// leader were drawn, to click.
export function drawMarks(ctx, x, y, reach, { hide = 0, herd = null, leader = null } = {}) {
  const spots = {};
  drawHide(ctx, hide, x, y, reach);
  if (herd) {
    drawFlag(ctx, herd, x, y, reach);
    spots.flag = flagBox(x, y, reach);
  }
  if (leader) {  // the one it follows, small, at its upper left
    const small = Math.max(3, reach * 0.4), lx = x - reach + small / 2, ly = y - reach + small / 2;
    drawBitzkey(ctx, leader, lx, ly, small, Math.max(1, small / 3), true);
    spots.leader = { x: lx - small - 2, y: ly - small - 2, w: 2 * small + 4, h: 2 * small + 4 };
  }
  return spots;
}

// Where each of a square's Bitzkeys goes, as offsets from its centre, for their reaches (dot and ring) largest first:
// the largest at the centre, the rest in rings round it by size, `gap` pixels apart, so none covers another. Rings
// spill past the square when it is crowded.
export function ringPlaces(reaches, gap = 1) {
  const places = reaches.map(() => [0, 0]);
  const width = (index, radius) => 2 * Math.asin(Math.min(1, (reaches[index] + gap / 2) / radius));
  let next = 1, inner = reaches.length ? reaches[0] : 0;
  while (next < reaches.length) {
    const radius = inner + gap + reaches[next];
    let used = 0, end = next;
    while (end < reaches.length) {
      const need = width(end, radius);
      if (end > next && used + need > 2 * Math.PI + 1e-9) break;
      used += need;
      ++end;
    }
    const spare = Math.max(0, 2 * Math.PI - used) / (end - next);
    let at = -Math.PI / 2;  // from the top, clockwise
    for (let index = next; index < end; ++index) {
      const need = width(index, radius), middle = at + need / 2;
      places[index] = [radius * Math.cos(middle), radius * Math.sin(middle)];
      at += need + spare;
    }
    inner = radius + reaches[next];
    next = end;
  }
  return places;
}

// Terrain standing on the globe, close up: a rock for a ridge, a bush for a thicket, `size` across, its foot at (cx, cy + size / 2).
export function drawRock(ctx, cx, cy, size, variant) {
  const lean = (variant % 3 - 1) * 0.06;
  const shape = (points, colour) => {
    ctx.fillStyle = colour;
    ctx.beginPath();
    points.forEach(([x, y], index) => ctx[index ? 'lineTo' : 'moveTo'](cx + (x + lean * (0.5 - y)) * size, cy + y * size));
    ctx.closePath();
    ctx.fill();
  };
  shape([[-0.48, 0.5], [-0.34, 0.02], [-0.06, -0.38], [0.22, -0.2], [0.42, 0.12], [0.48, 0.5]], 'rgb(112,102,92)');
  shape([[-0.34, 0.02], [-0.06, -0.38], [0, 0.1], [-0.3, 0.42]], 'rgb(168,156,140)');  // its lit face
  shape([[0.22, -0.2], [0.42, 0.12], [0.48, 0.5], [0.2, 0.5]], 'rgb(78,70,64)');  // its shaded face
}

export function drawBush(ctx, cx, cy, size, variant) {
  const shift = (variant % 3 - 1) * 0.05;
  const ball = (x, y, r, colour) => {
    ctx.fillStyle = colour;
    ctx.beginPath();
    ctx.arc(cx + (x + shift) * size, cy + y * size, Math.max(1, r * size), 0, Math.PI * 2);
    ctx.fill();
  };
  ball(-0.22, 0.22, 0.26, 'rgb(30,74,36)');
  ball(0.22, 0.24, 0.25, 'rgb(30,74,36)');
  ball(0, -0.02, 0.32, 'rgb(40,96,44)');
  ball(-0.1, -0.12, 0.14, 'rgb(74,132,66)');  // lit from the upper left
}

// `light` in drawBitzkey, 0 to LIGHT_WAYS - 1, is the way the sun lies on the screen, clockwise from the east; -1, as
// in portraits, lights it from the top left with a soft shadow painted below.
export const LIGHT_WAYS = 8;
export function lightWay(screenX, screenY) {
  if (!screenX && !screenY) return -1;
  const way = Math.round(Math.atan2(screenY, screenX) / (2 * Math.PI) * LIGHT_WAYS);
  return ((way % LIGHT_WAYS) + LIGHT_WAYS) % LIGHT_WAYS;
}

// The sun, as the desktop version has it: over the middle of the day's half of the map, gliding west a day's width
// each day length of turns (`turn` may fall between turns), over the equator in the mild seasons, south of it in the
// northern winter and north in the southern, up to SUN_TILT. Its way in the globe's frame: x east at the map's middle
// column, y toward the north pole, z out of the map's middle.
export const SUN_TILT = 23.4 * Math.PI / 180, SHADOW_LONGEST = 4;
export function sunAt(turn, width, dayLength, yearLength) {
  if (width <= 0 || dayLength <= 0) return { x: 0, y: 0, z: 1 };
  let noon = (-(turn % dayLength) * width / dayLength + 0.75 * width) % width;
  if (noon < 0) noon += width;
  const phase = yearLength > 0 ? (turn % yearLength) / yearLength : 0.125;
  const tilt = -SUN_TILT * Math.sin(2 * Math.PI * (phase - 0.125)), longitude = (noon / width - 0.5) * 2 * Math.PI;
  return { x: Math.cos(tilt) * Math.sin(longitude), y: Math.sin(tilt), z: Math.cos(tilt) * Math.cos(longitude) };
}
// The sun seen from a point of the map (in squares): the sine of its height, and its way along the ground east and north.
export function sunLight(sun, mapX, mapY, width, height) {
  const latitude = (0.5 - mapY / height) * Math.PI, longitude = (mapX / width - 0.5) * 2 * Math.PI;
  const sinLat = Math.sin(latitude), cosLat = Math.cos(latitude), sinLong = Math.sin(longitude), cosLong = Math.cos(longitude);
  return {
    rise: sun.x * cosLat * sinLong + sun.y * sinLat + sun.z * cosLat * cosLong,
    east: sun.x * cosLong - sun.z * sinLong,
    north: -sun.x * sinLat * sinLong + sun.y * cosLat - sun.z * sinLat * cosLong,
  };
}
export function daylight(rise) {  // 0 by night to 1 by day, through the twilight
  const t = Math.max(0, Math.min(1, (rise + 0.1) / 0.22));
  return t * t * (3 - 2 * t);
}
export const twilight = rise => Math.max(0, Math.min(1, 1 - Math.abs(rise - 0.02) / 0.14));  // the glow of dawn and dusk
export function shadowLength(light) {  // how long a shadow falls for each unit of height
  if (light.rise <= 0.02) return 0;
  return Math.min(SHADOW_LONGEST, Math.hypot(light.east, light.north) / light.rise);
}
