// The WebRTC preview (REPLAY_PREVIEW_MODE=webrtc, SPECIFICATION.md §8.6): one WHEP session per page plays
// the mosaic of every channel and camera. Each picture is a <video> on that one MediaStream inside a box with
// its tile's aspect ratio and overflow hidden; a CSS transform scales and moves the video so only the tile is
// visible. That works in every browser (object-view-box is Chrome and Edge only). The session starts with the
// first picture, stays for the page, and connects again when it drops.
//
// An operator's multiview (§8.9) is a stream of its own (`multiview` in the map): one WHEP session per stream
// and page, shared by every view of it (the tab and a widget), closed when the last view goes.
import { onUnmounted, reactive, watch } from "vue";
import { api } from "./api.js";

export const preview = reactive({ map: null, stream: null, connected: false });

const RETRY_MS = 2000;
let started = false;
let mapRequest = null;

// The own MediaMTX is announced on the replay's address; the page may know the host by another name.
function pageUrl(url, isPublic) {
  if (isPublic) return url;
  try {
    const parsed = new URL(url);
    parsed.hostname = location.hostname;
    return parsed.toString();
  } catch {
    return url;
  }
}

/** The preview map (GET /api/v1/preview/map), fetched once per page. */
export async function previewMap() {
  if (preview.map) return preview.map;
  mapRequest ??= api.get("/api/v1/preview/map").finally(() => (mapRequest = null));
  preview.map = await mapRequest;
  return preview.map;
}

/**
 * A WHEP session on `url()` (asked again on every attempt) that connects again `RETRY_MS` after a failure or a
 * drop, until close(). `target` gets `stream` (a MediaStream) and `connected`.
 */
function whepSession(url, target) {
  let closed = false;
  let pc = null;
  let timer = null;
  async function connect() {
    let done = false;
    const again = () => {
      if (done) return;
      done = true;
      pc?.close();
      pc = null;
      target.connected = false;
      if (!closed) timer = setTimeout(connect, RETRY_MS);
    };
    try {
      const whep = await url();
      if (closed) return;
      pc = new RTCPeerConnection();
      const own = pc;
      own.addTransceiver("video", { direction: "recvonly" });
      const stream = new MediaStream();
      own.ontrack = (event) => stream.addTrack(event.track);
      await own.setLocalDescription(await own.createOffer());
      // The offer goes with all candidates (no trickle).
      await new Promise((resolve) => {
        if (own.iceGatheringState === "complete") return resolve();
        const wait = setTimeout(resolve, 1000);
        own.addEventListener("icegatheringstatechange", () => {
          if (own.iceGatheringState === "complete") {
            clearTimeout(wait);
            resolve();
          }
        });
      });
      const response = await fetch(whep, { method: "POST", headers: { "Content-Type": "application/sdp" }, body: own.localDescription.sdp });
      if (!response.ok) throw new Error(`WHEP ${response.status}`);
      await own.setRemoteDescription({ type: "answer", sdp: await response.text() });
      if (closed || own !== pc) return own.close();
      own.onconnectionstatechange = () => {
        target.connected = own.connectionState === "connected";
        if (["failed", "disconnected", "closed"].includes(own.connectionState)) again();
      };
      target.stream = stream;
    } catch {
      again();
    }
  }
  connect();
  return {
    close() {
      closed = true;
      clearTimeout(timer);
      pc?.close();
      pc = null;
      target.connected = false;
    },
  };
}

/** Starts the page's mosaic WHEP session once. */
export function startPreview() {
  if (started) return;
  started = true;
  whepSession(async () => {
    const map = await previewMap();
    return pageUrl(map.whep, map.public?.whep);
  }, preview);
}

// The multiview streams' sessions, by operator: { views, state: { stream, connected, info }, session }.
const multiviewSessions = new Map();

function openMultiview(op) {
  let entry = multiviewSessions.get(op);
  if (!entry) {
    const state = reactive({ stream: null, connected: false, info: null, missing: false });
    entry = { views: 0, state, session: null };
    entry.session = whepSession(async () => {
      const map = await previewMap();
      const info = map.multiview?.find((m) => m.operator === op) || null;
      state.info = info;
      state.missing = !info;
      if (!info) throw new Error(`no multiview stream for operator ${op}`);
      return pageUrl(info.whep, map.public?.whep);
    }, state);
    multiviewSessions.set(op, entry);
  }
  entry.views++;
  return entry;
}

function closeMultiview(op) {
  const entry = multiviewSessions.get(op);
  if (!entry || --entry.views > 0) return;
  entry.session.close();
  multiviewSessions.delete(op);
}

/**
 * The WebRTC stream of operator `operator()`'s multiview while `active()` (WebRTC mode and OP<n>_MULTIVIEW): a
 * reactive { stream, connected, info } (info: the map's entry, width and height of the stream), or null while
 * inactive. Shared with the page's other views of the same operator; closed with the component.
 */
export function useMultiviewStream(operator, active) {
  const view = reactive({ state: null });
  let open = 0;
  const release = () => {
    if (open) closeMultiview(open);
    open = 0;
    view.state = null;
  };
  watch(
    () => (active() ? operator() : 0),
    (op) => {
      if (op === open) return;
      release();
      if (op) {
        open = op;
        view.state = openMultiview(op).state;
      }
    },
    { immediate: true },
  );
  onUnmounted(release);
  return view;
}

/**
 * The rectangle a <video> with object-fit: contain shows its picture in, in client coordinates (the element's box
 * when the picture's size is not known yet).
 */
export function videoContentRect(video) {
  const box = video.getBoundingClientRect();
  const vw = video.videoWidth;
  const vh = video.videoHeight;
  if (!vw || !vh || !box.width || !box.height) return box;
  const scale = Math.min(box.width / vw, box.height / vh);
  const width = vw * scale;
  const height = vh * scale;
  return { left: box.left + (box.width - width) / 2, top: box.top + (box.height - height) / 2, width, height };
}

/**
 * How tile `id` ("ch1", "cam2") is shown: `box` for its container (the tile's aspect ratio) and `video` for the
 * <video> filling it, the whole mosaic stretched to the box, moved so the tile is at the top left and scaled up
 * so the tile fills the box. Null before the map is known.
 */
export function tileCrop(id) {
  const map = preview.map;
  const tile = map?.tiles.find((t) => t.id === id);
  if (!tile) return null;
  return {
    box: { aspectRatio: `${tile.w} / ${tile.h}` },
    video: {
      objectFit: "fill",
      transformOrigin: "0 0",
      transform: `scale(${map.width / tile.w}, ${map.height / tile.h}) translate(${(-100 * tile.x) / map.width}%, ${(-100 * tile.y) / map.height}%)`,
    },
  };
}
