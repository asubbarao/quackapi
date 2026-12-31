// Sends the browser's own timings of this page and its requests to /browser-timings. Add it to a page with
//   <script src="/static/timings.js" defer></script>
// It only sees requests to its own server: browsers hide the timings of others.
(() => {
  // Before the first request the browser makes room for 250 timings. After that it drops them.
  performance.setResourceTimingBufferSize(5000);
  let waiting = [];

  function keep(entry) {
    const id = entry.serverTiming?.find(timing => timing.name === 'request')?.description;
    if (!id || !entry.responseStart) return;
    waiting.push({
      request_id: id,
      total_ms: entry.responseEnd - entry.startTime,
      queued_ms: entry.requestStart - entry.startTime,
      waiting_ms: entry.responseStart - entry.requestStart,
      download_ms: entry.responseEnd - entry.responseStart,
      bytes: entry.transferSize,
      protocol: entry.nextHopProtocol,
    });
  }

  function send() {
    while (waiting.length) {
      const body = JSON.stringify({ page: location.pathname, timings: waiting.splice(0, 100) });
      navigator.sendBeacon('/browser-timings', new Blob([body], { type: 'application/json' }));
    }
  }

  new PerformanceObserver(list => list.getEntries().forEach(keep)).observe({ type: 'resource', buffered: true });
  addEventListener('load', () => setTimeout(() => performance.getEntriesByType('navigation').forEach(keep)));
  setInterval(send, 5000);
  // The last moment a browser promises to run code, also on phones.
  document.addEventListener('visibilitychange', () => document.visibilityState === 'hidden' && send());
})();
