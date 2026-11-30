<script setup>
// The operator's multiview (docs/plans/multiview.md §3, §4): the composed picture of the OP<n>_MULTIVIEW sender — in
// WebRTC mode its own stream at the composer's rate (WHEP, SPECIFICATION.md §8.9), with the JPEG preview while it
// connects; in JPEG mode the JPEG preview ~5/s while visible — or, without the composer, the same layout built from the
// channel previews and the synced camera pictures. Clicks are mapped with GET /api/v1/operators/{o}/multiview/layout: a
// channel tile sets the operator's control, a camera tile sets the angle on the primary, Shift-click chooses
// angles for Create clip (outlined on top). The #multiview tab and the /widget/multiview?operator=<n> widget.
import { computed, ref, watch } from "vue";
import CreateClipDialog from "./CreateClipDialog.vue";
import LivePicture from "./LivePicture.vue";
import { api } from "../api.js";
import { keyLabel, keymap } from "../keys.js";
import { useMultiviewStream, videoContentRect } from "../preview.js";
import { useSyncedFrames } from "../synced.js";
import { cameraColour, cameraLabel, channels, channelState, controlChannel, operators, setAngle, state } from "../store.js";

const props = defineProps({
  operator: { type: Number, default: 0 }, // default: the page's operator
});

const op = computed(() => operators.value.find((o) => o.index === (props.operator || state.operator)) || operators.value[0] || null);
const mv = computed(() => op.value?.multiview || null);
const enabled = computed(() => Boolean(mv.value?.enabled));
const primary = computed(() => channels.value.find((c) => c.index === op.value?.primary) || null);
const webrtc = computed(() => state.status?.preview?.mode === "webrtc");

// WebRTC mode: the composed picture's own stream. The JPEG preview shows until the video plays pictures.
const mvStream = useMultiviewStream(
  () => op.value?.index || 0,
  () => enabled.value && webrtc.value,
);
const video = ref(null);
const videoPlaying = ref(false);
const videoLive = computed(() => Boolean(mvStream.state?.stream && mvStream.state.connected && videoPlaying.value));
watch([video, () => mvStream.state?.stream], ([element, stream]) => {
  if (!element) return;
  if (element.srcObject !== (stream || null)) {
    videoPlaying.value = false;
    element.srcObject = stream || null;
    if (stream) element.play().catch(() => {});
  }
});
watch(
  () => mvStream.state?.connected,
  (connected) => {
    if (!connected) videoPlaying.value = false;
  },
);

// The layout: fetched again when the operator, its channels or the cameras change. Only the newest request's answer
// is used: switching operators quickly must not leave the previous operator's layout.
const layout = ref(null);
const layoutError = ref("");
const layoutKey = computed(() => (op.value ? `${op.value.index}:${op.value.channels.join(",")}:${state.status?.cameras?.length ?? 0}` : ""));
let layoutRequest = 0;
watch(
  layoutKey,
  async (key) => {
    if (!key) return;
    const request = ++layoutRequest;
    const index = op.value.index;
    try {
      const answer = await api.get(`/api/v1/operators/${index}/multiview/layout`);
      if (request !== layoutRequest) return;
      layout.value = answer;
      layoutError.value = "";
    } catch (e) {
      if (request !== layoutRequest) return;
      layoutError.value = e.message;
    }
  },
  { immediate: true },
);
const pct = (r) => ({
  left: `${(100 * r.x) / layout.value.width}%`,
  top: `${(100 * r.y) / layout.value.height}%`,
  width: `${(100 * r.w) / layout.value.width}%`,
  height: `${(100 * r.h) / layout.value.height}%`,
});
// Another operator's layout (the new one is on its way) maps no clicks.
const tiles = computed(() => (layout.value && layout.value.operator === op.value?.index ? layout.value.tiles : []));
const tileStyle = (t) => pct(t);

// Without the composer: the camera tiles show the synced pick (JPEG mode, not live), else the live pictures.
const syncedSource = computed(() => (!enabled.value && !webrtc.value && mv.value && !mv.value.live ? mv.value.cameras : null));
const synced = useSyncedFrames(() => syncedSource.value);
const pick = (camera) => mv.value?.cameras.find((c) => c.camera === camera) || null;
const channel = (index) => channels.value.find((c) => c.index === index) || null;
const channelLabel = (index) => channel(index)?.label || `Channel ${index}`;

// Shift-click: the angles for Create clip.
const selected = ref([]);
const selectedSorted = computed(() => tiles.value.filter((t) => t.kind === "camera" && selected.value.includes(t.index)).map((t) => t.index));
function toggle(camera) {
  selected.value = selected.value.includes(camera) ? selected.value.filter((c) => c !== camera) : [...selected.value, camera];
}

const bump = ref(0);
const canvas = ref(null);
async function onClick(event) {
  if (!layout.value || !op.value) return;
  // The video's picture where it is drawn (object-fit: contain), else the canvas.
  const rect = videoLive.value && video.value ? videoContentRect(video.value) : canvas.value.getBoundingClientRect();
  if (event.clientX < rect.left || event.clientY < rect.top || event.clientX >= rect.left + rect.width || event.clientY >= rect.top + rect.height) return;
  const x = ((event.clientX - rect.left) / rect.width) * layout.value.width;
  const y = ((event.clientY - rect.top) / rect.height) * layout.value.height;
  const tile = tiles.value.find((t) => x >= t.x && x < t.x + t.w && y >= t.y && y < t.y + t.h);
  if (!tile) return;
  if (tile.kind === "camera" && event.shiftKey) return toggle(tile.index);
  if (tile.kind === "channel") await controlChannel(op.value.index, tile.index);
  else if (tile.kind === "camera" && primary.value) await setAngle(tile.index, primary.value.index);
  bump.value++;
}

const creating = ref(false);
const canCreate = computed(() => primary.value?.has_in && primary.value?.has_out && primary.value.out_ns > primary.value.in_ns);
function openCreate() {
  if (canCreate.value) creating.value = true;
}

// Keys (the #multiview tab): digits set the primary's angle, the create-clip key opens the dialog with the chosen angles.
function onAction(action, value) {
  if (action === "digit") {
    if (primary.value && state.status?.cameras?.some((c) => c.index === value)) setAngle(value, primary.value.index).then(() => bump.value++);
    return true;
  }
  if (action === "createClip") {
    openCreate();
    return true;
  }
  return action === "cue" || action === "nextBank" || action === "prevBank";
}
defineExpose({ onAction });
</script>

<template>
  <div v-if="op" class="mv">
    <div class="toolbar mv-bar">
      <div class="group">
        <span class="caption">Multiview</span>
        <strong>{{ op.label }}</strong>
        <span v-if="primary" class="muted small">following {{ primary.label }}</span>
      </div>
      <span class="spacer"></span>
      <template v-if="selectedSorted.length">
        <span class="small">Angles: {{ selectedSorted.map(cameraLabel).join(", ") }}</span>
        <button class="btn small secondary" @click="selected = []">Clear</button>
      </template>
      <button class="btn small" :disabled="!canCreate" :title="canCreate ? 'IN to OUT of the primary channel' : 'Mark IN and OUT first'" @click="openCreate">
        Create clip{{ selectedSorted.length ? ` (${selectedSorted.length} angles)` : "" }}…
      </button>
    </div>
    <div v-if="!enabled" class="warnbox mv-off">
      <span>
        The composed multiview is off for {{ op.label }}: set <code>OP{{ op.index }}_MULTIVIEW=true</code> (and restart) to compose it on the server and send it
        as an NMOS sender. Shown here: the same layout from the previews.
      </span>
    </div>
    <div class="mv-wrap">
      <div
        v-if="layout"
        ref="canvas"
        class="mv-canvas"
        :class="{ composed: enabled }"
        :style="{ aspectRatio: `${layout.width} / ${layout.height}`, '--ratio': layout.width / layout.height }"
        @click="onClick"
      >
        <template v-if="enabled">
          <LivePicture v-if="!videoLive" :src="`/api/v1/operators/${op.index}/multiview/preview.jpg`" :interval="200" :bump="bump" alt="multiview" />
          <video
            v-if="mvStream.state"
            ref="video"
            class="mv-video"
            :class="{ live: videoLive }"
            muted
            autoplay
            playsinline
            aria-label="multiview"
            @playing="videoPlaying = true"
            @emptied="videoPlaying = false"
          ></video>
        </template>
        <template v-else>
          <div class="mv-head" :style="pct(layout.header)">
            <span>{{ op.label }} · FOLLOWING {{ primary?.label?.toUpperCase() }}</span>
            <span class="spacer"></span>
            <span class="mono">{{ primary?.timecode || "--:--:--:--" }}</span>
          </div>
          <div
            v-for="t in tiles"
            :key="`${t.kind}${t.index}`"
            class="mv-tile"
            :class="[t.kind, { controlled: t.kind === 'channel' && op.controlled.includes(t.index), primary: t.kind === 'channel' && t.index === op.primary }]"
            :style="tileStyle(t)"
          >
            <template v-if="t.kind === 'channel'">
              <LivePicture :src="`/api/v1/channels/${t.index}/preview.jpg`" :tile="`ch${t.index}`" :interval="400" :bump="bump" :alt="channelLabel(t.index)" />
              <span class="ov tl">
                <span class="state-tag" :class="channelState(channel(t.index))">{{ channelState(channel(t.index)).toUpperCase() }}</span>
                {{ channelLabel(t.index) }}
              </span>
              <span class="ov bl mono">{{ channel(t.index)?.timecode || "--:--:--:--" }}</span>
            </template>
            <template v-else>
              <div v-if="syncedSource && synced" class="picture">
                <img v-if="synced[t.index]?.url" :src="synced[t.index].url" :alt="cameraLabel(t.index)" />
                <div v-else class="picture-empty no-frame">NO FRAME</div>
              </div>
              <LivePicture v-else :src="`/api/v1/cameras/${t.index}/preview.jpg`" :tile="`cam${t.index}`" :interval="1000" :alt="cameraLabel(t.index)" />
              <span class="ov tl"><span class="swatch" :style="{ background: cameraColour(t.index) }"></span>{{ cameraLabel(t.index) }}</span>
              <span v-if="syncedSource && synced?.[t.index]?.tc" class="ov bl mono">{{ synced[t.index].tc }}</span>
              <span v-if="pick(t.index)?.on.length" class="ov br">{{ pick(t.index).on.map(channelLabel).join(" · ") }}</span>
            </template>
          </div>
        </template>
        <div v-for="camera in selectedSorted" :key="`sel${camera}`" class="mv-selected" :style="tileStyle(tiles.find((t) => t.kind === 'camera' && t.index === camera))"></div>
      </div>
      <div v-else class="empty">{{ layoutError || "Loading the layout…" }}</div>
    </div>
    <div class="hint">
      Click a channel to control it, a camera to put it on {{ primary?.label || "the primary channel" }}, Shift-click cameras to choose the angles for
      <kbd>{{ keyLabel(keymap.createClip) }}</kbd> Create clip. <kbd>{{ keyLabel(keymap.nextChannel) }}</kbd> next channel, <kbd>1</kbd>–<kbd>9</kbd> camera.
    </div>
    <CreateClipDialog :open="creating" :channel="primary?.index || 0" :angles="selectedSorted" @close="creating = false" />
  </div>
  <div v-else class="empty">No operator {{ operator || state.operator }}</div>
</template>
