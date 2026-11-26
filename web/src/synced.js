// The synced camera pictures (docs/plans/multiview.md §2, §4): every camera's stored frame at the operator's
// position, from the status's `multiview.cameras` ({camera, frame_ns, tc}). A frame is fetched once per
// (camera, frame_ns) (GET /api/v1/cameras/{c}/preview.jpg?tai_ns=<frame_ns>: the pick of a stored frame's own
// time is that frame) and the row is swapped together, only when every picture of a round has loaded. At most
// one round at a time, ~5 a second, none while the page is hidden.
import { onUnmounted, ref, watch } from "vue";

const MIN_ROUND_MS = 200;

/**
 * `source()`: the cameras to show ([{camera, frame_ns|null, tc}]), or null when the row is not synced.
 * Returns `shown` ({[camera]: {url, tc} | {missing: true}}, null until a round has loaded) .
 */
export function useSyncedFrames(source) {
  const shown = ref(null);
  const cache = new Map(); // "camera:frame_ns" → object URL, oldest first
  let busy = false;
  let again = false;
  let last = 0;
  let timer = null;
  let gone = false;

  const key = (t) => `${t.camera}:${t.frame_ns}`;

  async function fetchOne(t) {
    const k = key(t);
    if (cache.has(k)) return;
    try {
      const resp = await fetch(`/api/v1/cameras/${t.camera}/preview.jpg?tai_ns=${t.frame_ns}`, { cache: "no-store" });
      if (!resp.ok) return; // not cached: asked again next round
      const url = URL.createObjectURL(await resp.blob());
      if (gone) URL.revokeObjectURL(url);
      else cache.set(k, url);
    } catch {
      /* missing this round */
    }
  }

  function prune(keep) {
    const limit = Math.max(32, keep.size * 4);
    for (const [k, url] of cache) {
      if (cache.size <= limit) break;
      if (keep.has(k)) continue;
      URL.revokeObjectURL(url);
      cache.delete(k);
    }
  }

  async function round() {
    timer = null;
    const target = source();
    if (!target) {
      shown.value = null;
      return;
    }
    if (busy) {
      again = true;
      return;
    }
    if (document.hidden) {
      timer = setTimeout(round, 500);
      return;
    }
    const wait = last + MIN_ROUND_MS - Date.now();
    if (wait > 0) {
      timer = setTimeout(round, wait);
      return;
    }
    busy = true;
    last = Date.now();
    try {
      await Promise.all(target.filter((t) => t.frame_ns != null).map(fetchOne));
      if (gone || !source()) return;
      const next = {};
      const keep = new Set();
      for (const t of target) {
        const url = t.frame_ns != null ? cache.get(key(t)) : null;
        if (url) keep.add(key(t));
        next[t.camera] = url ? { url, tc: t.tc } : { missing: true };
      }
      shown.value = next;
      prune(keep);
    } finally {
      busy = false;
      if (again && !gone) {
        again = false;
        timer = setTimeout(round, 0);
      }
    }
  }

  watch(
    () => source()?.map(key).join(",") ?? "",
    () => {
      clearTimeout(timer);
      round();
    },
    { immediate: true },
  );
  onUnmounted(() => {
    gone = true;
    clearTimeout(timer);
    for (const url of cache.values()) URL.revokeObjectURL(url);
    cache.clear();
  });
  return shown;
}
