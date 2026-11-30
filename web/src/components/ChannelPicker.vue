<script setup>
// The playout channel the page controls, with each channel's state: the page's operator's channels; a pick
// sets the operator's control on the server (docs/plans/multiview.md §4).
import { computed } from "vue";
import Segmented from "./Segmented.vue";
import { channelState, currentOperator, operators, pickableChannels, selectChannel, state } from "../store.js";

const STATE_TEXT = { live: "LIVE", playing: "PLAY", paused: "PAUSE", cued: "CUED", ended: "END", black: "BLACK", idle: "" };
const caption = computed(() => (state.follow && operators.value.length > 1 && currentOperator.value ? `${currentOperator.value.label} · Channel` : "Channel"));
const options = computed(() => pickableChannels.value.map((c) => ({ value: c.index, label: c.label, state: channelState(c) })));
</script>

<template>
  <div class="group">
    <span class="caption">{{ caption }}</span>
    <Segmented :options="options" :model-value="state.channel" big label="Channel" @update:model-value="selectChannel">
      <template #default="{ option }">
        {{ option.label }}<span class="chan-state" :class="option.state">{{ STATE_TEXT[option.state] }}</span>
      </template>
    </Segmented>
  </div>
</template>
