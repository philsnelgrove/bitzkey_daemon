// The sound of a button pressed: a quarter-second click and beep, made here rather than fetched, as the desktop
// app's. Any button on the page pressed with the left button plays it.

const LENGTH = 0.25;  // seconds
const PITCH = 1600;   // the beep's, in hertz

let context = null;
let sound = null;

// A click, a few milliseconds of a sharp falling edge with a little noise, under a beep that sounds at once and dies
// away, the whole fading to nothing by its end so it doesn't pop.
function clickSound(rate) {
  const samples = new Float32Array(Math.floor(LENGTH * rate));
  let noise = 0x9E3779B9;
  for (let index = 0; index < samples.length; index++) {
    const time = index / rate;
    noise = (Math.imul(noise, 1664525) + 1013904223) >>> 0;
    const hiss = (noise >>> 8) / (1 << 24) * 2 - 1;
    const click = Math.exp(-time / 0.0015) * (0.7 + 0.3 * hiss);
    const beep = Math.min(1, time / 0.002) * Math.exp(-time / 0.045) * Math.sin(2 * Math.PI * PITCH * time);
    const fade = Math.min(1, (LENGTH - time) / 0.02);
    samples[index] = 0.3 * (0.6 * click + beep) * fade;
  }
  return samples;
}

document.addEventListener('pointerdown', event => {
  if (event.button !== 0 || !event.target.closest || !event.target.closest('button')) return;
  try {
    if (!context) {  // a browser lets a page make sound only once it has been touched
      context = new AudioContext();
      const samples = clickSound(context.sampleRate);
      sound = context.createBuffer(1, samples.length, context.sampleRate);
      sound.copyToChannel(samples, 0);
    }
    const source = context.createBufferSource();
    source.buffer = sound;
    source.connect(context.destination);
    source.start();
  } catch {
    // no sound to be had: buttons are silent
  }
}, true);

// The disasters' sounds, as the desktop app's: a tremor's low rumble, and the crash of rocks as a crevasse opens or
// the land closes. Heard only once the page has been touched, as a browser asks.
export function quakeSound(kind, rate) {
  const rumble = kind === 'rumble', length = rumble ? 4.0 : 2.5;
  const samples = new Float32Array(Math.floor(length * rate));
  let noise = (0x7F4A7C15 + (rumble ? 0 : 1)) >>> 0;
  const hiss = () => {
    noise = (Math.imul(noise, 1664525) + 1013904223) >>> 0;
    return (noise >>> 8) / (1 << 24) * 2 - 1;
  };
  let low = 0, lower = 0, phase = 0, peak = 0;
  const cracks = [];
  if (!rumble) {
    for (let time = 0; time < length - 0.3;) {
      cracks.push([Math.floor(time * rate), 0.3 + 0.7 * Math.abs(hiss())]);
      time += 0.01 + 0.12 * Math.abs(hiss()) * (0.4 + time / length);
    }
  }
  for (let index = 0; index < samples.length; index++) {
    const time = index / rate, share = time / length;
    let value = 0;
    if (rumble) {
      low += (hiss() - low) * (60 / rate);
      lower += (low - lower) * (90 / rate);
      phase += 2 * Math.PI * 38 * (1 + 0.08 * Math.sin(2 * Math.PI * 0.7 * time)) / rate;
      const swell = Math.min(1, time / 0.8) * Math.pow(1 - share, 1.5) * (0.75 + 0.25 * Math.sin(2 * Math.PI * 2.3 * time));
      value = swell * (40 * lower + 0.35 * Math.sin(phase));
    } else {
      const grit = hiss();
      for (const [start, size] of cracks) {
        if (index < start) break;
        const since = (index - start) / rate;
        if (since > 0.25) continue;
        value += size * Math.exp(-since / (0.01 + 0.04 * size)) * grit;
      }
      low += (value - low) * (2500 / rate);
      phase += 2 * Math.PI * 55 / rate;
      value = low + 0.5 * Math.exp(-time / 0.4) * Math.sin(phase) * Math.min(1, time / 0.01);
    }
    samples[index] = value * Math.max(0, Math.min(1, time / 0.01, (length - time) / 0.05));
    peak = Math.max(peak, Math.abs(value));
  }
  if (peak > 0) for (let index = 0; index < samples.length; index++) samples[index] *= 0.7 / peak;
  return samples;
}

const quakes = {};
export function quakeHeard(kind) {
  if (!context) return;
  try {
    if (!quakes[kind]) {
      const samples = quakeSound(kind, context.sampleRate);
      quakes[kind] = context.createBuffer(1, samples.length, context.sampleRate);
      quakes[kind].copyToChannel(samples, 0);
    }
    const source = context.createBufferSource();
    source.buffer = quakes[kind];
    source.connect(context.destination);
    source.start();
  } catch {
    // no sound to be had
  }
}
