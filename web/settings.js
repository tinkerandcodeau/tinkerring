// TinkerRing settings page.
//
// Served by the ring itself (web_server js_include) in place of ESPHome's page, so it works with
// no internet. It uses ESPHome's web API: /events streams every entity's state (with details on
// connect), and POST /<domain>/<name>/<action>?<params> changes one. Entities are matched by the
// names in common/tinkerring-core.yaml, so renaming an entity there means renaming it here.

const LINKS = {
  amber: "https://app.amber.com.au/developers",
  openMeteo: "https://open-meteo.com/en/pricing#plans",
  haActions: "https://www.home-assistant.io/integrations/esphome/#allowing-the-device-to-perform-home-assistant-actions",
  guide: "https://tinkerandcodeau.github.io/tinkerring/",
};
const MAX_BANDS = 6;

// ---- state --------------------------------------------------------------------------------
const ents = new Map();      // "domain/Name" -> latest JSON from /events
const updaters = new Map();  // "domain/Name" -> [fn(entity)]
let title = "TinkerRing";
let renderTimer = null;
let rendered = false;

const $ = (tag, attrs = {}, ...kids) => {
  const el = document.createElement(tag);
  for (const [k, v] of Object.entries(attrs)) {
    if (k === "class") el.className = v;
    else if (k.startsWith("on")) el.addEventListener(k.slice(2), v);
    else if (v !== false && v != null) el.setAttribute(k, v === true ? "" : v);
  }
  for (const k of kids.flat()) if (k != null) el.append(k.nodeType ? k : document.createTextNode(k));
  return el;
};
const ent = (id) => ents.get(id);
const val = (id) => ent(id)?.value;
const nameOf = (id) => id.slice(id.indexOf("/") + 1);
const watch = (id, fn) => {
  if (!updaters.has(id)) updaters.set(id, []);
  updaters.get(id).push(fn);
  if (ent(id)) fn(ent(id));
};

async function post(id, action, params = {}) {
  const [domain] = id.split("/");
  const q = new URLSearchParams(params).toString();
  const url = `/${domain}/${encodeURIComponent(nameOf(id))}/${action}${q ? "?" + q : ""}`;
  try {
    const r = await fetch(url, { method: "POST" });
    if (!r.ok) throw new Error(`HTTP ${r.status}`);
    return true;
  } catch (e) {
    toast(`Couldn't save "${nameOf(id)}" (${e.message})`);
    return false;
  }
}

function toast(msg) {
  const t = $("div", { class: "toast" }, msg);
  document.body.append(t);
  setTimeout(() => t.remove(), 4000);
}

// ---- generic controls -----------------------------------------------------------------------
function row(label, control, hint) {
  return $("div", { class: "row" },
    $("label", {}, label),
    $("div", { class: "ctl" }, control),
    hint ? $("p", { class: "hint" }, hint) : null);
}

function control(id, opts = {}) {
  const e = ent(id);
  if (!e) return null;
  const label = opts.label || nameOf(id);
  const domain = id.split("/")[0];

  if (domain === "select") {
    const s = $("select", { onchange: () => post(id, "set", { option: s.value }) },
      (e.option || []).map((o) => $("option", { value: o }, o)));
    watch(id, (x) => { if (document.activeElement !== s) s.value = x.value; });
    return row(label, s, opts.hint);
  }
  if (domain === "number") {
    const i = $("input", { type: "number", min: e.min_value, max: e.max_value, step: e.step,
      onchange: () => i.value !== "" && post(id, "set", { value: i.value }) });
    watch(id, (x) => { if (document.activeElement !== i) i.value = x.value === "NaN" ? "" : x.value; });
    return row(label, [i, e.uom ? $("span", { class: "uom" }, e.uom) : null], opts.hint);
  }
  if (domain === "text") {
    const secret = e.mode === 1;  // password: the API never sends the saved value
    const i = $("input", { type: secret ? "password" : "text", maxlength: e.max_length || 64,
      placeholder: opts.placeholder || (secret ? "Paste to set or replace" : ""), autocomplete: "off",
      onchange: async () => {
        if (await post(id, "set", { value: i.value.trim() })) {
          toast(`${label} saved`);
          if (secret) i.value = "";
        }
      } });
    if (!secret) watch(id, (x) => { if (document.activeElement !== i) i.value = x.value || ""; });
    const clear = secret ? $("button", { class: "link", type: "button",
      onclick: async () => { if (confirm(`Remove the saved ${label}?`) && await post(id, "set", { value: "" })) toast(`${label} removed`); } },
      "Remove") : null;
    return row(label, [i, clear], opts.hint);
  }
  if (domain === "switch") {
    const c = $("input", { type: "checkbox", class: "toggle",
      onchange: () => post(id, c.checked ? "turn_on" : "turn_off") });
    watch(id, (x) => { c.checked = x.value === true || x.state === "ON"; });
    return row(label, c, opts.hint);
  }
  if (domain === "button") {
    const b = $("button", { type: "button", class: opts.danger ? "danger" : "",
      onclick: async () => {
        if (opts.confirm && !confirm(opts.confirm)) return;
        if (await post(id, "press")) toast(opts.done || `${label}: done`);
      } }, opts.text || label);
    return row(opts.text ? label : "", b, opts.hint);
  }
  if (domain === "light") {
    const on = $("input", { type: "checkbox", class: "toggle",
      onchange: () => post(id, on.checked ? "turn_on" : "turn_off", on.checked ? { effect: "TinkerRing" } : {}) });
    const br = $("input", { type: "range", min: 5, max: 100, step: 5,
      onchange: () => post(id, "turn_on", { brightness: Math.round(br.value * 2.55), effect: "TinkerRing" }) });
    const pct = $("span", { class: "uom" });
    watch(id, (x) => {
      on.checked = x.state === "ON";
      if (x.brightness != null && document.activeElement !== br) {
        br.value = Math.round(x.brightness / 2.55);
        pct.textContent = `${br.value}%`;
      }
    });
    br.addEventListener("input", () => (pct.textContent = `${br.value}%`));
    return [row(opts.label || "Ring on", on), row("Brightness", [br, pct])];
  }
  // read-only: sensor, text_sensor, binary_sensor, update
  const v = $("span", { class: "ro" });
  watch(id, (x) => { v.textContent = opts.format ? opts.format(x) : (x.state ?? x.value ?? ""); });
  return row(label, v, opts.hint);
}

// True when version a is newer than b ("1.10.0" > "1.9.2"). ESPHome reports any *different*
// version as an update, so an older release on the server must not be offered.
function newer(a, b) {
  const pa = String(a || "").replace(/^v/, "").split(".").map(Number);
  const pb = String(b || "").replace(/^v/, "").split(".").map(Number);
  for (let i = 0; i < Math.max(pa.length, pb.length); i++) {
    const x = pa[i] || 0, y = pb[i] || 0;
    if (x !== y) return x > y;
  }
  return false;
}

const note = (...kids) => $("p", { class: "note" }, ...kids);
const link = (href, text) => $("a", { href, target: "_blank", rel: "noopener" }, text);

// Re-render a block whenever an entity (usually a source dropdown) changes value.
function dependsOn(id, build) {
  const box = $("div");
  let last;
  watch(id, (x) => {
    if (x.value === last) return;
    last = x.value;
    box.replaceChildren(...[build(x.value)].flat().filter(Boolean));
  });
  return box;
}

// ---- time-based bands -------------------------------------------------------------------------
// Spec: "<weekday>|<weekend>", each "HHMM,import,export;..." (see update_tou_() in tinkerring.cpp).
function parseBands(spec) {
  const table = (s) => (s || "").split(";").filter(Boolean).map((r) => {
    const [t, imp, exp] = r.split(",");
    return { time: `${t.slice(0, 2)}:${t.slice(2, 4)}`, imp, exp };
  });
  const [wd, we] = (spec || "").split("|");
  return { weekday: table(wd), weekend: table(we) };
}

function serialise(rows) {
  return [...rows].sort((a, b) => a.time.localeCompare(b.time))
    .map((r) => `${r.time.replace(":", "")},${+(+r.imp).toFixed(2)},${+(+r.exp).toFixed(2)}`).join(";");
}

function bandEditor() {
  const id = "text/Time-based bands";
  if (!ent(id)) return note("This firmware has no time-based bands setting.");
  let data = parseBands(val(id));
  if (!data.weekday.length) data.weekday = [{ time: "00:00", imp: "30", exp: "5" }];
  let split = data.weekend.length > 0;
  if (!split) data.weekend = data.weekday.map((r) => ({ ...r }));

  const status = $("span", { class: "status" });
  const dirty = (yes) => (status.textContent = yes ? "Not saved" : "");
  const box = $("div");

  const tableEl = (rows, heading) => {
    const body = $("tbody");
    const draw = () => {
      body.replaceChildren(...rows.map((r, i) => $("tr", {},
        $("td", {}, $("input", { type: "time", value: r.time, step: 60, required: true,
          oninput: (ev) => { r.time = ev.target.value; dirty(true); } })),
        $("td", {}, $("input", { type: "number", step: "0.01", value: r.imp, inputmode: "decimal",
          oninput: (ev) => { r.imp = ev.target.value; dirty(true); } })),
        $("td", {}, $("input", { type: "number", step: "0.01", value: r.exp, inputmode: "decimal",
          oninput: (ev) => { r.exp = ev.target.value; dirty(true); } })),
        $("td", {}, rows.length > 1 ? $("button", { type: "button", class: "link", title: "Remove band",
          onclick: () => { rows.splice(i, 1); dirty(true); draw(); } }, "✕") : null))));
    };
    draw();
    const add = $("button", { type: "button", class: "link",
      onclick: () => {
        if (rows.length >= MAX_BANDS) return toast(`Up to ${MAX_BANDS} bands`);
        const last = rows[rows.length - 1] || { time: "00:00", imp: "30", exp: "5" };
        rows.push({ time: "12:00", imp: last.imp, exp: last.exp });  // export copied: usually one rate
        dirty(true);
        draw();
      } }, "+ Add band");
    return $("div", { class: "bands" },
      heading ? $("h3", {}, heading) : null,
      $("table", {}, $("thead", {}, $("tr", {}, $("th", {}, "From"), $("th", {}, "Import c/kWh"),
        $("th", {}, "Export c/kWh"), $("th"))), body),
      add);
  };

  const draw = () => box.replaceChildren(...[
    tableEl(data.weekday, split ? "Weekdays (Mon–Fri)" : "Every day"),
    split ? tableEl(data.weekend, "Weekends (Sat–Sun)") : null].filter(Boolean));

  const splitBox = $("input", { type: "checkbox", checked: split,
    onchange: () => {
      split = splitBox.checked;
      if (split && !data.weekend.length) data.weekend = data.weekday.map((r) => ({ ...r }));
      dirty(true);
      draw();
    } });

  const save = $("button", { type: "button", class: "primary", onclick: async () => {
    for (const rows of split ? [data.weekday, data.weekend] : [data.weekday]) {
      const times = rows.map((r) => r.time);
      if (rows.some((r) => !/^\d\d:\d\d$/.test(r.time) || r.imp === "" || isNaN(+r.imp) || r.exp === "" || isNaN(+r.exp)))
        return toast("Each band needs a start time, an import price and an export price");
      if (new Set(times).size !== times.length) return toast("Two bands start at the same time");
    }
    const spec = serialise(data.weekday) + (split ? "|" + serialise(data.weekend) : "");
    if (spec.length > 255) return toast("Too many bands to save");
    if (await post(id, "set", { value: spec })) { dirty(false); toast("Prices saved"); }
  } }, "Save prices");

  draw();
  return [
    note("Enter the prices from your bill. Each band runs from its start time until the next band starts. ",
      "Import is what you pay per kWh, export is what you're paid for solar you send to the grid ",
      "(use a negative number if exporting costs you). On the ring the cheapest band shows green, the dearest orange, ",
      "and the ones in between yellow."),
    box,
    $("label", { class: "check" }, splitBox, " Different prices on weekends"),
    $("div", { class: "actions" }, save, status),
  ];
}

// ---- weather helpers ----------------------------------------------------------------------------
// "Free weather" (binary_sensor) is ON when this build may use Open-Meteo's free service without a key.
const freeWeather = () => ent("binary_sensor/Free weather")?.value === true;
const placeFields = () => [
  note("Forecast for your location (set above). Weather data by ", link("https://open-meteo.com/", "Open-Meteo.com"), " (CC BY 4.0)."),
];

// ISO 3166 country codes; the browser supplies the names.
const COUNTRIES = ("AD AE AF AG AI AL AM AO AR AS AT AU AW AX AZ BA BB BD BE BF BG BH BI BJ BL BM BN BO BQ BR BS BT BW BY BZ " +
  "CA CC CD CF CG CH CI CK CL CM CN CO CR CU CV CW CX CY CZ DE DJ DK DM DO DZ EC EE EG EH ER ES ET FI FJ FK FM FO FR " +
  "GA GB GD GE GF GG GH GI GL GM GN GP GQ GR GT GU GW GY HK HN HR HT HU ID IE IL IM IN IO IQ IR IS IT JE JM JO JP " +
  "KE KG KH KI KM KN KP KR KW KY KZ LA LB LC LI LK LR LS LT LU LV LY MA MC MD ME MF MG MH MK ML MM MN MO MP MQ MR MS MT " +
  "MU MV MW MX MY MZ NA NC NE NF NG NI NL NO NP NR NU NZ OM PA PE PF PG PH PK PL PM PN PR PS PT PW PY QA RE RO RS RU RW " +
  "SA SB SC SD SE SG SH SI SK SL SM SN SO SR SS ST SV SX SY SZ TC TD TG TH TJ TK TL TM TN TO TR TT TV TW TZ UA UG US " +
  "UY UZ VA VC VE VG VI VN VU WF WS XK YE YT ZA ZM ZW").split(" ");
function countryPicker() {
  const id = "text/Country";
  if (!ent(id)) return null;
  let names;
  try { names = new Intl.DisplayNames(["en"], { type: "region" }); } catch { names = { of: (c) => c }; }
  const list = COUNTRIES.map((c) => [c, names.of(c) || c]).sort((a, b) => a[1].localeCompare(b[1]));
  const s = $("select", { onchange: async () => { if (await post(id, "set", { value: s.value })) toast("Country saved"); } },
    list.map(([c, n]) => $("option", { value: c }, n)));
  watch(id, (x) => { if (document.activeElement !== s) s.value = (x.value || "AU").toUpperCase(); });
  return row("Country", s);
}

// ---- status lines and the display guide ---------------------------------------------------------
// The ring writes a plain-language status for each data source: what it is reading, or what's wrong.
function statusLine(id) {
  if (!ent(id)) return null;
  const p = $("p", { class: "status-line" });
  watch(id, (x) => {
    const t = x.state || x.value || "";
    p.textContent = t;
    p.hidden = !t;
    p.classList.toggle("ok", /^(Reading now|Now |Forecast updated)/.test(t));
  });
  return p;
}

// [mode option, key in "Display data", what it shows, what it needs]
const DISPLAYS = [
  ["Grid flow", "grid", "Green arc filling clockwise = sending solar to the grid. Red arc filling anticlockwise = " +
    "buying from the grid. The longer the arc, the more power; a light runs along it in the direction of flow. " +
    "One soft white light at 12 = balanced.", "grid power, from the Solar section"],
  ["Solar", "solar", "Amber arc = what your panels make now. A white dot shows what your home uses on the same " +
    "scale; it breathes when the home uses more than the panels make. A small blue light at 12 = night.",
    "solar power, from the Solar section"],
  ["Battery", "battery", "Arc = battery charge: red below 20 %, yellow to 50 %, green above. A bright light climbs " +
    "while charging and falls while discharging.", "a battery level, from the Solar section"],
  ["Price now", "price", "Arc = today's price per kWh (Full ring (price) fills it), green when cheap, orange when dear. " +
    "The whole ring breathing blue = power is free or you're paid to use it. Flashing red = Amber price spike.",
    "a price source, from the Electricity price section"],
  ["Price forecast", "forecast", "The ring is a 12-hour clock face: the 3 o'clock position is the price at 3:00. " +
    "Green = cheapest, yellow = in between, orange = dearest. The current time pulses white.",
    "a price source, from the Electricity price section"],
  ["Weather", "weather", "The ring is a 12-hour clock face: the 3 o'clock position is the temperature at 3:00, " +
    "from blue (cold) through green (mild) to red (hot). Hours likely to rain twinkle blue. The current hour pulses white.",
    "a weather source, from the Weather section"],
  ["UV index", "uv", "A gauge read like a clock face: pointing at 3 = UV 3. Green is low; from yellow (UV 3) " +
    "you need sun protection and the top light pulses; then orange, red and violet.",
    "UV from Open-Meteo, or a Home Assistant weather integration that provides it"],
  ["Timer", null, "A countdown arc that turns amber in the last minute and red in the last 10 seconds. " +
    "Set the length and start it below.", null],
  ["Clock", null, "Amber hour, blue minute, purple second, like a watch face.", null],
];

function displayGuide() {
  const list = $("ul", { class: "displays" });
  const draw = () => {
    let have = {};
    try { have = JSON.parse(val("text_sensor/Display data") || "{}"); } catch (_) { /* not yet */ }
    const current = val("select/Mode");
    list.replaceChildren(...DISPLAYS.map(([mode, key, what, needs]) => {
      const ready = !key || have[key] === 1;
      return $("li", { class: mode === current ? "current" : "" },
        $("div", { class: "dhead" },
          $("button", { type: "button", class: "link", title: "Show this on the ring",
            onclick: () => post("select/Mode", "set", { option: mode }) }, mode),
          $("span", { class: ready ? "badge ok" : "badge" }, ready ? (mode === current ? "Showing" : "Ready") : "No data yet")),
        $("p", {}, what),
        ready || !needs ? null : $("p", { class: "hint" }, `Needs ${needs}. Until then the ring dims and blinks red at 6 o'clock.`));
    }));
  };
  watch("text_sensor/Display data", draw);
  watch("select/Mode", draw);
  return [note("What each display shows. Tap a name to show it on the ring."), list];
}

// ---- sections ---------------------------------------------------------------------------------
const SECTIONS = [
  {
    title: "Display",
    build: () => [
      control("select/Mode"),
      ...displayGuide(),
      control("light/Ring"),
      control("number/Full ring = kW", { label: "Full ring (power)", hint: "Power that fills the whole ring in the grid, solar and battery displays." }),
      control("number/Full ring = cents per kWh", { label: "Full ring (price)", hint: "Price that fills the whole ring in the price display." }),
      control("number/Timer length"),
      control("button/Timer start or pause", { text: "Start / pause", label: "Timer" }),
      control("button/Timer cancel", { text: "Cancel timer", label: "" }),
    ],
  },
  {
    title: "Electricity price",
    build: () => [
      control("select/Electricity price source", { label: "Price source" }),
      dependsOn("select/Electricity price source", (v) => {
        if (v === "Amber") return [
          note("Amber customers: create an API token in the Amber app under ",
            link(LINKS.amber, "Developers"), ", then paste it here. The ring talks to Amber directly ",
            "and refreshes prices every minute."),
          control("text/Amber API token", { label: "Amber API token" }),
        ];
        if (v === "Time-based") return bandEditor();
        return note("Choose Time-based to enter your plan's prices, or Amber for live wholesale prices.");
      }),
      statusLine("text_sensor/Price status"),
    ],
  },
  {
    title: "Solar",
    build: () => [
      control("select/Solar data source", { label: "Data source" }),
      dependsOn("select/Solar data source", (v) => {
        if (v === "Fronius (beta)") return [
          note("The ring reads your Fronius inverter directly over your home network; nothing leaves your network. ",
            "This is in beta: it follows Fronius's published Solar API but hasn't been tested on every model yet."),
          $("ol", { class: "steps" },
            $("li", {}, "Find the inverter's IP address in your router's list of devices (often named Fronius or ",
              "Datamanager). Ask your router to always give it the same address (a DHCP reservation)."),
            $("li", {}, "Turn on Solar API: open that address in a browser, go to Settings (on Gen24: ",
              "Communication → Solar API) and tick \"Activate communication via Solar API\". Newer inverters have it on already."),
            $("li", {}, "Enter the address below. The status line shows what the ring reads.")),
          control("text/Inverter IP address", { placeholder: "e.g. 192.168.1.50" }),
          note("Solar works with the inverter alone. Grid flow and home use need a Fronius Smart Meter at your switchboard. ",
            "Battery needs a Fronius hybrid inverter (such as Gen24 Plus) with a battery."),
        ];
        if (v === "Home Assistant") return [
          note("The ring follows power sensors you already have in Home Assistant, from any inverter, battery or energy monitor."),
          $("ol", { class: "steps" },
            $("li", {}, "Add the ring to Home Assistant: Settings → Devices & services. It usually appears under ",
              "Discovered as TinkerRing; press Add."),
            $("li", {}, "Find each sensor's entity ID: Settings → Devices & services → Entities, search for \"power\", ",
              "open a sensor and copy its Entity ID (it looks like sensor.grid_power)."),
            $("li", {}, "Paste them below. Watts or kilowatts both work; leave out any you don't have."),
            $("li", {}, "Press Restart now. Home Assistant sends the readings after the ring reconnects.")),
          control("text/Home Assistant grid power sensor", { label: "Grid power", placeholder: "sensor.grid_power" }),
          control("switch/Grid sensor shows export as positive", { label: "Export is positive",
            hint: "Turn on if your grid sensor is positive while sending solar to the grid." }),
          control("text/Home Assistant solar power sensor", { label: "Solar power", placeholder: "sensor.pv_power" }),
          control("text/Home Assistant home power sensor", { label: "Home use", placeholder: "sensor.load_power",
            hint: "Optional: worked out from grid, solar and battery if left empty." }),
          control("text/Home Assistant battery power sensor", { label: "Battery power", placeholder: "sensor.battery_power" }),
          control("switch/Battery sensor shows charging as positive", { label: "Charging is positive",
            hint: "Turn on if your battery sensor is positive while charging." }),
          control("text/Home Assistant battery level sensor", { label: "Battery level (%)", placeholder: "sensor.battery_level" }),
          control("button/Restart", { text: "Restart now", label: "", confirm: "Restart the ring?" }),
          note("What each sensor drives: grid power → Grid flow; solar power → Solar; home use → the white dot in Solar; ",
            "battery level and power → Battery."),
        ];
        return note("Choose where the ring gets solar, grid and battery readings. Without one, the Grid flow, ",
          "Solar and Battery displays show no data.");
      }),
      statusLine("text_sensor/Solar status"),
    ],
  },
  {
    title: "Location",
    build: () => [
      note("Where the ring is. It's used for the weather forecast and to set the clock's time zone. ",
        "The ring looks it up once and shows what it found below."),
      control("text/Suburb or town", { placeholder: "e.g. Mount Waverley" }),
      control("text/State or region", { placeholder: "e.g. VIC", hint: "Optional. Helps when several places share a name." }),
      countryPicker(),
      control("text_sensor/Location found", { label: "Found" }),
      control("select/Time zone", { hint: "Auto uses your location's time zone." }),
      $("details", {}, $("summary", {}, "Enter latitude and longitude instead"),
        control("text/Location override (lat,lon)", { label: "Latitude, longitude", placeholder: "e.g. -37.81,144.96",
          hint: "Replaces the place above. Use it if your town isn't found or for a more precise spot." })),
    ],
  },
  {
    title: "Weather",
    build: () => [
      control("select/Weather data source", { label: "Data source" }),
      dependsOn("select/Weather data source", (v) => {
        if (v === "Open-Meteo") return freeWeather() ? [
          note("Weather works out of the box once your location is set. Open-Meteo provides the hourly temperature, rain and UV forecast."),
          $("details", {}, $("summary", {}, "I have an Open-Meteo subscription key"),
            control("text/Open-Meteo API key")),
          ...placeFields(),
        ] : [
          note("Open-Meteo provides the hourly temperature, rain and UV forecast. It needs an Open-Meteo API key, which comes with ",
            "a paid Open-Meteo subscription: ", link(LINKS.openMeteo, "see their plans"), ". Paste the key here. ",
            "With a key the forecast refreshes every hour."),
          control("text/Open-Meteo API key"),
          ...placeFields(),
        ];
        if (v === "Home Assistant") return [
          note("The ring asks Home Assistant for the hourly forecast of a weather entity every 30 minutes. ",
            "Any weather integration works (Open-Meteo, BOM, Met.no …). UV shows if your integration provides it."),
          control("text/Home Assistant weather entity", { label: "Weather entity", placeholder: "weather.forecast_home" }),
          note("Find the entity ID in Home Assistant under Settings → Devices & services → Entities: search for \"weather\" ",
            "and copy the ID (it looks like weather.forecast_home)."),
          note("Then open Settings → Devices & services → ESPHome → this ring → Configure, and turn on ",
            link(LINKS.haActions, "Allow the device to perform Home Assistant actions"), ". The ring needs it to ask for the forecast."),
        ];
        return note("Choose a data source to see the weather and UV displays.");
      }),
      statusLine("text_sensor/Weather status"),
    ],
  },

  {
    title: "Device and firmware",
    build: () => [
      control("number/Top LED", { hint: "Which LED sits at 12 o'clock. Change it if the ring looks rotated." }),
      control("switch/Reverse direction", { hint: "Turn on if the ring fills anticlockwise." }),
      control("text_sensor/Firmware version"),
      control("update/Firmware", { label: "Updates", format: (x) =>
        x.state === "INSTALLING" ? "Installing…"
          : x.state === "UPDATE AVAILABLE" && newer(x.value, val("text_sensor/Firmware version")) ? `Update available: ${x.value}`
          : x.state === "UPDATE AVAILABLE" || x.state === "NO UPDATE" ? "Up to date"
          : "Not checked yet" }),
      control("switch/Install updates automatically"),
      control("button/Check for updates", { text: "Check now", label: "Check for updates", done: "Checking for updates…" }),
      control("button/Install update", { text: "Install update", label: "", done: "Installing if an update is available. The ring restarts when done.",
        confirm: "Install the available update now? The ring restarts when it's done (about a minute)." }),
      control("sensor/Wi-Fi signal"),
      control("text_sensor/ESPHome version"),
      control("button/Test notification", { text: "Test", label: "Test notification" }),
      control("button/Restart", { text: "Restart", label: "Restart", confirm: "Restart the ring?" }),
      control("button/Factory reset", { text: "Factory reset", label: "Factory reset", danger: true,
        confirm: "Erase all settings and Wi-Fi and restart into setup mode? This can't be undone.",
        hint: "Erases Wi-Fi and all settings, e.g. before giving the ring away." }),
    ],
  },
];

const USED = new Set(SECTIONS.flatMap((s) => s.build.toString().match(/"(\w+\/[^"]+)"/g) || [])
  .map((q) => q.slice(1, -1)));  // entities named in a section
// Edited through their own UI, or only read by the page.
const HIDDEN = new Set(["text/Time-based bands", "binary_sensor/Free weather", "text/Open-Meteo API key",
  "text/Country", "text/Home Assistant weather entity",
  "text/Home Assistant grid power sensor", "text/Home Assistant solar power sensor", "text/Home Assistant home power sensor",
  "text/Home Assistant battery power sensor", "text/Home Assistant battery level sensor",
  "switch/Grid sensor shows export as positive", "switch/Battery sensor shows charging as positive",
  "text_sensor/Display data", "sensor/Import price", "sensor/Export price"]);

function render() {
  rendered = true;
  updaters.clear();
  const app = document.querySelector("esp-app") || document.body;
  const sections = SECTIONS.map((s) => $("section", {}, $("h2", {}, s.title), s.build().flat().filter(Boolean)));
  const rest = [...ents.keys()].filter((id) => !USED.has(id) && !HIDDEN.has(id)).sort();
  if (rest.length) sections.push($("section", {}, $("h2", {}, "More"), rest.map((id) => control(id)).flat().filter(Boolean)));
  app.replaceChildren(
    $("header", {}, $("div", { class: "ring", "aria-hidden": "true" }), $("div", {},
      $("h1", {}, title), $("p", { class: "sub" }, $("span", { id: "conn" }, "Connecting…"), " · ",
        link(LINKS.guide, "Setup guide")))),
    ...sections);
}

function scheduleRender() {
  clearTimeout(renderTimer);
  renderTimer = setTimeout(render, rendered ? 50 : 400);
}

// ---- live connection ------------------------------------------------------------------------------
function connect() {
  const es = new EventSource("/events");
  const conn = (t) => { const c = document.getElementById("conn"); if (c) c.textContent = t; };
  es.addEventListener("open", () => conn("Connected"));
  es.addEventListener("error", () => conn("Reconnecting…"));
  es.addEventListener("ping", (ev) => {
    try { const c = JSON.parse(ev.data); if (c.title) title = c.title; } catch (_) { /* keep-alive */ }
    conn("Connected");
  });
  es.addEventListener("state", (ev) => {
    let x;
    try { x = JSON.parse(ev.data); } catch (_) { return; }
    if (!x.id) return;
    const known = ents.has(x.id);
    ents.set(x.id, { ...ents.get(x.id), ...x });
    if (!known || !rendered) return scheduleRender();
    for (const fn of updaters.get(x.id) || []) fn(ents.get(x.id));
  });
}

// ---- styles ---------------------------------------------------------------------------------------
document.head.append($("meta", { name: "viewport", content: "width=device-width, initial-scale=1" }));
document.head.append($("title", {}, "TinkerRing settings"));
document.head.append($("style", {}, `
:root{--ink:#1d1b19;--paper:#f6f2ea;--card:#fff;--accent:#e8731a;--muted:#6b645c;--line:#e7e0d5;--bad:#c62828}
*{box-sizing:border-box}
body{margin:0;font:16px/1.5 system-ui,-apple-system,"Segoe UI",sans-serif;color:var(--ink);background:var(--paper)}
esp-app{display:block;max-width:720px;margin:0 auto;padding:24px 16px 64px}
header{display:flex;gap:16px;align-items:center;margin-bottom:20px}
.ring{width:52px;height:52px;border-radius:50%;flex:none;background:conic-gradient(#00e65a 0 35%,#ffbe00 35% 55%,#ff5000 55% 70%,#2a2622 70%);
-webkit-mask:radial-gradient(circle,transparent 19px,#000 20px);mask:radial-gradient(circle,transparent 19px,#000 20px)}
h1{font-size:1.6rem;margin:0;letter-spacing:-.01em}
.sub{margin:0;color:var(--muted);font-size:.9rem}
section{background:var(--card);border-radius:14px;padding:18px 20px;margin:16px 0;box-shadow:0 1px 3px rgba(0,0,0,.07)}
h2{font-size:1.15rem;margin:0 0 10px}
h3{font-size:.95rem;margin:14px 0 6px}
.row{display:grid;grid-template-columns:minmax(140px,38%) 1fr;gap:4px 14px;align-items:center;padding:9px 0;border-top:1px solid var(--line)}
.row:first-of-type{border-top:0}
.row label{font-weight:500}
.ctl{display:flex;gap:8px;align-items:center;flex-wrap:wrap}
.hint{grid-column:2;margin:0;color:var(--muted);font-size:.85rem}
.note{color:var(--muted);font-size:.92rem;margin:8px 0}
input[type=text],input[type=password],input[type=number],input[type=time],select{font:inherit;padding:7px 9px;border:1px solid #cfc6b8;border-radius:8px;background:#fff;min-width:0}
.ctl input[type=text],.ctl input[type=password],.ctl select{flex:1 1 200px}
.ctl input[type=number]{width:110px}
input[type=range]{flex:1}
.uom,.ro{color:var(--muted)}
.ro{color:var(--ink)}
button{font:inherit;padding:7px 14px;border-radius:8px;border:1px solid #cfc6b8;background:#fff;cursor:pointer}
button.primary{background:var(--accent);color:#fff;border-color:var(--accent);font-weight:600}
button.danger{color:var(--bad);border-color:var(--bad)}
button.link{border:0;background:none;color:var(--accent);padding:4px 6px}
a{color:var(--accent)}
.toggle{width:20px;height:20px;accent-color:var(--accent)}
.bands table{border-collapse:collapse;width:100%}
.bands th{text-align:left;font-weight:500;color:var(--muted);font-size:.85rem;padding:4px}
.bands td{padding:3px 4px}
.bands td input{width:100%}
details{margin:8px 0}
.status-line{margin:12px 0 4px;padding:10px 12px;border-radius:8px;background:#fdf1e6;border-left:4px solid var(--accent)}
.status-line.ok{background:#eaf6ec;border-left-color:#2e9e4f}
.steps{margin:8px 0 12px;padding-left:22px}.steps li{margin:4px 0}
.displays{list-style:none;margin:8px 0;padding:0}
.displays li{padding:10px 0;border-top:1px solid var(--line)}.displays li p{margin:4px 0}
.displays li.current{background:#fff8f0}
.dhead{display:flex;align-items:center;gap:10px}.dhead .link{font-weight:600;font-size:1em;padding:0}
.badge{font-size:.8em;padding:1px 8px;border-radius:10px;background:var(--line);color:var(--muted)}
.badge.ok{background:#d8f0dd;color:#1d6b35}summary{cursor:pointer;color:var(--accent)}
.check{display:flex;gap:8px;align-items:center;margin:12px 0}
.actions{display:flex;gap:12px;align-items:center;margin-top:8px}
.status{color:var(--accent);font-weight:500}
.toast{position:fixed;left:50%;bottom:24px;transform:translateX(-50%);background:var(--ink);color:#fff;padding:10px 16px;border-radius:10px;font-size:.92rem;z-index:9;max-width:90vw}
@media(max-width:520px){.row{grid-template-columns:1fr}.hint{grid-column:1}}
`));

customElements.define("esp-app", class extends HTMLElement {});
connect();
