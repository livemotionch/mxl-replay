// The size of an audio meter (AudioMeter.vue) for a number of channels: fixed for a REPLAY_AUDIO_CHANNELS, so its
// parent can keep room for it and nothing moves. Bars get thinner as there are more; pairs have a wider gap.
export function meterLayout(channels: number, small: boolean) {
  const n = Math.max(1, channels);
  const bar = small ? (n <= 2 ? 3 : n <= 8 ? 2 : 1) : n <= 2 ? 5 : n <= 8 ? 4 : 3;
  const gap = small ? 1 : n <= 2 ? 2 : 1;
  const pair = n <= 2 ? gap : small ? 2 : 3;
  const pairs = Math.ceil(n / 2);
  const width = n * bar + (n - pairs) * gap + (pairs - 1) * pair;
  return { bar, gap, pair, width };
}
