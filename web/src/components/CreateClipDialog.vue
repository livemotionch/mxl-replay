<script setup>
// Create clip (SPECIFICATION.md §7): a channel's IN to OUT with a name, the angles (the channel's camera, all
// angles, or a chosen set: one clip per camera in one group, docs/plans/multiview.md §4), colour and tags. When
// clips already keep too much of the storage, the replay asks first (409).
import { computed, nextTick, ref, watch } from "vue";
import ColourPicker from "./ColourPicker.vue";
import Segmented from "./Segmented.vue";
import { api, fmtNs, fmtSpeed } from "../api.js";
import { cameraColour, cameraLabel, cameras, channels, refreshLists, state } from "../store.js";

const props = defineProps({
  open: { type: Boolean, default: false },
  channel: { type: Number, default: 0 }, // default: the page's channel
  angles: { type: Array, default: () => [] }, // a chosen set to start with (the multiview's Shift-click)
});
const emit = defineEmits(["close"]);

const dialog = ref(null);
const nameField = ref(null);
const name = ref("");
const mode = ref("one"); // one | all | chosen
const chosen = ref([]);
const colour = ref("");
const tags = ref("");
const conflict = ref("");
const message = ref("");
const busy = ref(false);

const channelIndex = computed(() => props.channel || state.channel);
const ch = computed(() => channels.value.find((c) => c.index === channelIndex.value) || null);
const modeOptions = [
  { value: "one", label: "This camera" },
  { value: "all", label: "All angles" },
  { value: "chosen", label: "Choose…" },
];

watch(
  () => props.open,
  async (open) => {
    if (!open) {
      dialog.value?.close();
      return;
    }
    name.value = "";
    chosen.value = [...props.angles];
    mode.value = props.angles.length ? "chosen" : "one";
    colour.value = "";
    tags.value = "";
    conflict.value = "";
    message.value = "";
    dialog.value.showModal();
    await nextTick();
    nameField.value?.focus();
  },
);

const length = computed(() => (ch.value ? ch.value.out_ns - ch.value.in_ns : 0));
// In camera order: the clips are made in this order.
const chosenSorted = computed(() => cameras.value.map((c) => c.index).filter((i) => chosen.value.includes(i)));
const cameraText = computed(() => {
  if (mode.value === "all") return "every camera";
  if (mode.value === "chosen") return chosenSorted.value.length ? chosenSorted.value.map(cameraLabel).join(", ") : "none chosen";
  return ch.value ? cameraLabel(ch.value.camera) : "";
});
const canCreate = computed(() => !busy.value && (mode.value !== "chosen" || chosenSorted.value.length > 0));

async function create(force) {
  if (!canCreate.value) return;
  busy.value = true;
  message.value = "";
  try {
    const body = { channel: channelIndex.value, name: name.value.trim(), all_angles: mode.value === "all", force, colour: colour.value, tags: tags.value.trim() };
    if (mode.value === "chosen") body.angles = chosenSorted.value;
    const created = await api.post("/api/v1/clips", body);
    const count = mode.value === "all" ? cameras.value.length : mode.value === "chosen" ? chosenSorted.value.length : 1;
    state.notice = count > 1 ? `Created ${created.id} and one clip for each other chosen camera (${count} in all).` : `Created ${created.id}.`;
    await refreshLists();
    emit("close");
  } catch (e) {
    if (e.status === 409) conflict.value = e.message;
    else message.value = e.message;
  } finally {
    busy.value = false;
  }
}
</script>

<template>
  <dialog ref="dialog" @close="emit('close')">
    <form @submit.prevent="create(false)">
      <h3>Create clip</h3>
      <dl v-if="ch" class="kv">
        <dt>Channel</dt>
        <dd>{{ ch.label }}</dd>
        <dt>Camera</dt>
        <dd>{{ cameraText }}</dd>
        <dt>IN</dt>
        <dd>{{ ch.in_tc }}</dd>
        <dt>OUT</dt>
        <dd>{{ ch.out_tc }}</dd>
        <dt>Length</dt>
        <dd>{{ fmtNs(length) }}</dd>
        <dt>Speed</dt>
        <dd>{{ fmtSpeed(ch.target_speed ?? ch.speed) }} (the channel's speed; change it in the clip later)</dd>
      </dl>
      <label for="clip-name">Name</label>
      <input id="clip-name" ref="nameField" v-model="name" placeholder="automatic: clip-<number>" maxlength="120" />
      <label>Angles</label>
      <Segmented v-model="mode" :options="modeOptions" label="Angles" />
      <div v-if="mode === 'chosen'" class="angle-choice">
        <label v-for="cam in cameras" :key="cam.index" class="check">
          <input v-model="chosen" type="checkbox" :value="cam.index" />
          <span class="swatch" :style="{ background: cam.colour }"></span>{{ cam.label }}
        </label>
      </div>
      <div v-if="mode !== 'one'" class="muted small">One clip per camera with the same IN and OUT, in one group.</div>
      <label>Colour</label>
      <ColourPicker v-model="colour" :camera-colour="ch ? cameraColour(ch.camera) : ''" />
      <label for="clip-tags">Tags</label>
      <input id="clip-tags" v-model="tags" placeholder="comma separated, e.g. goal, home team" />
      <div v-if="conflict" class="warnbox">
        <span>{{ conflict }}</span>
        <button type="button" class="btn small danger" :disabled="busy" @click="create(true)">Create anyway</button>
      </div>
      <div v-if="message" class="msg err">{{ message }}</div>
      <div class="actions">
        <button type="button" class="btn secondary" @click="emit('close')">Cancel</button>
        <button type="submit" class="btn" :disabled="!canCreate">Create</button>
      </div>
    </form>
  </dialog>
</template>
