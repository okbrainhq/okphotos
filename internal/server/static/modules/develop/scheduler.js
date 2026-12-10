// modules/develop/scheduler.js - "latest wins" for render and histogram requests (API.md 6.3).
// Pure: the transport is injected, so the rules are unit-tested under Node with fake delays.
//
// The rules:
//   - at most one request in flight and one pending per scheduler; a new request replaces the
//     pending one (coalescing: a slider drag sends only the newest value when the server is free);
//   - a final request (slider released, view changed, a button) cancels the one in flight, which
//     the server answers with 409 superseded or the abort ends; an interactive request (a drag in
//     progress) lets the running one finish, so a drag shows intermediate frames instead of
//     starving behind cancellations;
//   - seq increases with every request sent; it starts from the clock so that a reopened session
//     (after a remount or a reload, the server keeps its highest seq for 10 minutes) never sees a
//     lower seq than before;
//   - a result is delivered only if its seq is above every result delivered before and its
//     request was not cancelled: an older frame never replaces a newer one, however late it comes.
//
// Every job carries timings (performance.now() clock): t0 (the input event), tQueued, tSent,
// tResponse, tDelivered; `free` is when the scheduler last became idle, to separate time spent
// waiting for the previous request (server time) from the client's own time.

export function createLatestWins({send, deliver, fail = null, now = () => performance.now(), seqStart = Date.now()}) {
  let seq = Math.max(0, Math.floor(seqStart));
  let inflight = null;
  let pending = null;
  let delivered = -1;
  let freeSince = now();
  let stats = {sent: 0, delivered: 0, dropped: 0, cancelled: 0, superseded: 0, failed: 0};

  function request(payload, {interactive = false, t0 = null, meta = null} = {}) {
    const t = now();
    pending = {payload, interactive, meta, t0: t0 ?? t, tQueued: t};
    if (!inflight) return pump();
    if (!interactive || !inflight.interactive) {
      if (!inflight.ctrl.signal.aborted) { inflight.ctrl.abort(); stats.cancelled++; }
    }
    return null;
  }

  function pump() {
    if (!pending || inflight) return null;
    const job = pending;
    pending = null;
    job.seq = ++seq;
    job.ctrl = new AbortController();
    job.tSent = now();
    job.waited = Math.max(0, freeSince - job.tQueued); // time the queue was blocked by the previous request
    inflight = job;
    stats.sent++;
    let p;
    try {
      p = Promise.resolve(send(job.payload, job.seq, job.ctrl.signal, job));
    } catch (err) {
      p = Promise.reject(err);
    }
    p.then((res) => settle(job, res, null), (err) => settle(job, null, err));
    return job;
  }

  async function settle(job, res, err) {
    job.tResponse = now();
    if (inflight === job) { inflight = null; freeSince = job.tResponse; }
    const aborted = job.ctrl.signal.aborted || err?.name === "AbortError";
    if (!err && !aborted && job.seq > delivered) {
      delivered = job.seq;
      stats.delivered++;
      pump();
      try { await deliver(res, job); } catch (e) { fail?.(e, job); }
      return;
    }
    if (!err) stats.dropped++;
    else if (aborted) { /* counted when cancelled */ }
    else if (err.code === "superseded") stats.superseded++;
    else { stats.failed++; try { fail?.(err, job); } catch { /* ignore */ } }
    pump();
  }

  return {
    request,
    // Drop the pending request and cancel the running one (closing a photo).
    cancel() {
      pending = null;
      if (inflight && !inflight.ctrl.signal.aborted) inflight.ctrl.abort();
    },
    get inflight() { return inflight; },
    get pending() { return pending; },
    get delivered() { return delivered; },
    get seq() { return seq; },
    get idle() { return !inflight && !pending; },
    stats: () => ({...stats}),
  };
}
