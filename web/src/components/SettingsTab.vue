<script setup>
// Settings: the channel modes and play on red light (SPECIFICATION.md §8.2, §8.8), configuration
// export/import as one JSON document (§8.5), the keyboard map and the jog/shuttle controllers (§8.4).
import { computed, onMounted, onUnmounted, ref } from "vue";
import Segmented from "./Segmented.vue";
import { api, AUDIO_MODES, MOTION_MODES } from "../api.js";
import { ACTIONS, comboOf, keyLabel, keymap, resetKeys, setKey } from "../keys.js";
import { BUTTON_LAYOUTS, connectHid, disconnectHid, hid, SHUTTLE_SPEEDS } from "../hid.js";
import { connectMidi, disconnectMidi, midi, useInput } from "../midi.js";
import { act, channelPost, channels, refreshLists, refreshStatus, setMode, state } from "../store.js";

// Channel modes (the same calls the LSM screen made): they apply at once and are not kept over a restart.
const motionOptions = computed(() =>
  MOTION_MODES.map((m) => ({ ...m, disabled: m.value === "interpolate" && !state.status?.gpu, title: m.value === "interpolate" && !state.status?.gpu ? "needs a GPU: the channel blends instead" : "" })),
);
const tcOptions = [
  { value: "source", label: "Source", title: "the recording time of the frame shown" },
  { value: "output", label: "Output", title: "the time of day of the output" },
];
// Play on red light is kept in the state directory (CH<n>_PLAY_ON_TALLY): reload the export.
async function setPlayOnTally(channel, enable) {
  await channelPost("play-on-tally", { enable }, channel);
  loadExport();
}
// The idle playlist (CH<n>_IDLE_PLAYLIST, kept in the state directory) plays looped whenever the channel stops or
// its clip or playlist ends; set on an idle channel it plays at once, on a busy one it waits for that.
async function setIdlePlaylist(channel, playlist) {
  await channelPost("idle-playlist", { playlist }, channel);
  loadExport();
}
const tallyText = (c) => ["off", "red", "green", "amber"][c.tally] || "off";

const exported = ref(null);
const exportText = computed(() => (exported.value ? JSON.stringify(exported.value, null, 2) : ""));
const copied = ref("");
async function loadExport() {
  const doc = await act(() => api.get("/api/v1/config/export"));
  if (doc) exported.value = doc;
}
function download() {
  const blob = new Blob([exportText.value + "\n"], { type: "application/json" });
  const a = document.createElement("a");
  a.href = URL.createObjectURL(blob);
  a.download = `mxl-replay-${exported.value?.settings?.NMOS_SEED || "config"}.json`;
  a.click();
  URL.revokeObjectURL(a.href);
}
async function copy() {
  try {
    await navigator.clipboard.writeText(exportText.value);
    copied.value = "Copied.";
  } catch {
    copied.value = "The browser does not allow copying here: select the text and copy it.";
  }
}

const importText = ref("");
const importMessage = ref("");
const importOk = ref(false);
function onFile(event) {
  event.target.files?.[0]?.text().then((t) => (importText.value = t));
}
async function doImport() {
  importMessage.value = "";
  try {
    JSON.parse(importText.value);
  } catch (e) {
    importOk.value = false;
    importMessage.value = `Not JSON: ${e.message}`;
    return;
  }
  try {
    const result = await api.post("/api/v1/config/import", importText.value);
    importOk.value = true;
    importMessage.value = result.restart_required
      ? "Imported. Some settings need a restart of the replay (ports, format, counts, seed or domain)."
      : "Imported. Labels and modes apply now; clips and playlists in the document were added.";
    state.restartRequired = state.restartRequired || result.restart_required;
    loadExport();
    refreshLists();
    refreshStatus();
  } catch (e) {
    importOk.value = false;
    importMessage.value = e.message;
  }
}

// Keyboard map: "Change" listens for the next key.
const capturing = ref("");
function onCapture(event) {
  if (!capturing.value) return;
  event.preventDefault();
  event.stopPropagation();
  if (event.key === "Escape") {
    capturing.value = "";
    return;
  }
  const combo = comboOf(event);
  if (!combo) return;
  setKey(capturing.value, combo);
  capturing.value = "";
}
onMounted(() => {
  loadExport();
  window.addEventListener("keydown", onCapture, true);
});
onUnmounted(() => window.removeEventListener("keydown", onCapture, true));

const ACTION_LABELS = { ...Object.fromEntries(ACTIONS.map((a) => [a.id, a.label])), camera1: "Camera 1", camera2: "Camera 2", camera3: "Camera 3", camera4: "Camera 4", speed50: "Speed 50 %", speed100: "Speed 100 %" };
</script>

<template>
  <div class="grid two">
    <div v-for="c in channels" :key="c.index" class="panel">
      <h3>{{ c.label }} <span class="muted small">channel {{ c.index }}</span></h3>
      <div class="modes">
        <span>Motion</span>
        <Segmented :options="motionOptions" :model-value="c.channel_motion ?? c.motion" fullwidth label="Motion" @update:model-value="(motion) => setMode({ motion }, c.index)" />
        <span>Audio</span>
        <Segmented :options="AUDIO_MODES" :model-value="c.channel_audio ?? c.audio" fullwidth label="Audio" @update:model-value="(audio) => setMode({ audio }, c.index)" />
        <span>Timecode</span>
        <Segmented :options="tcOptions" :model-value="c.tc_mode" fullwidth label="Timecode" @update:model-value="(timecode) => setMode({ timecode }, c.index)" />
        <template v-if="c.index > 1">
          <span>Lock</span>
          <button class="btn secondary" :aria-pressed="c.lock" @click="channelPost('lock', { enable: !c.lock }, c.index)">
            {{ c.lock ? "Following" : "Follow" }} {{ channels[0].label }} position
          </button>
        </template>
        <span>Idle playlist</span>
        <select :value="c.idle_playlist" aria-label="Idle playlist" title="Plays when the channel stops or its clip or playlist ends; on an idle channel at once" @change="setIdlePlaylist(c.index, $event.target.value)">
          <option value="">None</option>
          <option v-for="p in state.playlists" :key="p.id" :value="p.id">{{ p.name }}</option>
        </select>
        <span>Red light</span>
        <button
          class="btn secondary"
          :aria-pressed="c.play_on_tally"
          :title="state.status?.tsl_enable ? 'A rising red tally (TSL) plays the channel when it is cued or paused' : 'Needs TSL_ENABLE=true (TSL UMD 5.0)'"
          @click="setPlayOnTally(c.index, !c.play_on_tally)"
        >
          Play on red light: {{ c.play_on_tally ? "on" : "off" }}
        </button>
      </div>
      <p class="note">
        Tally {{ state.status?.tsl_enable ? tallyText(c) : "off (TSL_ENABLE is false)" }}<template v-if="c.tally_play_ns"> · last red-light play
          {{ Math.max(0, Math.round((state.status.tai_ns - c.tally_play_ns) / 1e9)) }} s ago</template>
      </p>
    </div>
  </div>

  <div class="grid two">
    <div class="panel">
      <h3>Export</h3>
      <p class="note">One JSON document: settings, clips and playlists. There are no secret settings.</p>
      <pre v-if="exported" style="max-height: 300px">{{ exportText }}</pre>
      <div class="actions">
        <span class="msg ok">{{ copied }}</span>
        <button class="btn secondary" @click="loadExport">Reload</button>
        <button class="btn secondary" :disabled="!exported" @click="copy">Copy</button>
        <button class="btn" :disabled="!exported" @click="download">Download</button>
      </div>
    </div>
    <div class="panel">
      <h3>Import</h3>
      <p class="note">An exported document, or <code>{"settings": {…}}</code> alone. Labels and modes apply at once; ports, format, counts, seed and domain after a restart.</p>
      <input type="file" accept="application/json,.json" aria-label="Import file" @change="onFile" />
      <textarea v-model="importText" placeholder="paste an exported document" aria-label="Document to import" style="margin-top: 0.5rem; min-height: 180px"></textarea>
      <div v-if="importMessage" class="msg" :class="importOk ? 'ok' : 'err'">{{ importMessage }}</div>
      <div class="actions">
        <button class="btn" :disabled="!importText.trim()" @click="doImport">Import</button>
      </div>
    </div>
  </div>

  <div v-if="exported" class="panel">
    <h3>Current settings</h3>
    <table>
      <thead>
        <tr><th>Key</th><th>Value</th></tr>
      </thead>
      <tbody>
        <tr v-for="(value, key) in exported.settings" :key="key">
          <td><code>{{ key }}</code></td>
          <td style="word-break: break-all">{{ value }}</td>
        </tr>
      </tbody>
    </table>
  </div>

  <div class="grid two">
    <div class="panel">
      <h3>Keyboard <span class="muted small">(Shotbox, LSM and Multiview; kept in this browser)</span></h3>
      <table>
        <tbody>
          <tr v-for="a in ACTIONS" :key="a.id">
            <td>{{ a.label }}</td>
            <td>
              <span v-if="capturing === a.id" class="capture">press a key… (Esc cancels)</span>
              <kbd v-else-if="keymap[a.id]">{{ keyLabel(keymap[a.id]) }}</kbd>
              <span v-else class="muted">none</span>
            </td>
            <td style="text-align: right"><button class="btn small secondary" @click="capturing = a.id">Change</button></td>
          </tr>
          <tr>
            <td>Select button (Shotbox) / camera (LSM)</td>
            <td><kbd>1</kbd>–<kbd>9</kbd>, <kbd>0</kbd></td>
            <td style="text-align: right" class="muted small">fixed</td>
          </tr>
        </tbody>
      </table>
      <div class="actions"><button class="btn secondary" @click="resetKeys">Reset to defaults</button></div>
    </div>

    <div class="panel">
      <h3>Jog / shuttle (WebHID)</h3>
      <p class="note">Contour ShuttleXpress, ShuttlePRO and ShuttlePRO v2. The ring sets the speed and plays (centre pauses), the jog wheel steps frames on the selected channel.</p>
      <div v-if="!hid.supported" class="warnbox">This browser has no WebHID: use Chrome or Edge.</div>
      <div v-else-if="!hid.secure" class="warnbox">WebHID needs a secure page: open the UI over https or on localhost (for example through an SSH tunnel).</div>
      <template v-else>
        <dl class="kv">
          <dt>Device</dt>
          <dd>{{ hid.device || "none" }}</dd>
          <template v-if="hid.device">
            <dt>Ring</dt>
            <dd>{{ hid.shuttle }} ({{ Math.round(Math.sign(hid.shuttle) * SHUTTLE_SPEEDS[Math.abs(hid.shuttle)] * 100) }} %)</dd>
            <dt>Jog</dt>
            <dd>{{ hid.jog ?? "–" }}</dd>
            <dt>Buttons</dt>
            <dd>{{ hid.buttons.toString(2).padStart(16, "0") }}</dd>
          </template>
        </dl>
        <div v-if="hid.error" class="msg err">{{ hid.error }}</div>
        <div class="actions">
          <button v-if="hid.device" class="btn secondary" @click="disconnectHid">Disconnect</button>
          <button class="btn" @click="connectHid">{{ hid.device ? "Choose another device" : "Connect a device" }}</button>
        </div>
      </template>
      <table style="margin-top: 0.6rem">
        <thead>
          <tr><th>Controller</th><th>Buttons (left to right, top to bottom)</th></tr>
        </thead>
        <tbody>
          <tr v-for="(layout, name) in BUTTON_LAYOUTS" :key="name">
            <td class="nowrap">{{ name }}</td>
            <td>{{ Object.values(layout).map((a) => ACTION_LABELS[a] || a).join(" · ") }}</td>
          </tr>
        </tbody>
      </table>
    </div>

    <div class="panel">
      <h3>Behringer X-Touch One (Web MIDI)</h3>
      <p class="note">
        In its Mackie Control mode (MC, the default). The fader sets the selected channel's speed from 0 to 100 % and plays (bottom pauses); the motor fader follows
        the speed when nobody holds it. The wheel steps frames; <b>Scrub</b> switches it to shuttle (its LED lit): 5 % a tick, −100 % to 200 %, through 0 pauses.
        Play plays or pauses, Stop pauses, ◀◀ / ▶▶ go one second back or forward.
      </p>
      <div v-if="!midi.supported" class="warnbox">This browser has no Web MIDI: use Chrome, Edge or Firefox.</div>
      <div v-else-if="!midi.secure" class="warnbox">Web MIDI needs a secure page: open the UI over https or on localhost (for example through an SSH tunnel).</div>
      <template v-else>
        <dl class="kv">
          <dt>Device</dt>
          <dd>{{ midi.device || "none" }}</dd>
          <template v-if="midi.device">
            <dt>Fader</dt>
            <dd>{{ midi.fader == null ? "–" : `${Math.round((midi.fader / 16383) * 100)} %` }}{{ midi.touched ? " (held)" : "" }}</dd>
            <dt>Wheel</dt>
            <dd>{{ midi.shuttle ? "shuttle" : "jog" }}</dd>
          </template>
        </dl>
        <div v-if="midi.error" class="msg err">{{ midi.error }}</div>
        <div class="actions">
          <select v-if="midi.inputs.length" :value="midi.inputs.find((i) => i.name === midi.device)?.id || ''" @change="useInput($event.target.value)">
            <option value="" disabled>Choose a MIDI input</option>
            <option v-for="i in midi.inputs" :key="i.id" :value="i.id">{{ i.name }}</option>
          </select>
          <button v-if="midi.device" class="btn secondary" @click="disconnectMidi">Disconnect</button>
          <button v-if="!midi.inputs.length" class="btn" @click="connectMidi">Connect</button>
        </div>
      </template>
    </div>
  </div>
</template>
