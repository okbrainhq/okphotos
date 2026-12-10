// lib/events.js - the SSE client for GET /api/events (API.md 2).
//
//   const ev = connectEvents();          // uses the backend's EventSource (real or mock)
//   ev.on("job", ({job}) => …);           // any event name of API.md 2, data already parsed
//   ev.on("hello", (data) => …);          // first event of every connection
//   ev.on("reconnect", (data) => …);      // a `hello` after the first one: refetch what you show
//   ev.on("state", (s) => …);             // "connecting" | "open" | "down"
//
// There is no replay (API.md 2): after a reconnect the client refetches. The connection is
// re-opened with a backoff of 1, 2, 5, 10, 30 seconds after any error, including the 501 of a
// daemon without C1 and the 503 for too many streams.
import {createEmitter} from "./store.js";
import {eventSourceClass} from "../api.js";

export const EVENT_NAMES = ["hello", "job", "op", "batch", "plan", "root", "cache", "backup", "import", "assets", "folders", "develop", "settings"];
const BACKOFF = [1000, 2000, 5000, 10000, 30000];

export function connectEvents({url = "/api/events", EventSourceImpl = null} = {}) {
  const em = createEmitter();
  let es = null;
  let attempts = 0;
  let timer = 0;
  let hellos = 0;
  let closed = false;
  let state = "connecting";
  let lastId = null;

  const setState = (s) => { if (s !== state) { state = s; em.emit("state", s); } };

  function open() {
    clearTimeout(timer);
    if (closed) return;
    const Impl = EventSourceImpl || eventSourceClass();
    if (!Impl) { setState("down"); return; }
    setState("connecting");
    try {
      es = new Impl(url);
    } catch (err) {
      console.warn("events: cannot open", err);
      return retry();
    }
    for (const name of EVENT_NAMES) {
      es.addEventListener(name, (msg) => {
        let data;
        try { data = JSON.parse(msg.data); } catch { console.warn(`events: bad JSON in ${name}`); return; }
        lastId = msg.lastEventId ?? lastId;
        if (name === "hello") {
          attempts = 0;
          setState("open");
          hellos++;
          em.emit("hello", data);
          if (hellos > 1) em.emit("reconnect", data);
          return;
        }
        em.emit(name, data);
      });
    }
    es.onerror = () => retry();
  }

  function retry() {
    if (es) { es.onerror = null; es.close(); es = null; }
    if (closed) return;
    setState("down");
    const delay = BACKOFF[Math.min(attempts, BACKOFF.length - 1)];
    attempts++;
    timer = setTimeout(open, delay);
  }

  open();
  return {
    on: em.on,
    get state() { return state; },
    get lastId() { return lastId; },
    reconnectNow() { attempts = 0; retry(); clearTimeout(timer); open(); },
    close() { closed = true; clearTimeout(timer); if (es) es.close(); setState("down"); },
  };
}
