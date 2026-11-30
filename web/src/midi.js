// Behringer X-Touch One over Web MIDI (SPECIFICATION.md §8.4), in its Mackie Control mode (MC, the default).
//
// What it sends, and what we use (MIDI channel 1):
//   fader        pitch bend, 14 bit (0 bottom … 16383 top)      → the channel's speed, 0–100 %
//   fader touch  note 0x68 on (velocity 127) / off (0)          → the motor leaves the fader alone while held
//   jog wheel    CC 0x3C, 0x01–0x3F clockwise, 0x41–0x7F counter-clockwise (bit 6 the direction, the rest the ticks)
//   Scrub        note 0x65                                      → jog ⇄ shuttle (its LED lit in shuttle)
//   Play         note 0x5E                                      → play / pause (its LED lit while playing)
//   Stop         note 0x5D                                      → pause
//   ◀◀ / ▶▶      notes 0x5B / 0x5C                              → one second back / forward
// We send back pitch bend (the motor fader follows the speed when nobody holds it) and note on with 127/0 for LEDs.
//
// The wheel steps frames in jog mode. In shuttle mode each tick changes the speed by 5 % (−100 % … 200 %) and
// plays; back through 0 pauses. Web MIDI needs a secure context (https or localhost) and Chrome, Edge or Firefox.
import { reactive } from "vue";

const NOTE = { touch: 0x68, scrub: 0x65, play: 0x5e, stop: 0x5d, rewind: 0x5b, forward: 0x5c };
const JOG_CC = 0x3c;

export const midi = reactive({
  supported: typeof navigator !== "undefined" && "requestMIDIAccess" in navigator,
  secure: typeof window !== "undefined" && window.isSecureContext,
  inputs: [], // [{ id, name }]
  device: "", // the connected input's name
  fader: null, // 0–16383
  touched: false,
  shuttle: false,
  error: "",
});

let handler = () => {};
let access = null;
let input = null;
let output = null;
let faderSent = null;
let releasedAt = 0;
let leds = {};

/** fn(action, value): "jog" (frames), "fader" (speed 0–1), "shuttleStep" (ticks), "playPause", "pause", … */
export function onMidiAction(fn) {
  handler = fn;
}

const STORAGE_KEY = "mxl-replay.midi-input";
function remembered() {
  try {
    return localStorage.getItem(STORAGE_KEY) || "";
  } catch {
    return "";
  }
}
function remember(name) {
  try {
    localStorage.setItem(STORAGE_KEY, name);
  } catch {
    /* private window */
  }
}

function send(bytes) {
  try {
    output?.send(bytes);
  } catch {
    /* the device went away */
  }
}

function led(note, on) {
  if (leds[note] === on) return;
  leds[note] = on;
  send([0x90, note, on ? 0x7f : 0]);
}

function onMessage(event) {
  const [status, a, b] = event.data;
  const type = status & 0xf0;
  if (type === 0xe0 && (status & 0x0f) === 0) {
    const value = (b << 7) | a;
    midi.fader = value;
    // A little dead band at both ends: the bottom pauses, the top is exactly 100 %.
    const speed = value < 200 ? 0 : value > 16183 ? 1 : value / 16383;
    handler("fader", speed);
  } else if (type === 0xb0 && a === JOG_CC) {
    const ticks = (b & 0x40 ? -1 : 1) * (b & 0x3f);
    if (!ticks) return;
    if (midi.shuttle) handler("shuttleStep", ticks);
    else handler("jog", ticks);
  } else if (type === 0x90 || type === 0x80) {
    const down = type === 0x90 && b > 0;
    if (a === NOTE.touch) {
      midi.touched = down;
      if (!down) releasedAt = performance.now();
      return;
    }
    if (!down) return;
    if (a === NOTE.scrub) {
      midi.shuttle = !midi.shuttle;
      led(NOTE.scrub, midi.shuttle);
      handler("shuttleMode", midi.shuttle);
    } else if (a === NOTE.play) handler("playPause");
    else if (a === NOTE.stop) handler("pause");
    else if (a === NOTE.rewind) handler("secondBack");
    else if (a === NOTE.forward) handler("secondForward");
  }
}

/** Moves the motor fader to a speed (0–1) and sets the Play LED, unless the operator holds the fader. */
export function showSpeed(speed, playing) {
  led(NOTE.play, playing);
  // Just let go: the status still has the speed of a request on its way; don't pull the fader back.
  if (!output || midi.touched || performance.now() - releasedAt < 600) return;
  const value = Math.round(Math.max(0, Math.min(1, speed)) * 16383);
  if (faderSent !== null && Math.abs(value - faderSent) < 64) return;
  faderSent = value;
  send([0xe0, value & 0x7f, value >> 7]);
}

function listInputs() {
  midi.inputs = access ? [...access.inputs.values()].map((p) => ({ id: p.id, name: p.name || p.id })) : [];
}

function close() {
  if (input) input.onmidimessage = null;
  input = null;
  output = null;
  midi.device = "";
  midi.fader = null;
  midi.touched = false;
}

/** Uses the input with this id, and the output of the same name for the motor fader and LEDs. */
export function useInput(id) {
  close();
  const port = access?.inputs.get(id);
  if (!port) return;
  input = port;
  input.onmidimessage = onMessage;
  output = [...access.outputs.values()].find((o) => o.name === port.name) || null;
  midi.device = port.name || port.id;
  faderSent = null;
  leds = {};
  led(NOTE.scrub, midi.shuttle);
  remember(midi.device);
}

export function disconnectMidi() {
  close();
  remember("");
}

function pickDefault() {
  if (input && access.inputs.get(input.id)) return;
  if (input) close(); // unplugged
  const want = remembered();
  const ports = [...access.inputs.values()];
  const port = ports.find((p) => want && p.name === want) || ports.find((p) => /x-?touch/i.test(p.name || ""));
  if (port) useInput(port.id);
}

/** Asks for MIDI (the browser may prompt once) and connects an X-Touch, or the input used last time. */
export async function connectMidi() {
  if (!midi.supported) return;
  try {
    access ??= await navigator.requestMIDIAccess({ sysex: false });
    access.onstatechange = () => {
      listInputs();
      pickDefault();
    };
    listInputs();
    pickDefault();
    midi.error = "";
  } catch (e) {
    midi.error = e.message;
  }
}

/** At start: connects again without a prompt when this site was allowed MIDI before. */
export async function restoreMidi() {
  if (!midi.supported || !midi.secure) return;
  try {
    const permission = await navigator.permissions?.query({ name: "midi" });
    if (permission?.state === "granted") await connectMidi();
  } catch {
    /* no permissions API for midi: wait for the button */
  }
}
