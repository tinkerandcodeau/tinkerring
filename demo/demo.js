// Demo stand-in for a TinkerRing, so the real settings page (settings.js) runs on GitHub Pages.
// It replaces the ring's live feed (/events) and save requests (POST /<domain>/<name>/<action>)
// with sample values from states.json. Changes update the page, but nothing is saved.
(() => {
  const ents = new Map();
  let status = {};
  const sources = [];  // EventSource stand-ins to notify

  const emit = (x) => sources.forEach((s) => s.fire("state", JSON.stringify(x)));
  const set = (id, fields) => {
    const x = ents.get(id);
    if (!x) return;
    Object.assign(x, fields);
    emit(x);
  };

  // Status lines and the display badges follow the chosen sources, as on a ring.
  function follow() {
    for (const [sel, byOption] of Object.entries(status)) {
      const v = ents.get(sel)?.value;
      for (const [id, text] of Object.entries(byOption[v] || {})) set(id, { value: text, state: text });
    }
    const on = (id, off) => (ents.get(id)?.value !== off ? 1 : 0);
    const solar = on("select/Solar data source", "None"), price = on("select/Electricity price source", "Off"),
      wx = on("select/Weather data source", "Off");
    const ha = ents.get("select/Solar data source")?.value === "Home Assistant" ? 1 : 0;
    const data = JSON.stringify({ grid: ha, solar: ha, home: ha, battery: ha, price, forecast: price, weather: wx, uv: wx });
    if (solar !== undefined) set("text_sensor/Display data", { value: data, state: data });
  }

  const ready = fetch("states.json").then((r) => r.json()).then((d) => {
    d.states.forEach((x) => ents.set(x.id, x));
    status = d.status || {};
    document.title = "TinkerRing settings (demo)";
    return d;
  });

  class DemoEventSource {
    constructor() {
      this.handlers = {};
      sources.push(this);
      ready.then((d) => {
        this.fire("open", "");
        this.fire("ping", JSON.stringify({ title: d.title }));
        setInterval(() => this.fire("ping", JSON.stringify({ title: d.title })), 5000);  // like the ring's keep-alive
        follow();
        ents.forEach((x) => this.fire("state", JSON.stringify(x)));
      });
    }
    addEventListener(type, fn) { (this.handlers[type] ||= []).push(fn); }
    fire(type, data) { (this.handlers[type] || []).forEach((fn) => fn({ data })); }
    close() {}
  }
  window.EventSource = DemoEventSource;

  const realFetch = window.fetch.bind(window);
  window.fetch = async (url, opts = {}) => {
    if ((opts.method || "GET") !== "POST") return realFetch(url, opts);
    const u = new URL(url, location.href);
    const [, domain, rawName, action] = u.pathname.match(/\/(\w+)\/([^/]+)\/(\w+)$/) || [];
    const id = `${domain}/${decodeURIComponent(rawName || "")}`;
    const q = Object.fromEntries(u.searchParams);
    const x = ents.get(id);
    if (x) {
      if (domain === "select") set(id, { value: q.option, state: q.option });
      else if (domain === "number") set(id, { value: q.value, state: `${q.value} ${x.uom || ""}`.trim() });
      else if (domain === "text") set(id, x.mode === 1 ? {} : { value: q.value, state: q.value });
      else if (domain === "switch") set(id, { value: action === "turn_on", state: action === "turn_on" ? "ON" : "OFF" });
      else if (domain === "light") set(id, { state: action === "turn_on" ? "ON" : "OFF",
        ...(q.brightness ? { brightness: +q.brightness } : {}) });
      if (domain === "select") follow();
    }
    return new Response("", { status: 200 });
  };
})();
