# Data sources and their terms

Checked 4 December 2026. These are notes for running a shop, not legal advice. Re-check each
source before you change what a unit sold through the shop fetches.

| Source | What TinkerRing uses it for | Status in firmware 1.0 |
|---|---|---|
| **Amber Electric API** | Current price, feed-in price, 12 h forecast | **On.** The buyer pastes their own token, and the device calls Amber directly with it. Tinker & Code never handles the data. |
| **Fronius Solar API (local)** | Grid, solar, load, battery | **On.** LAN-only HTTP to the buyer's own inverter. |
| **Home Assistant** | Any inverter, any weather | **On.** HA calls the `set_power` / `set_weather` actions. The device never touches a third-party service. |
| **Open-Meteo** | Weather ring, UV, place lookup (suburb/town → coordinates and time zone, once per change) | **Off by default.** The free API is for non-commercial use only, and Open-Meteo lists commercial products as commercial use. The data is CC BY 4.0 and needs attribution. Units you sell use it only when the buyer enters their own paid API key (it then calls `customer-api.open-meteo.com`). Hobby builds can set `allow_free_weather: "true"`. |
| **ARPANSA UV feed** | — | **Not used.** The site terms limit use to personal, non-commercial purposes. Commercial use needs written approval, and apps must notify ARPANSA and credit the source. Email uv.index@arpansa.gov.au before adding it. |
| **BOM** | — | **Not used.** Free BOM products are not for commercial use. Commercial use needs a paid data licence. |

Attribution is already on the setup page (`static/index.html`). If you add Open-Meteo to the
product listing, add "Weather data by Open-Meteo.com" with a link there too.

Inverters on the roadmap: Sungrow (WiNet-S local, or Modbus TCP), GoodWe (UDP), SolarEdge
(Modbus TCP), Enphase (local, token). Until then, owners of these use the Home Assistant source.
