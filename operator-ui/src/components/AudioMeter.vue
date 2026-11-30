<script setup lang="ts">
// A peak meter over a picture: white bars, one per audio channel (REPLAY_AUDIO_CHANNELS), in pairs. The replay sends
// each channel's peak of about the last 150 ms with every status push (8–10 a second); here it rises at once, falls
// at 20 dB/s and holds its highest peak for 1.5 s as a line. Scale −60 to 0 dBFS.
import { computed, reactive, watch } from "vue";
import { clock } from "../lib/smooth";
import { meterLayout } from "../lib/meter";

const props = defineProps<{ db?: number[] | null; channels: number; small?: boolean }>();

const FLOOR = -60;
const FALL_DB_S = 20;
const HOLD_MS = 1500;

const side = () => ({ level: FLOOR, hold: FLOOR, holdAt: 0 });
const m = reactive({ at: performance.now(), s: [] as ReturnType<typeof side>[] });

function feed(db: number[] | null | undefined, now: number) {
  const dt = Math.max(0, now - m.at) / 1000;
  m.at = now;
  while (m.s.length < props.channels) m.s.push(side());
  m.s.length = props.channels;
  m.s.forEach((s, i) => {
    const v = Math.max(FLOOR, db?.[i] ?? FLOOR);
    s.level = v >= s.level ? v : Math.max(v, s.level - FALL_DB_S * dt);
    if (v >= s.hold || now - s.holdAt > HOLD_MS) {
      s.hold = v;
      s.holdAt = now;
    }
  });
}
watch(() => clock.now, (now) => feed(props.db, now), { immediate: true });

const layout = computed(() => meterLayout(props.channels, !!props.small));
const frac = (db: number) => Math.min(1, Math.max(0, (db - FLOOR) / -FLOOR));
const bars = computed(() =>
  m.s.map((s) => ({
    fill: `${frac(s.level) * 100}%`,
    hold: s.hold > FLOOR ? `${frac(s.hold) * 100}%` : null,
  })),
);
// Bars in pairs (1/2, 3/4, …), each pair numbered with its first channel when there are more than two (the monitor's
// meter; a camera tile's is too small for them).
const groups = computed(() => {
  const out: { first: number; bars: typeof bars.value }[] = [];
  bars.value.forEach((b, i) => (i % 2 ? out[out.length - 1].bars.push(b) : out.push({ first: i + 1, bars: [b] })));
  return out;
});
const numbers = computed(() => !props.small && props.channels > 2);
const label = computed(() => {
  const d = props.db;
  if (!d?.length) return "No audio";
  const f = (v: number) => (v <= FLOOR ? "silent" : `${v.toFixed(1)}`);
  return `Audio peak (dBFS): ${d.map((v, i) => `${i + 1}: ${f(v)}`).join(", ")}`;
});
</script>

<template>
  <div class="meter" :class="{ small, numbers }" role="meter" :aria-label="label" :title="label" :style="{ width: `${layout.width}px`, '--bar': `${layout.bar}px`, '--gap': `${layout.gap}px`, '--pair': `${layout.pair}px` }">
    <div v-for="g in groups" :key="g.first" class="grp">
      <div class="bars">
        <div v-for="(b, i) in g.bars" :key="i" class="bar">
          <span class="fill" :style="{ height: b.fill }" />
          <span v-if="b.hold" class="hold" :style="{ bottom: b.hold }" />
        </div>
      </div>
      <span v-if="numbers" class="num">{{ g.first }}</span>
    </div>
  </div>
</template>

<style scoped>
/* Fixed size and absolutely placed by the parent: a level change never moves anything around it. White bars on a
   faint track, like the OSD of a replay server; a shadow keeps them readable on a bright picture. */
.meter { position: absolute; display: flex; gap: var(--pair); pointer-events: none; filter: drop-shadow(0 0 1px rgba(0, 0, 0, .9)); }
.grp { position: relative; display: flex; flex-direction: column; align-items: center; }
.bars { flex: 1; display: flex; gap: var(--gap); }
.bar { position: relative; width: var(--bar); flex: none; background: rgba(255, 255, 255, .16); }
/* The pair's first channel under it; it may be a little wider than the pair (11–15 of 16). */
.num { height: 11px; margin-top: 2px; font: 700 9px/11px var(--mono); color: rgba(255, 255, 255, .85); letter-spacing: -.5px; white-space: nowrap; }
.fill { position: absolute; left: 0; right: 0; bottom: 0; background: rgba(255, 255, 255, .9); }
.hold { position: absolute; left: 0; right: 0; height: 1px; background: #fff; }
</style>
