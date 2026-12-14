#include "tinkerring.h"

#include <cmath>
#include <cstring>
#include <algorithm>

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "esphome/components/network/util.h"
#ifdef USE_TIME_TIMEZONE
#include "esphome/components/time/posix_tz.h"
#include "tz_table.h"
#endif
#ifdef USE_WIFI
#include "esphome/components/wifi/wifi_component.h"
#endif

#include <ArduinoJson.h>

#ifdef USE_API_HOMEASSISTANT_STATES
#include "esphome/components/api/api_server.h"
#endif

namespace esphome::tinkerring {

static const char *const TAG = "tinkerring";

// Option strings must match the select options in common/tinkerring-core.yaml, in the order of enum Mode.
static const char *const MODE_NAMES[] = {"Grid flow", "Solar",    "Battery",  "Price now", "Price forecast",
                                         "Weather",   "UV index", "Timer",    "Clock"};
static constexpr int MODE_COUNT = sizeof(MODE_NAMES) / sizeof(MODE_NAMES[0]);

static constexpr uint32_t STALE_MS = 15 * 60 * 1000;
// Weather and price forecast are drawn on a 12-hour clock face, so they need 12 h of data
// (plus the part of the current hour/half-hour already gone).
static constexpr int FORECAST_HOURS = 13;
static constexpr int PRICE_SLOTS = 25;  // half-hours
// Weather refreshes every 30-60 min, so it only counts as stale after missing a couple of refreshes.
static constexpr uint32_t WEATHER_STALE_MS = 3 * 60 * 60 * 1000;
static constexpr uint32_t FRONIUS_EVERY_MS = 5 * 1000;
static constexpr uint32_t AMBER_EVERY_MS = 60 * 1000;
static constexpr uint32_t WEATHER_EVERY_MS = 60 * 60 * 1000;  // hourly
static constexpr uint32_t RETRY_MS = 30 * 1000;

// RAII lock for the shared data.
class Lock {
 public:
  explicit Lock(SemaphoreHandle_t m) : m_(m) { xSemaphoreTake(m_, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(m_); }

 private:
  SemaphoreHandle_t m_;
};

static std::string sel_str(select::Select *s) {
  if (s == nullptr || !s->has_state())
    return {};
  auto ref = s->current_option();
  return std::string(ref.c_str(), ref.size());
}

static Color scale(Color c, float f) {
  f = std::clamp(f, 0.0f, 1.0f);
  return Color(c.r * f, c.g * f, c.b * f);
}

static Color blend(Color a, Color b, float t) {
  t = std::clamp(t, 0.0f, 1.0f);
  return Color(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t);
}

// 0..1 triangle-ish breathing curve.
static float breathe(uint32_t now, uint32_t period_ms) {
  float ph = (now % period_ms) / float(period_ms);
  return 0.5f - 0.5f * cosf(ph * 2.0f * float(M_PI));
}

static bool fresh(uint32_t at, uint32_t now) { return at != 0 && (now - at) < STALE_MS; }
static bool fresh_wx(uint32_t at, uint32_t now) { return at != 0 && (now - at) < WEATHER_STALE_MS; }

// ---------------------------------------------------------------------------
// setup / loop
// ---------------------------------------------------------------------------

static std::string trim_lower(const std::string &in) {
  size_t a = in.find_first_not_of(" \t"), b = in.find_last_not_of(" \t");
  std::string out = a == std::string::npos ? "" : in.substr(a, b - a + 1);
  for (auto &c : out)
    c = tolower((unsigned char) c);
  return out;
}

static std::string place_key_str(const Settings &s) {
  if (trim_lower(s.place_name).empty())
    return "";
  return trim_lower(s.place_name) + "|" + trim_lower(s.place_state) + "|" + trim_lower(s.place_country);
}

void TinkerRing::setup() {
  this->lock_ = xSemaphoreCreateMutex();
  this->place_pref_ = global_preferences->make_preference<SavedPlace>(fnv1_hash("tinkerring_place"));
  if (!this->place_pref_.load(&this->place_))
    this->place_ = SavedPlace{};
  this->place_.tz[sizeof(this->place_.tz) - 1] = 0;
  this->place_.label[sizeof(this->place_.label) - 1] = 0;
  for (auto &c : this->frame_)
    c = Color::BLACK;
  // HTTPS + JSON parsing needs a roomy stack. Priority 1 = below the main loop's work.
  xTaskCreate(TinkerRing::task_entry_, "tinkerring", 12288, this, 1, &this->task_);
  this->subscribe_ha_power_();
}

void TinkerRing::dump_config() {
  ESP_LOGCONFIG(TAG, "TinkerRing:");
  ESP_LOGCONFIG(TAG, "  LEDs: %d, current limit: %d mA", this->n_, this->max_current_ma_);
  ESP_LOGCONFIG(TAG, "  Free Open-Meteo allowed: %s", YESNO(this->allow_free_weather_));
}

void TinkerRing::loop() {
  // Copy entity values into the shared settings once a second. Entities belong to the
  // main thread, so the fetch task never touches them directly.
  static uint32_t last = 0;
  uint32_t now = millis();
  if (now - last < 1000)
    return;
  last = now;

  Settings s;
  s.amber_token = this->amber_token_->state;
  s.inverter_host = this->inverter_host_->state;
  s.place_name = this->place_name_->state;
  s.place_state = this->place_state_->state;
  s.place_country = this->place_country_->state;
  s.location = this->location_->state;
  s.weather_key = this->weather_key_->state;
  std::string inv = sel_str(this->inverter_sel_);
  s.inverter = inv.rfind("Fronius", 0) == 0     ? InverterSource::FRONIUS
               : inv == "Home Assistant"         ? InverterSource::HOME_ASSISTANT
                                                 : InverterSource::NONE;
  std::string pr = sel_str(this->price_sel_);
  s.price = pr == "Amber" ? PriceSource::AMBER : pr == "Time-based" ? PriceSource::TIME_BASED : PriceSource::OFF;
  if (s.price != this->price_source_) {
    // Switching source: drop the old source's prices so stale data never shows as current.
    this->price_source_ = s.price;
    this->tou_last_ = 0;
    Lock l(this->lock_);
    this->price_ = PriceData();
  }
  if (s.price == PriceSource::TIME_BASED)
    this->update_tou_();
#ifdef USE_API_HOMEASSISTANT_STATES
  // HA only sends a sensor when it changes, so steady readings would look stale. While HA is
  // connected and has sent at least one value, the readings are current.
  if (s.inverter == InverterSource::HOME_ASSISTANT && this->ha_seen_ && api::global_api_server != nullptr &&
      api::global_api_server->is_connected()) {
    Lock l(this->lock_);
    if (this->power_.at != 0)
      this->power_.at = now;
  }
#endif
  std::string wx = sel_str(this->weather_sel_);
  s.weather = wx == "Open-Meteo"       ? WeatherSource::OPEN_METEO
              : wx == "Home Assistant" ? WeatherSource::HOME_ASSISTANT
                                       : WeatherSource::OFF;
  {
    Lock l(this->lock_);
    this->settings_ = std::move(s);
  }

  // Flash writes and entity updates belong on the main thread.
  std::string status, tz_name;
  bool save = false;
  {
    Lock l(this->lock_);
    status = this->status_;
    save = this->place_dirty_;
    this->place_dirty_ = false;
    bool manual = !this->settings_.location.empty();
    tz_name = manual || this->place_.key == 0 ? this->forecast_tz_ : std::string(this->place_.tz);
  }
  if (save)
    this->place_pref_.save(&this->place_);
  if (this->location_status_ != nullptr && status != this->status_published_) {
    this->status_published_ = status;
    this->location_status_->publish_state(status);
  }
  this->publish_statuses_(now);

  // Re-assert the chosen timezone every minute (Home Assistant may push its own on connect).
  static uint32_t tz_last = 0;
  static std::string tz_applied;
  std::string tz = sel_str(this->tz_sel_) + "|" + tz_name;
  if (tz != tz_applied || now - tz_last > 60000) {
    tz_applied = tz;
    tz_last = now;
    this->apply_timezone();
  }
}

void TinkerRing::apply_timezone() {
#ifdef USE_TIME_TIMEZONE
  std::string tz = sel_str(this->tz_sel_);
  if (tz.empty() || tz.rfind("Auto", 0) == 0) {
    // Auto: the time zone of the owner's location (manual lat,lon wins, as it does for weather).
    std::string name;
    {
      Lock l(this->lock_);
      bool manual = !this->settings_.location.empty();
      name = manual ? this->forecast_tz_ : (this->place_.key != 0 ? std::string(this->place_.tz) : this->forecast_tz_);
    }
    if (name.empty())
      return;  // no location yet: leave it to Home Assistant / the compile-time default
    size_t lo = 0, hi = sizeof(TZ_TABLE) / sizeof(TZ_TABLE[0]);
    while (lo < hi) {
      size_t mid = (lo + hi) / 2;
      int c = strcmp(TZ_TABLE[mid].name, name.c_str());
      if (c == 0) {
        time::set_global_tz(TZ_TABLE[mid].tz);
        return;
      }
      if (c < 0)
        lo = mid + 1;
      else
        hi = mid;
    }
    ESP_LOGW(TAG, "Unknown time zone %s; choose one in Time zone", name.c_str());
    return;
  }
  time::ParsedTimezone p{};
  // POSIX offsets are positive *west* of UTC, so Australian zones are negative.
  auto au_dst = [&p](int32_t std_off) {
    p.std_offset_seconds = std_off;
    p.dst_offset_seconds = std_off - 3600;
    p.dst_start = {7200, 0, time::DSTRuleType::MONTH_WEEK_DAY, 10, 1, 0};  // 1st Sun Oct, 2:00
    p.dst_end = {10800, 0, time::DSTRuleType::MONTH_WEEK_DAY, 4, 1, 0};    // 1st Sun Apr, 3:00
  };
  auto no_dst = [&p](int32_t std_off) {
    p.std_offset_seconds = std_off;
    p.dst_offset_seconds = std_off;
    p.dst_start.type = time::DSTRuleType::NONE;
    p.dst_end.type = time::DSTRuleType::NONE;
  };
  if (tz.rfind("Melbourne", 0) == 0)
    au_dst(-36000);
  else if (tz == "Brisbane")
    no_dst(-36000);
  else if (tz == "Adelaide")
    au_dst(-34200);
  else if (tz == "Darwin")
    no_dst(-34200);
  else if (tz == "Perth")
    no_dst(-28800);
  else
    return;
  time::set_global_tz(p);
#endif
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

void TinkerRing::next_mode() {
  std::string cur = sel_str(this->mode_sel_);
  int idx = 0;
  for (int i = 0; i < MODE_COUNT; i++)
    if (cur == MODE_NAMES[i])
      idx = i;
  auto call = this->mode_sel_->make_call();
  call.set_option(MODE_NAMES[(idx + 1) % MODE_COUNT]);
  call.perform();
}

void TinkerRing::timer_start(float minutes) {
  if (minutes <= 0)
    minutes = this->timer_min_->state;
  this->timer_total_ = uint32_t(std::max(minutes, 0.1f) * 60000.0f);
  this->timer_end_ = millis() + this->timer_total_;
  this->timer_running_ = true;
  this->timer_paused_left_ = 0;
  this->timer_done_at_ = 0;
  ESP_LOGI(TAG, "Timer started: %.1f min", minutes);
}

void TinkerRing::timer_toggle() {
  uint32_t now = millis();
  if (this->timer_running_) {
    this->timer_paused_left_ = this->timer_end_ - now;
    this->timer_running_ = false;
  } else if (this->timer_paused_left_ > 0) {
    this->timer_end_ = now + this->timer_paused_left_;
    this->timer_paused_left_ = 0;
    this->timer_running_ = true;
  } else {
    this->timer_start();
  }
}

void TinkerRing::timer_cancel() {
  this->timer_running_ = false;
  this->timer_paused_left_ = 0;
  this->timer_done_at_ = 0;
}

void TinkerRing::dismiss() {
  this->note_until_ = 0;
  this->timer_done_at_ = 0;
}

void TinkerRing::notify(const std::string &hex_color, const std::string &pattern, float seconds) {
  std::string h = hex_color;
  if (!h.empty() && h[0] == '#')
    h.erase(0, 1);
  uint32_t v = 0xFFFFFF;
  if (h.size() == 6)
    v = strtoul(h.c_str(), nullptr, 16);
  this->note_color_ = Color((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF);
  this->note_pattern_ = pattern == "solid"  ? Pattern::SOLID
                        : pattern == "spin" ? Pattern::SPIN
                        : pattern == "flash" ? Pattern::FLASH
                                             : Pattern::PULSE;
  this->note_start_ = millis();
  this->note_until_ = this->note_start_ + uint32_t(std::clamp(seconds, 1.0f, 3600.0f) * 1000.0f);
}

void TinkerRing::push_power(float grid_w, float solar_w, float load_w, float battery_w, float soc) {
  Lock l(this->lock_);
  if (this->settings_.inverter != InverterSource::HOME_ASSISTANT) {
    ESP_LOGD(TAG, "set_power ignored: Solar data source is not Home Assistant");
    return;
  }
  this->power_.grid_w = grid_w;
  this->power_.solar_w = std::max(solar_w, 0.0f);
  this->power_.load_w = std::max(load_w, 0.0f);
  this->power_.battery_w = battery_w;
  this->power_.soc = (soc >= 0 && soc <= 100) ? soc : NAN;
  this->power_.at = millis();
}

void TinkerRing::push_weather(float temp_c, float uv) {
  Lock l(this->lock_);
  if (this->settings_.weather != WeatherSource::HOME_ASSISTANT) {
    ESP_LOGD(TAG, "set_weather ignored: Weather data source is not Home Assistant");
    return;
  }
  this->weather_.temp_c = temp_c;
  this->weather_.uv = uv;
  this->weather_.n = 0;  // no hourly forecast from this source
  this->weather_.at = millis();
}

// ---------------------------------------------------------------------------
// Status lines for the settings page: what each source is sending, or why it isn't
// ---------------------------------------------------------------------------

static std::string fmt_power(float w) {
  char b[16];
  float a = std::fabs(w);
  if (a < 1000)
    snprintf(b, sizeof(b), "%.0f W", a);
  else
    snprintf(b, sizeof(b), "%.1f kW", a / 1000.0f);
  return b;
}

static const char *descriptor_word(uint8_t d) {
  switch (d) {
    case D_EXTREMELY_LOW:
      return "extremely low";
    case D_VERY_LOW:
      return "very low";
    case D_LOW:
      return "low";
    case D_NEUTRAL:
      return "neutral";
    case D_HIGH:
      return "high";
    case D_SPIKE:
      return "spike";
    default:
      return "";
  }
}

void TinkerRing::publish_statuses_(uint32_t now) {
  static uint32_t last = 0;
  if (now - last < 3000)
    return;
  last = now;
  PowerData pw;
  PriceData pr;
  WeatherData wx;
  Settings s;
  std::string e_solar, e_price, e_wx;
  time_t wx_at;
  {
    Lock l(this->lock_);
    pw = this->power_;
    pr = this->price_;
    wx = this->weather_;
    s = this->settings_;
    e_solar = this->err_solar_;
    e_price = this->err_price_;
    e_wx = this->err_weather_;
    wx_at = this->wx_fetched_;
  }
  bool ha_connected = false;
#ifdef USE_API
  ha_connected = api::global_api_server != nullptr && api::global_api_server->is_connected();
#endif
  bool pw_fresh = fresh(pw.at, now), pr_fresh = fresh(pr.at, now), wx_ok = fresh_wx(wx.at, now);

  // ---- solar ----
  std::string solar;
  if (s.inverter == InverterSource::FRONIUS) {
    if (s.inverter_host.empty())
      solar = "Enter your inverter's IP address.";
    else if (!pw_fresh && !e_solar.empty())
      solar = "Can't read the inverter at " + s.inverter_host + " (" + e_solar +
              "). Check the address, and that Solar API is turned on in the inverter's settings.";
    else if (!pw_fresh)
      solar = "Connecting to the inverter...";
  } else if (s.inverter == InverterSource::HOME_ASSISTANT) {
    if (!ha_connected)
      solar = "Waiting for Home Assistant to connect. Add the ring in Home Assistant: Settings, Devices & services, ESPHome.";
    else if (!pw_fresh)
      solar = "Home Assistant is connected but hasn't sent any power readings yet. Check the sensor names, then restart the ring.";
  }
  if (solar.empty() && s.inverter != InverterSource::NONE && pw_fresh) {
    std::string r;
    auto add = [&r](const std::string &part) { r += (r.empty() ? "" : " · ") + part; };
    if (!std::isnan(pw.grid_w))
      add("Grid " + fmt_power(pw.grid_w) + (std::fabs(pw.grid_w) < 40 ? " (balanced)" : pw.grid_w > 0 ? " importing" : " exporting"));
    if (!std::isnan(pw.solar_w))
      add("Solar " + fmt_power(pw.solar_w));
    if (!std::isnan(pw.load_w))
      add("Home " + fmt_power(pw.load_w));
    if (!std::isnan(pw.soc)) {
      char b[48];
      snprintf(b, sizeof(b), "Battery %.0f%%", pw.soc);
      std::string bs = b;
      if (!std::isnan(pw.battery_w) && std::fabs(pw.battery_w) > 50)
        bs += (pw.battery_w < 0 ? ", charging " : ", discharging ") + fmt_power(pw.battery_w);
      add(bs);
    }
    solar = "Reading now: " + (r.empty() ? std::string("nothing yet") : r) + ".";
    if (std::isnan(pw.grid_w))
      solar += s.inverter == InverterSource::FRONIUS
                   ? " No grid reading: grid flow and home use need a Fronius Smart Meter."
                   : " No grid reading: Grid flow needs a grid power sensor.";
  }

  // ---- price ----
  std::string price;
  if (s.price == PriceSource::TIME_BASED) {
    if (!this->tou_ok_)
      price = "Enter your bands and press Save prices.";
    else if (!pr_fresh)
      price = "Waiting for the clock to be set from the internet...";
  } else if (s.price == PriceSource::AMBER) {
    if (s.amber_token.empty())
      price = "Paste your Amber API token.";
    else if (!pr_fresh && !e_price.empty())
      price = "Can't get prices from Amber (" + e_price + "). Check the token.";
    else if (!pr_fresh)
      price = "Connecting to Amber...";
  }
  if (price.empty() && s.price != PriceSource::OFF && pr_fresh) {
    char b[96];
    snprintf(b, sizeof(b), "Now %.1fc to import, %.1fc for export", pr.general, -pr.feed_in);
    price = b;
    const char *d = descriptor_word(pr.descriptor);
    if (s.price == PriceSource::TIME_BASED)
      price += pr.descriptor == D_VERY_LOW ? " (cheapest band)" : pr.descriptor == D_HIGH ? " (dearest band)" : "";
    else if (*d)
      price += std::string(" (Amber says ") + d + ")";
    price += ".";
  }

  // ---- weather ----
  std::string weather;
  if (s.weather == WeatherSource::OPEN_METEO) {
    if (s.weather_key.empty() && !this->allow_free_weather_)
      weather = "Paste your Open-Meteo API key.";
    else if (!wx_ok && !e_wx.empty())
      weather = "Can't get the forecast (" + e_wx + ").";
    else if (!wx_ok)
      weather = "Getting the forecast...";
  } else if (s.weather == WeatherSource::HOME_ASSISTANT) {
    if (!ha_connected)
      weather = "Waiting for Home Assistant to connect. Add the ring in Home Assistant: Settings, Devices & services, ESPHome.";
    else if (!wx_ok && !e_wx.empty())
      weather = "Home Assistant didn't send the forecast (" + e_wx + "). Check the entity name, and that the ring may perform Home Assistant actions.";
    else if (!wx_ok)
      weather = "Asking Home Assistant for the forecast...";
  }
  if (weather.empty() && s.weather != WeatherSource::OFF && wx_ok) {
    char b[120];
    int rain_h = -1;
    for (int i = 1; i < wx.n && i <= 12; i++)
      if (wx.hourly_rain[i] >= 50) {
        rain_h = i;
        break;
      }
    std::string t = "";
    if (wx_at > 0) {
      ESPTime lt = ESPTime::from_epoch_local(wx_at);
      char tb[16];
      snprintf(tb, sizeof(tb), " at %02d:%02d", lt.hour, lt.minute);
      t = tb;
    }
    snprintf(b, sizeof(b), "Forecast updated%s: %.1f°C now", t.c_str(), wx.temp_c);
    weather = b;
    if (!std::isnan(wx.uv)) {
      snprintf(b, sizeof(b), ", UV %.1f", wx.uv);
      weather += b;
    } else {
      weather += ", no UV from this source";
    }
    weather += rain_h > 0 ? ", rain likely in " + std::to_string(rain_h) + " h." : ", no rain in the next 12 h.";
  }

  // ---- which displays have data (for the settings page) ----
  char data[160];
  snprintf(data, sizeof(data),
           "{\"grid\":%d,\"solar\":%d,\"home\":%d,\"battery\":%d,\"price\":%d,\"forecast\":%d,\"weather\":%d,\"uv\":%d}",
           pw_fresh && !std::isnan(pw.grid_w), pw_fresh && !std::isnan(pw.solar_w), pw_fresh && !std::isnan(pw.load_w),
           pw_fresh && !std::isnan(pw.soc), pr_fresh, pr_fresh && pr.forecast_n > 0, wx_ok && wx.n > 0,
           wx_ok && !std::isnan(wx.uv));

  auto pub = [](text_sensor::TextSensor *t, const std::string &v) {
    if (t != nullptr && t->get_state() != v)
      t->publish_state(v);
  };
  pub(this->solar_status_, solar);
  pub(this->price_status_, price);
  pub(this->weather_status_, weather);
  pub(this->display_data_, data);
}

// ---------------------------------------------------------------------------
// Home Assistant as a data source
// ---------------------------------------------------------------------------

// Follow the owner's power sensors. Home Assistant reads this list when it connects, so a
// changed entity id takes effect after a restart (the settings page says so).
void TinkerRing::subscribe_ha_power_() {
#ifdef USE_API_HOMEASSISTANT_STATES
  if (api::global_api_server == nullptr)
    return;
  for (int k = 0; k < HA_N; k++) {
    if (this->ha_ent_[k] == nullptr || this->ha_ent_[k]->state.empty())
      continue;
    std::string eid = this->ha_ent_[k]->state;
    ESP_LOGI(TAG, "Following Home Assistant %s", eid.c_str());
    api::global_api_server->subscribe_home_assistant_state(eid, {}, [this, k](StringRef st) {
      char buf[24];
      size_t n = std::min(st.size(), sizeof(buf) - 1);
      memcpy(buf, st.c_str(), n);
      buf[n] = 0;
      char *end;
      float v = strtof(buf, &end);
      this->ha_val_[k] = end == buf ? NAN : v;  // "unavailable", "unknown" -> NAN
      this->ha_seen_ = true;
      this->apply_ha_power_();
    });
    if (k != HA_SOC)
      api::global_api_server->subscribe_home_assistant_state(eid, std::string("unit_of_measurement"),
                                                             [this, k](StringRef unit) {
                                                               this->ha_kw_[k] = unit == "kW" || unit == "KW";
                                                               this->apply_ha_power_();
                                                             });
  }
#endif
}

void TinkerRing::apply_ha_power_() {
  auto watts = [this](int k) { return std::isnan(this->ha_val_[k]) ? NAN : this->ha_val_[k] * (this->ha_kw_[k] ? 1000.0f : 1.0f); };
  float grid = watts(HA_GRID), solar = watts(HA_SOLAR), load = watts(HA_LOAD), batt = watts(HA_BATTERY);
  // TinkerRing's convention: grid + = import, battery + = discharging.
  if (this->grid_export_positive_ != nullptr && this->grid_export_positive_->state && !std::isnan(grid))
    grid = -grid;
  if (this->battery_charge_positive_ != nullptr && this->battery_charge_positive_->state && !std::isnan(batt))
    batt = -batt;
  // Fill in a missing one from the others where the sums allow it.
  if (std::isnan(load) && !std::isnan(grid) && !std::isnan(solar))
    load = grid + solar + (std::isnan(batt) ? 0.0f : batt);
  if (std::isnan(grid) && !std::isnan(load) && !std::isnan(solar))
    grid = load - solar - (std::isnan(batt) ? 0.0f : batt);
  Lock l(this->lock_);
  if (this->settings_.inverter != InverterSource::HOME_ASSISTANT)
    return;
  PowerData &p = this->power_;
  p.grid_w = grid;
  p.solar_w = std::isnan(solar) ? NAN : std::max(solar, 0.0f);
  p.load_w = std::isnan(load) ? NAN : std::max(load, 0.0f);
  p.battery_w = batt;
  float soc = this->ha_val_[HA_SOC];
  p.soc = (soc >= 0 && soc <= 100) ? soc : NAN;
  if (!std::isnan(grid) || !std::isnan(solar))
    p.at = millis();
}

bool TinkerRing::version_newer(const std::string &a, const std::string &b) {
  const char *pa = a.c_str(), *pb = b.c_str();
  if (*pa == 'v')
    pa++;
  if (*pb == 'v')
    pb++;
  for (int part = 0; part < 4; part++) {
    char *ea, *eb;
    long na = strtol(pa, &ea, 10), nb = strtol(pb, &eb, 10);
    if (na != nb)
      return na > nb;
    if (*ea != '.' && *eb != '.')
      return false;  // equal so far and both ended
    pa = *ea == '.' ? ea + 1 : ea;
    pb = *eb == '.' ? eb + 1 : eb;
  }
  return false;
}

void TinkerRing::ha_forecast_error(const std::string &err) {
  Lock l(this->lock_);
  this->err_weather_ = err.empty() ? "Home Assistant refused" : err;
}

bool TinkerRing::ha_weather_wanted() {
  Lock l(this->lock_);
  return this->settings_.weather == WeatherSource::HOME_ASSISTANT;
}

// Reply from weather.get_forecasts, trimmed by the response_template in tinkerring-core.yaml to
//   {"t":[hourly °C...], "r":[hourly rain %...], "u": current UV or null}
void TinkerRing::ha_forecast(JsonObjectConst r) {
  JsonArrayConst t = r["t"];
  JsonArrayConst rain = r["r"];
  if (t.isNull() || t.size() == 0) {
    ESP_LOGW(TAG, "Home Assistant forecast had no hourly temperatures");
    return;
  }
  WeatherData w;
  for (size_t i = 0; i < t.size() && i < size_t(FORECAST_HOURS); i++) {
    w.hourly_temp[i] = t[i] | NAN;
    w.hourly_rain[i] = rain.isNull() ? 0 : uint8_t(std::clamp<int>(rain[i] | 0, 0, 100));
    w.n = i + 1;
  }
  w.temp_c = w.hourly_temp[0];
  w.uv = r["u"] | NAN;
  w.at = millis();
  w.t0 = this->hour_start_();
  this->wx_fetched_ = this->clock_->now().timestamp;
  this->err_weather_.clear();
  ESP_LOGI(TAG, "Home Assistant forecast: %u hours, now %.1f°C, UV %.1f", w.n, w.temp_c, w.uv);
  Lock l(this->lock_);
  if (this->settings_.weather != WeatherSource::HOME_ASSISTANT)
    return;
  this->weather_ = w;
}

// ---------------------------------------------------------------------------
// Time-based prices
// ---------------------------------------------------------------------------
//
// Spec (the "Time-based bands" text entity, written by the settings page):
//   <weekday bands>|<weekend bands>
// each a ';'-separated list of "HHMM,import,export", e.g.
//   0100,22,5;0600,45,5;1000,15,2;1500,45,5|0000,22,5
// An empty weekend part means the weekday bands apply every day.

static bool parse_table(const std::string &part, TouTable &t) {
  t.n = 0;
  size_t pos = 0;
  while (pos < part.size() && t.n < MAX_TOU_BANDS) {
    size_t end = part.find(';', pos);
    if (end == std::string::npos)
      end = part.size();
    std::string row = part.substr(pos, end - pos);
    pos = end + 1;
    if (row.empty())
      continue;
    unsigned hhmm;
    float imp, exp;
    if (sscanf(row.c_str(), "%u,%f,%f", &hhmm, &imp, &exp) != 3)
      return false;
    unsigned h = hhmm / 100, m = hhmm % 100;
    if (h > 23 || m > 59)
      return false;
    t.bands[t.n++] = TouBand{uint16_t(h * 60 + m), imp, exp};
  }
  std::sort(t.bands, t.bands + t.n, [](const TouBand &a, const TouBand &b) { return a.start_min < b.start_min; });
  return t.n > 0;
}

bool TinkerRing::parse_tou_(const std::string &spec, TouTable &weekday, TouTable &weekend) {
  size_t bar = spec.find('|');
  if (!parse_table(spec.substr(0, bar), weekday))
    return false;
  std::string we = bar == std::string::npos ? "" : spec.substr(bar + 1);
  if (we.empty() || !parse_table(we, weekend))
    weekend = weekday;
  return true;
}

static const TouBand &band_at(const TouTable &t, int minute) {
  // The band that started most recently; before the first start, the last band is still running.
  const TouBand *b = &t.bands[t.n - 1];
  for (int i = 0; i < t.n; i++)
    if (t.bands[i].start_min <= minute)
      b = &t.bands[i];
  return *b;
}

// Colour by rank within the day's bands: cheapest green, dearest red, anything between amber.
static uint8_t band_descriptor(const TouTable &t, float import_c) {
  float lo = t.bands[0].import_c, hi = lo;
  for (int i = 1; i < t.n; i++) {
    lo = std::min(lo, t.bands[i].import_c);
    hi = std::max(hi, t.bands[i].import_c);
  }
  if (hi - lo < 0.05f)
    return D_NEUTRAL;
  if (import_c <= lo + 0.05f)
    return D_VERY_LOW;
  if (import_c >= hi - 0.05f)
    return D_HIGH;
  return D_NEUTRAL;
}

void TinkerRing::update_tou_() {
  uint32_t now = millis();
  const std::string &spec = this->tou_bands_->state;
  if (spec != this->tou_spec_) {
    this->tou_spec_ = spec;
    this->tou_ok_ = parse_tou_(spec, this->tou_weekday_, this->tou_weekend_);
    if (!this->tou_ok_ && !spec.empty())
      ESP_LOGW(TAG, "Time-based bands not understood: '%s'", spec.c_str());
    this->tou_last_ = 0;
  }
  if (this->tou_last_ != 0 && now - this->tou_last_ < 30000)
    return;
  this->tou_last_ = now;
  ESPTime t = this->clock_->now();
  if (!this->tou_ok_ || !t.is_valid())
    return;  // no bands yet, or no clock: the price modes show "no data"

  PriceData p;
  auto table_for = [this](const ESPTime &lt) -> const TouTable & {
    bool weekend = lt.day_of_week == 1 || lt.day_of_week == 7;  // 1 = Sunday, 7 = Saturday
    return weekend ? this->tou_weekend_ : this->tou_weekday_;
  };
  {
    const TouTable &tab = table_for(t);
    const TouBand &b = band_at(tab, t.hour * 60 + t.minute);
    p.general = b.import_c;
    p.feed_in = -b.export_c;  // Amber's sign: positive = exporting costs you
    p.descriptor = band_descriptor(tab, b.import_c);
  }
  // One slot per half hour, now first, like Amber's forecast.
  int n = PRICE_SLOTS;
  for (int i = 0; i < n; i++) {
    ESPTime lt = ESPTime::from_epoch_local(t.timestamp + time_t(i) * 1800);
    const TouTable &tab = table_for(lt);
    const TouBand &b = band_at(tab, lt.hour * 60 + lt.minute);
    p.forecast[i] = b.import_c;
    p.forecast_desc[i] = band_descriptor(tab, b.import_c);
  }
  p.forecast_n = n;
  p.at = millis();
  Lock l(this->lock_);
  this->price_ = p;
}

PriceData TinkerRing::locked_price_() {
  Lock l(this->lock_);
  return this->price_;
}

PowerData TinkerRing::locked_power_() {
  Lock l(this->lock_);
  return this->power_;
}

// ---------------------------------------------------------------------------
// Background fetching
// ---------------------------------------------------------------------------

void TinkerRing::task_entry_(void *self) { static_cast<TinkerRing *>(self)->task_loop_(); }

Settings TinkerRing::snapshot_settings_() {
  Lock l(this->lock_);
  return this->settings_;
}

void TinkerRing::task_loop_() {
  uint32_t next_inv = 0, next_amber = 0, next_wx = 0, next_place = 0;
  std::string last_token, last_loc;
  vTaskDelay(pdMS_TO_TICKS(3000));

  while (true) {
    vTaskDelay(pdMS_TO_TICKS(250));
    if (!network::is_connected())
      continue;
    Settings s = this->snapshot_settings_();
    uint32_t now = millis();

    if (this->force_refresh_) {
      this->force_refresh_ = false;
      next_inv = next_amber = next_wx = now;
    }
    if (s.amber_token != last_token) {
      last_token = s.amber_token;
      next_amber = now;
    }
    std::string loc_key = place_key_str(s) + "|" + s.location + "|" + s.weather_key;
    if (loc_key != last_loc) {
      last_loc = loc_key;
      next_wx = next_place = now;
    }

    if (s.inverter == InverterSource::FRONIUS && !s.inverter_host.empty() && int32_t(now - next_inv) >= 0) {
      bool ok = this->fetch_fronius_(s);
      next_inv = now + (ok ? FRONIUS_EVERY_MS : RETRY_MS);
      Lock l(this->lock_);
      this->err_solar_ = ok ? "" : (this->last_http_err_.empty() ? std::string("unexpected answer") : this->last_http_err_);
    }

    if (s.price == PriceSource::AMBER && !s.amber_token.empty() && int32_t(now - next_amber) >= 0) {
      bool ok = this->fetch_amber_sites_(s) && this->fetch_amber_prices_(s);
      {
        Lock l(this->lock_);
        this->err_price_ = ok ? "" : (this->last_http_err_.empty() ? std::string("unexpected answer") : this->last_http_err_);
      }
      next_amber = millis() + (ok ? AMBER_EVERY_MS : RETRY_MS);
    }

    bool weather_allowed = !s.weather_key.empty() || this->allow_free_weather_;

    // Find the owner's place once (for weather and the time zone), whatever the weather source.
    std::string pkey = place_key_str(s);
    uint32_t pk = pkey.empty() ? 0 : fnv1_hash(pkey);
    if (!s.location.empty()) {
      float la, lo;
      if (sscanf(s.location.c_str(), "%f , %f", &la, &lo) == 2) {
        char m[96];
        snprintf(m, sizeof(m), "Using %.3f, %.3f (location override)", la, lo);
        this->set_status_(m);
      } else {
        this->set_status_("Location override should look like -37.81,144.96");
      }
    } else if (pk == 0) {
      this->set_status_("Enter your suburb or town");
    } else if (pk == this->place_.key) {
      char m[140];
      snprintf(m, sizeof(m), "%s (%.3f, %.3f)", this->place_.label, this->place_.lat, this->place_.lon);
      this->set_status_(m);
    } else if (pk == this->place_failed_key_) {
      // status already says why
    } else if (!weather_allowed) {
      this->set_status_("Looking up a place needs an Open-Meteo key, or enter latitude and longitude");
    } else if (int32_t(now - next_place) >= 0) {
      this->set_status_("Searching...");
      bool ok = this->find_place_(s, pkey);
      next_place = millis() + (ok ? 0 : 30 * 1000);
      if (ok)
        next_wx = millis();
    }
    if (s.weather == WeatherSource::OPEN_METEO && weather_allowed && int32_t(now - next_wx) >= 0) {
      bool located = this->resolve_location_(s);
      bool ok = located && this->fetch_weather_(s);
      {
        Lock l(this->lock_);
        this->err_weather_ = ok ? "" : !located ? "set your location" : (this->last_http_err_.empty() ? std::string("unexpected answer") : this->last_http_err_);
      }
      next_wx = millis() + (ok ? WEATHER_EVERY_MS : 5 * 60 * 1000);
    }
  }
}

bool TinkerRing::http_get_(const std::string &url, const std::vector<http_request::Header> &headers,
                           std::string &out, size_t max_len) {
  out.clear();
  auto c = this->http_->get(url, headers);
  if (c == nullptr) {
    ESP_LOGW(TAG, "GET failed: %s", url.c_str());
    this->last_http_err_ = "no answer";
    return false;
  }
  this->last_http_err_.clear();
  if (c->status_code != 200) {
    ESP_LOGW(TAG, "GET %s -> HTTP %d", url.c_str(), c->status_code);
    this->last_http_err_ = c->status_code == 401 || c->status_code == 403 ? "key or token was rejected"
                                                                          : "HTTP " + std::to_string(c->status_code);
    c->end();
    return false;
  }
  if (c->content_length > 0)
    out.reserve(std::min(c->content_length, max_len));
  uint8_t buf[512];
  uint32_t start = millis();
  while (out.size() < max_len) {
    int n = c->read(buf, sizeof(buf));
    if (n > 0) {
      out.append(reinterpret_cast<char *>(buf), n);
      start = millis();
      continue;
    }
    if (n < 0 || c->is_read_complete() || millis() - start > 10000)
      break;
    vTaskDelay(pdMS_TO_TICKS(5));
  }
  c->end();
  if (out.size() >= max_len) {
    ESP_LOGW(TAG, "Response too large from %s", url.c_str());
    return false;
  }
  return !out.empty();
}

bool TinkerRing::fetch_fronius_(const Settings &s) {
  std::string host = s.inverter_host;
  if (host.find("://") == std::string::npos)
    host = "http://" + host;
  while (!host.empty() && host.back() == '/')
    host.pop_back();
  std::string body;
  if (!this->http_get_(host + "/solar_api/v1/GetPowerFlowRealtimeData.fcgi", {}, body, 8192))
    return false;

  JsonDocument doc;
  if (deserializeJson(doc, body)) {
    ESP_LOGW(TAG, "Fronius: bad JSON");
    return false;
  }
  JsonObject site = doc["Body"]["Data"]["Site"];
  if (site.isNull())
    return false;
  float soc = NAN;
  for (JsonPair inv : doc["Body"]["Data"]["Inverters"].as<JsonObject>()) {
    if (!inv.value()["SOC"].isNull())
      soc = inv.value()["SOC"].as<float>();
  }
  Lock l(this->lock_);
  // Fronius sends null for what it can't measure: grid and load need a Fronius Smart Meter,
  // P_Akku needs a battery. Those stay NAN ("no data"); PV is also null at night, which means 0.
  this->power_.grid_w = site["P_Grid"] | NAN;                   // + import
  this->power_.solar_w = std::max(site["P_PV"] | 0.0f, 0.0f);
  float load = site["P_Load"] | NAN;                            // reported negative
  this->power_.load_w = std::isnan(load) ? NAN : std::fabs(load);
  this->power_.battery_w = site["P_Akku"] | NAN;                // + discharge
  this->power_.soc = soc;
  this->power_.at = millis();
  return true;
}

bool TinkerRing::fetch_amber_sites_(const Settings &s) {
  {
    Lock l(this->lock_);
    if (!this->amber_site_id_.empty() && this->amber_site_for_token_ == s.amber_token)
      return true;
  }
  std::vector<http_request::Header> h = {{"Authorization", "Bearer " + s.amber_token},
                                         {"Accept", "application/json"}};
  std::string body;
  if (!this->http_get_("https://api.amber.com.au/v1/sites", h, body, 16384))
    return false;
  JsonDocument filter;
  filter[0]["id"] = true;
  filter[0]["status"] = true;
  JsonDocument doc;
  if (deserializeJson(doc, body, DeserializationOption::Filter(filter)))
    return false;
  std::string chosen;
  for (JsonObject site : doc.as<JsonArray>()) {
    const char *id = site["id"] | "";
    const char *status = site["status"] | "";
    if (chosen.empty() || strcmp(status, "active") == 0)
      chosen = id;
    if (strcmp(status, "active") == 0)
      break;
  }
  if (chosen.empty()) {
    ESP_LOGW(TAG, "Amber: no sites on this token");
    return false;
  }
  ESP_LOGI(TAG, "Amber site: %s", chosen.c_str());
  Lock l(this->lock_);
  this->amber_site_id_ = chosen;
  this->amber_site_for_token_ = s.amber_token;
  return true;
}

uint8_t TinkerRing::parse_descriptor_(const char *s) {
  if (s == nullptr)
    return D_UNKNOWN;
  if (!strcmp(s, "extremelyLow"))
    return D_EXTREMELY_LOW;
  if (!strcmp(s, "veryLow"))
    return D_VERY_LOW;
  if (!strcmp(s, "low"))
    return D_LOW;
  if (!strcmp(s, "neutral"))
    return D_NEUTRAL;
  if (!strcmp(s, "high"))
    return D_HIGH;
  if (!strcmp(s, "spike"))
    return D_SPIKE;
  return D_UNKNOWN;
}

bool TinkerRing::fetch_amber_prices_(const Settings &s) {
  std::string site;
  {
    Lock l(this->lock_);
    site = this->amber_site_id_;
  }
  std::vector<http_request::Header> h = {{"Authorization", "Bearer " + s.amber_token},
                                         {"Accept", "application/json"}};
  std::string body;
  // Current interval plus the next 12 hours of half-hours, for the clock-face forecast.
  std::string url = "https://api.amber.com.au/v1/sites/" + site + "/prices/current?next=" +
                    std::to_string(PRICE_SLOTS - 1) + "&previous=0&resolution=30";
  if (!this->http_get_(url, h, body, 64 * 1024))
    return false;

  JsonDocument filter;
  filter[0]["type"] = true;
  filter[0]["channelType"] = true;
  filter[0]["perKwh"] = true;
  filter[0]["descriptor"] = true;
  filter[0]["spikeStatus"] = true;
  filter[0]["renewables"] = true;
  JsonDocument doc;
  auto err = deserializeJson(doc, body, DeserializationOption::Filter(filter));
  body.clear();
  body.shrink_to_fit();
  if (err) {
    ESP_LOGW(TAG, "Amber: JSON error %s", err.c_str());
    return false;
  }

  PriceData p;
  for (JsonObject iv : doc.as<JsonArray>()) {
    const char *ch = iv["channelType"] | "";
    const char *type = iv["type"] | "";
    float kwh = iv["perKwh"] | NAN;
    bool current = strcmp(type, "CurrentInterval") == 0;
    if (!strcmp(ch, "general")) {
      if (current) {
        p.general = kwh;
        p.descriptor = parse_descriptor_(iv["descriptor"] | "");
        p.spike = strcmp(iv["spikeStatus"] | "none", "spike") == 0;
        p.renewables = iv["renewables"] | NAN;
      }
      if (p.forecast_n < PRICE_SLOTS) {
        p.forecast[p.forecast_n] = kwh;
        p.forecast_desc[p.forecast_n] = parse_descriptor_(iv["descriptor"] | "");
        p.forecast_n++;
      }
    } else if (!strcmp(ch, "feedIn") && current) {
      p.feed_in = kwh;
    }
  }
  if (std::isnan(p.general))
    return false;
  p.at = millis();
  ESP_LOGD(TAG, "Amber: %.1f c/kWh (feed-in %.1f), %u forecast slots", p.general, p.feed_in, p.forecast_n);
  Lock l(this->lock_);
  this->price_ = p;
  return true;
}

bool TinkerRing::resolve_location_(const Settings &s) {
  // Manual "lat,lon" wins over the place.
  if (!s.location.empty()) {
    float la, lo;
    if (sscanf(s.location.c_str(), "%f , %f", &la, &lo) == 2) {
      Lock l(this->lock_);
      this->lat_ = la;
      this->lon_ = lo;
      return true;
    }
    return false;
  }
  Lock l(this->lock_);
  std::string pkey = place_key_str(s);
  if (pkey.empty() || fnv1_hash(pkey) != this->place_.key)
    return false;
  this->lat_ = this->place_.lat;
  this->lon_ = this->place_.lon;
  return true;
}

void TinkerRing::set_status_(const std::string &msg) {
  Lock l(this->lock_);
  this->status_ = msg;
}

static std::string url_encode(const std::string &in) {
  static const char *hex = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : in) {
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += char(c);
    } else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  }
  return out;
}

// "VIC", "Vic", "Victoria", "nsw", "New South Wales", "Calif" all match their state.
static bool state_matches(const std::string &admin1, const std::string &want) {
  if (want.empty())
    return true;
  std::string a = trim_lower(admin1);
  if (a.rfind(want, 0) == 0)
    return true;
  std::string initials;
  bool start = true;
  for (char c : a) {
    if (c == ' ' || c == '-') {
      start = true;
    } else if (start) {
      initials += c;
      start = false;
    }
  }
  if (initials == want)
    return true;
  return want == "qld" && a == "queensland";
}

// Search Open-Meteo for the owner's suburb/town in their country, narrowed by state.
// Returns false only for a network problem (retry later); "not found" is a final answer.
bool TinkerRing::find_place_(const Settings &s, const std::string &key) {
  std::string name = s.place_name;
  size_t a = name.find_first_not_of(' '), b = name.find_last_not_of(' ');
  name = name.substr(a, b - a + 1);
  std::string country = trim_lower(s.place_country);
  for (auto &c : country)
    c = toupper((unsigned char) c);
  std::string url = s.weather_key.empty() ? "https://geocoding-api.open-meteo.com/v1/search?name="
                                          : "https://customer-geocoding-api.open-meteo.com/v1/search?name=";
  url += url_encode(name) + "&count=10&language=en&format=json";
  if (country.size() == 2)
    url += "&countryCode=" + country;
  if (!s.weather_key.empty())
    url += "&apikey=" + s.weather_key;
  std::string body;
  if (!this->http_get_(url, {}, body, 16384)) {
    this->set_status_("Couldn't reach the place search; trying again shortly");
    return false;
  }
  JsonDocument doc;
  if (deserializeJson(doc, body)) {
    this->set_status_("Place search gave an unreadable answer; trying again shortly");
    return false;
  }
  std::string want_state = trim_lower(s.place_state);
  std::string want_name = trim_lower(name);
  JsonObject best;
  for (JsonObject r : doc["results"].as<JsonArray>()) {
    if (!state_matches(r["admin1"] | "", want_state))
      continue;
    if (best.isNull())
      best = r;  // results come most relevant first
    if (trim_lower(r["name"] | "") == want_name) {
      best = r;  // an exact name beats a partial one
      break;
    }
  }
  uint32_t pk = fnv1_hash(key);
  if (best.isNull()) {
    std::string m = "Not found: \"" + name + "\"";
    if (!want_state.empty())
      m += ", " + s.place_state;
    m += country.empty() ? "" : " in " + country;
    m += ". Check the spelling, try a nearby town, or enter latitude and longitude.";
    ESP_LOGW(TAG, "%s", m.c_str());
    Lock l(this->lock_);
    this->status_ = m;
    this->place_failed_key_ = pk;
    return true;
  }
  SavedPlace p{};
  p.key = pk;
  p.lat = best["latitude"] | NAN;
  p.lon = best["longitude"] | NAN;
  snprintf(p.tz, sizeof(p.tz), "%s", best["timezone"] | "");
  std::string label = best["name"] | "?";
  const char *admin1 = best["admin1"] | "";
  if (*admin1)
    label += std::string(", ") + admin1;
  const char *cn = best["country"] | "";
  if (*cn)
    label += std::string(", ") + cn;
  snprintf(p.label, sizeof(p.label), "%s", label.c_str());
  ESP_LOGI(TAG, "Location: %s (%.3f, %.3f), time zone %s", p.label, p.lat, p.lon, p.tz);
  Lock l(this->lock_);
  this->place_ = p;
  this->place_dirty_ = true;
  this->place_failed_key_ = 0;
  return true;
}

bool TinkerRing::fetch_weather_(const Settings &s) {
  float la, lo;
  {
    Lock l(this->lock_);
    la = this->lat_;
    lo = this->lon_;
  }
  if (std::isnan(la))
    return false;
  char q[256];
  snprintf(q, sizeof(q),
           "/v1/forecast?latitude=%.3f&longitude=%.3f&current=temperature_2m,uv_index"
           "&hourly=temperature_2m,precipitation_probability&forecast_hours=%d&timezone=auto",
           la, lo, FORECAST_HOURS);
  std::string url = s.weather_key.empty() ? std::string("https://api.open-meteo.com") + q
                                          : std::string("https://customer-api.open-meteo.com") + q +
                                                "&apikey=" + s.weather_key;
  std::string body;
  if (!this->http_get_(url, {}, body, 16384))
    return false;
  JsonDocument doc;
  if (deserializeJson(doc, body))
    return false;
  WeatherData w;
  w.temp_c = doc["current"]["temperature_2m"] | NAN;
  w.uv = doc["current"]["uv_index"] | NAN;
  JsonArray t = doc["hourly"]["temperature_2m"];
  JsonArray r = doc["hourly"]["precipitation_probability"];
  for (size_t i = 0; i < t.size() && i < size_t(FORECAST_HOURS); i++) {
    w.hourly_temp[i] = t[i] | NAN;
    w.hourly_rain[i] = r[i] | 0;
    w.n = i + 1;
  }
  if (std::isnan(w.temp_c))
    return false;
  w.at = millis();
  w.t0 = this->hour_start_();  // Open-Meteo's hourly list starts at the current local hour
  this->wx_fetched_ = this->clock_->now().timestamp;
  ESP_LOGI(TAG, "Open-Meteo forecast: %u hours, now %.1f°C, UV %.1f", w.n, w.temp_c, w.uv);
  Lock l(this->lock_);
  this->weather_ = w;
  this->forecast_tz_ = doc["timezone"] | "";  // the time zone for a manual "lat,lon"
  return true;
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

Color TinkerRing::descriptor_color_(uint8_t d) {
  switch (d) {
    case D_EXTREMELY_LOW:
      return Color(0, 170, 255);
    case D_VERY_LOW:
      return Color(0, 230, 90);
    case D_LOW:
      return Color(130, 230, 0);
    // The strip applies gamma 2.8, which shrinks small green values: these show as yellow and
    // a clear orange. Red is kept for real price spikes.
    case D_NEUTRAL:
      return Color(255, 215, 0);
    case D_HIGH:
      return Color(255, 150, 0);
    case D_SPIKE:
      return Color(255, 0, 0);
    default:
      return Color(160, 160, 160);
  }
}

Color TinkerRing::temp_color_(float c) {
  // 0°C deep blue -> 15 teal -> 22 green -> 28 orange -> 36+ red/magenta
  struct Stop {
    float t;
    Color c;
  };
  static const Stop stops[] = {{0, Color(20, 40, 255)},  {10, Color(0, 150, 255)}, {16, Color(0, 220, 160)},
                               {22, Color(80, 230, 0)},  {28, Color(255, 140, 0)}, {34, Color(255, 20, 0)},
                               {42, Color(255, 0, 120)}};
  if (std::isnan(c))
    return Color(60, 60, 60);
  if (c <= stops[0].t)
    return stops[0].c;
  for (size_t i = 1; i < sizeof(stops) / sizeof(stops[0]); i++)
    if (c <= stops[i].t)
      return blend(stops[i - 1].c, stops[i].c, (c - stops[i - 1].t) / (stops[i].t - stops[i - 1].t));
  return stops[6].c;
}

Color TinkerRing::uv_color_(float uv) {
  // WHO UV index bands.
  if (uv < 3)
    return Color(40, 200, 40);
  if (uv < 6)
    return Color(255, 210, 0);
  if (uv < 8)
    return Color(255, 110, 0);
  if (uv < 11)
    return Color(255, 0, 0);
  return Color(170, 0, 255);
}

void TinkerRing::clear_() {
  for (auto &c : this->frame_)
    c = Color::BLACK;
}

void TinkerRing::put_(int i, Color c) { this->frame_[((i % this->n_) + this->n_) % this->n_] = c; }

void TinkerRing::add_(int i, Color c) {
  Color &d = this->frame_[((i % this->n_) + this->n_) % this->n_];
  d = Color(std::min(255, d.r + c.r), std::min(255, d.g + c.g), std::min(255, d.b + c.b));
}

void TinkerRing::fill_fraction_(float frac, Color c, Color bg) {
  float lit = std::clamp(frac, 0.0f, 1.0f) * this->n_;
  for (int i = 0; i < this->n_; i++) {
    float f = std::clamp(lit - i, 0.0f, 1.0f);
    this->put_(i, blend(bg, c, f));
  }
}

Mode TinkerRing::current_mode_() {
  std::string cur = sel_str(this->mode_sel_);
  for (int i = 0; i < MODE_COUNT; i++)
    if (cur == MODE_NAMES[i])
      return Mode(i);
  return Mode::CLOCK;
}

void TinkerRing::draw_status_(uint32_t now) {
  bool ap = false;
#ifdef USE_WIFI
  ap = wifi::global_wifi_component != nullptr && wifi::global_wifi_component->is_ap_active();
#endif
  this->clear_();
  if (ap) {
    // Setup hotspot is up: slow purple breathing, "connect to me".
    Color c = scale(Color(140, 0, 255), 0.15f + 0.6f * breathe(now, 3000));
    for (int i = 0; i < this->n_; i++)
      this->put_(i, c);
  } else {
    // Joining Wi-Fi: blue comet.
    int head = (now / 60) % this->n_;
    for (int k = 0; k < 6; k++)
      this->put_(head - k, scale(Color(0, 80, 255), 1.0f - k / 6.0f));
  }
}

void TinkerRing::draw_stale_marker_(uint32_t now) {
  // A slow red blink at 6 o'clock = "this mode has no fresh data".
  if ((now / 700) % 2)
    this->put_(this->n_ / 2, Color(120, 0, 0));
}

void TinkerRing::draw_grid_(uint32_t now, const PowerData &p) {
  float full = std::max(this->full_scale_->state, 0.5f) * 1000.0f;
  float w = p.grid_w;
  this->clear_();
  if (std::isnan(w))
    return;
  if (std::fabs(w) < 40.0f) {
    // Balanced / self-consuming: one soft white pixel at the top.
    this->put_(0, scale(Color(255, 255, 255), 0.15f + 0.35f * breathe(now, 4000)));
    return;
  }
  bool exporting = w < 0;
  float frac = std::clamp(std::fabs(w) / full, 0.0f, 1.0f);
  Color c = exporting ? Color(0, 230, 70) : Color(255, 25, 0);
  float lit = std::max(frac * this->n_, 1.0f);
  int n = int(ceilf(lit));
  // Export fills clockwise from 12, import fills anticlockwise.
  int ring_n = this->n_;
  auto idx = [exporting, ring_n](int k) { return exporting ? k : (ring_n - k) % ring_n; };
  for (int k = 0; k < n; k++) {
    float f = std::clamp(lit - k, 0.0f, 1.0f);
    this->put_(idx(k), scale(c, 0.35f * f));
  }
  // A bright pulse runs along the lit arc in the direction of flow; faster with more power.
  float speed = 3.0f + 15.0f * frac;  // LEDs per second
  float pos = fmodf(now / 1000.0f * speed, float(n) + 2.0f);
  for (int k = 0; k < n; k++) {
    float d = pos - k;
    if (d >= 0 && d < 3) {
      float f = std::clamp(lit - k, 0.0f, 1.0f);
      this->put_(idx(k), blend(scale(c, 0.35f * f), c, (1.0f - d / 3.0f) * f));
    }
  }
  if (frac >= 1.0f && (now / 400) % 2)  // over full scale: blink the top LED white
    this->put_(0, Color(255, 255, 255));
}

void TinkerRing::draw_solar_(uint32_t now, const PowerData &p) {
  float full = std::max(this->full_scale_->state, 0.5f) * 1000.0f;
  this->clear_();
  if (std::isnan(p.solar_w))
    return;
  if (p.solar_w < 15.0f) {
    // Night: a small moon at the top.
    this->put_(0, Color(20, 30, 90));
    return;
  }
  this->fill_fraction_(p.solar_w / full, Color(255, 150, 0), Color::BLACK);
  // House load marker: white dot where consumption sits on the same scale.
  if (std::isnan(p.load_w))
    return;
  int load_led = std::clamp(int(p.load_w / full * this->n_), 0, this->n_ - 1);
  float b = p.load_w > p.solar_w ? 0.4f + 0.6f * breathe(now, 1200) : 1.0f;  // breathing = load beats solar
  this->put_(load_led, scale(Color(255, 255, 255), b));
}

void TinkerRing::draw_battery_(uint32_t now, const PowerData &p) {
  float soc = std::isnan(p.soc) ? 0 : p.soc;
  Color c = soc < 20 ? Color(255, 20, 0) : soc < 50 ? blend(Color(255, 120, 0), Color(255, 220, 0), (soc - 20) / 30)
                                                    : blend(Color(160, 230, 0), Color(0, 230, 80), (soc - 50) / 50);
  this->clear_();
  float lit = std::max(soc / 100.0f * this->n_, 1.0f);
  for (int i = 0; i < this->n_; i++)
    this->put_(i, scale(c, 0.45f * std::clamp(lit - i, 0.0f, 1.0f)));
  if (std::fabs(p.battery_w) > 50.0f) {
    bool charging = p.battery_w < 0;
    int n = int(ceilf(lit));
    float pos = fmodf(now / 1000.0f * 8.0f, float(n));
    int k = charging ? int(pos) : n - 1 - int(pos);  // charging climbs, discharging falls
    this->put_(k, c);
  }
}

void TinkerRing::draw_price_(uint32_t now, const PriceData &p) {
  this->clear_();
  float scale_c = std::max(this->price_scale_->state, 5.0f);
  if (p.general <= 0.0f) {
    // Negative or free power: whole ring breathes blue, "use power now".
    Color c = scale(Color(0, 120, 255), 0.25f + 0.75f * breathe(now, 2500));
    for (int i = 0; i < this->n_; i++)
      this->put_(i, c);
  } else if (p.spike || p.descriptor == D_SPIKE) {
    Color c = (now / 300) % 2 ? Color(255, 0, 0) : Color(40, 0, 0);
    for (int i = 0; i < this->n_; i++)
      this->put_(i, c);
  } else {
    Color c = descriptor_color_(p.descriptor);
    this->fill_fraction_(std::max(p.general / scale_c, 1.0f / this->n_), c, Color::BLACK);
  }
  // Exporting would cost money (Amber feed-in price above zero): magenta tick at 6 o'clock.
  if (!std::isnan(p.feed_in) && p.feed_in > 0.0f && (now / 500) % 2)
    this->put_(this->n_ / 2, Color(255, 0, 180));
}

// Forecast modes use the ring as a 12-hour clock face: the LED at 3 o'clock shows 3:00. "Now" is
// where the hour hand would be and pulses white; clockwise from it run the next 12 hours, and the
// LED just behind it stays dark to mark where the forecast ends. Returns false if the time is unknown.
time_t TinkerRing::hour_start_() {
  ESPTime t = this->clock_->now();
  return t.is_valid() ? t.timestamp - t.minute * 60 - t.second : 0;
}

bool TinkerRing::clock_face_(ClockFace &f) {
  ESPTime t = this->clock_->now();
  if (!t.is_valid())
    return false;
  f.led_min = 720.0f / this->n_;
  f.face_min = (t.hour % 12) * 60 + t.minute + t.second / 60.0f;
  f.minute = t.minute;
  f.epoch = t.timestamp;
  f.now_led = int(lroundf(f.face_min / f.led_min)) % this->n_;
  return true;
}

// Minutes from now until LED i's time on the face (0 for the now LED, <0 for the end-marker gap).
float TinkerRing::face_ahead_(const ClockFace &f, int i) {
  int k = ((i - f.now_led) % this->n_ + this->n_) % this->n_;
  if (k == 0)
    return 0;
  if (k == this->n_ - 1)
    return -1;
  return fmodf(i * f.led_min - f.face_min + 1440.0f, 720.0f);
}

static Color now_pulse(Color data, uint32_t now) {
  return blend(data, Color(255, 255, 255), 0.7f * breathe(now, 1600));
}

void TinkerRing::draw_forecast_(uint32_t now, const PriceData &p) {
  this->clear_();
  ClockFace f;
  if (!this->clock_face_(f) || p.forecast_n == 0)
    return;
  for (int i = 0; i < this->n_; i++) {
    float ahead = this->face_ahead_(f, i);
    if (ahead < 0)
      continue;
    int slot = int(((f.minute % 30) + ahead) / 30.0f);  // 0 = the current half-hour
    if (slot >= p.forecast_n)
      continue;
    Color c = p.forecast[slot] <= 0                    ? Color(0, 120, 255)
              : p.forecast_desc[slot] != D_UNKNOWN ? descriptor_color_(p.forecast_desc[slot])
                                                   : Color(120, 120, 120);
    this->put_(i, ahead == 0 ? now_pulse(c, now) : scale(c, 0.45f));
  }
}

void TinkerRing::draw_weather_(uint32_t now, const WeatherData &w) {
  this->clear_();
  if (w.n == 0) {
    // Only a current temperature (e.g. pushed from Home Assistant): fill by temperature, 0..40°C.
    this->fill_fraction_(std::clamp(w.temp_c / 40.0f, 0.04f, 1.0f), temp_color_(w.temp_c), Color::BLACK);
    return;
  }
  // 12-hour clock face (see clock_face_): each LED shows the hour it falls in.
  ClockFace f;
  if (!this->clock_face_(f))
    return;
  for (int i = 0; i < this->n_; i++) {
    float ahead = this->face_ahead_(f, i);
    if (ahead < 0)
      continue;
    int h = w.t0 != 0 ? int(floorf((float(f.epoch - w.t0) + ahead * 60.0f) / 3600.0f))
                      : int((f.minute + ahead) / 60.0f);  // 0 = the forecast's first hour
    if (h < 0 || h >= w.n)
      continue;
    Color c = temp_color_(w.hourly_temp[h]);
    if (ahead == 0) {
      this->put_(i, now_pulse(c, now));
      continue;
    }
    c = scale(c, 0.4f);
    if (w.hourly_rain[h] >= 50) {
      float tw = breathe(now + i * 137, 1800);  // staggered so rain "twinkles"
      c = blend(c, Color(80, 120, 255), 0.6f * tw);
    }
    this->put_(i, c);
  }
}

void TinkerRing::draw_uv_(uint32_t now, const WeatherData &w) {
  this->clear_();
  float uv = std::isnan(w.uv) ? 0 : w.uv;
  if (uv < 0.5f) {
    this->put_(0, Color(0, 40, 0));
    return;
  }
  // UV 0..12 spread over the ring, each LED coloured by the WHO band it sits in (12 = full ring).
  float per = this->n_ / 12.0f;
  float lit = std::min(uv * per, float(this->n_));
  for (int i = 0; i < this->n_; i++) {
    float f = std::clamp(lit - i, 0.0f, 1.0f);
    if (f > 0)
      this->put_(i, scale(uv_color_((i + 0.5f) / per), 0.5f * f));
  }
  // Brightest LED marks the current level; pulse when protection is needed (UV >= 3).
  int top = std::max(int(ceilf(lit)) - 1, 0);
  float b = uv >= 3 ? 0.6f + 0.4f * breathe(now, 1500) : 1.0f;
  this->put_(top, scale(uv_color_(uv), b));
}

void TinkerRing::draw_timer_(uint32_t now) {
  this->clear_();
  if (this->timer_done_at_ != 0) {
    Color c = (now / 250) % 2 ? Color(255, 255, 255) : Color(255, 60, 0);
    for (int i = 0; i < this->n_; i++)
      this->put_(i, c);
    return;
  }
  uint32_t left = this->timer_running_ ? this->timer_end_ - now : this->timer_paused_left_;
  if (this->timer_total_ == 0) {
    this->put_(0, Color(0, 60, 60));
    return;
  }
  float frac = float(left) / float(this->timer_total_);
  Color c = left < 10000 ? Color(255, 40, 0) : left < 60000 ? Color(255, 160, 0) : Color(0, 200, 200);
  if (!this->timer_running_)
    c = scale(c, 0.3f + 0.4f * breathe(now, 2000));  // paused
  this->fill_fraction_(frac, c, Color(0, 6, 6));
}

void TinkerRing::draw_clock_(uint32_t now) {
  this->clear_();
  ESPTime t = this->clock_->now();
  if (!t.is_valid()) {
    this->put_((now / 250) % this->n_, Color(40, 40, 40));
    return;
  }
  for (int q = 0; q < 4; q++)
    this->put_(q * this->n_ / 4, Color(12, 12, 12));
  float sec_pos = (t.second + (now % 1000) / 1000.0f) / 60.0f * this->n_;
  int s0 = int(sec_pos) % this->n_;
  this->add_(s0, scale(Color(60, 0, 80), 1.0f - (sec_pos - int(sec_pos))));
  this->add_(s0 + 1, scale(Color(60, 0, 80), sec_pos - int(sec_pos)));
  int min_led = int(t.minute * this->n_ / 60);
  int hour_led = int(((t.hour % 12) + t.minute / 60.0f) / 12.0f * this->n_) % this->n_;
  this->add_(min_led, Color(0, 150, 255));
  this->add_(hour_led, Color(255, 110, 10));
}

void TinkerRing::draw_notification_(uint32_t now) {
  this->clear_();
  uint32_t t = now - this->note_start_;
  Color c = this->note_color_;
  switch (this->note_pattern_) {
    case Pattern::SOLID:
      for (int i = 0; i < this->n_; i++)
        this->put_(i, c);
      break;
    case Pattern::FLASH:
      if ((t / 250) % 2 == 0)
        for (int i = 0; i < this->n_; i++)
          this->put_(i, c);
      break;
    case Pattern::SPIN: {
      int head = (t / 40) % this->n_;
      for (int k = 0; k < 8; k++)
        this->put_(head - k, scale(c, 1.0f - k / 8.0f));
      break;
    }
    case Pattern::PULSE:
    default: {
      Color b = scale(c, 0.1f + 0.9f * breathe(t, 1600));
      for (int i = 0; i < this->n_; i++)
        this->put_(i, b);
    }
  }
}

void TinkerRing::limit_current_() {
  // WS2812: roughly 12 mA per channel at full drive. ESPHome applies gamma (2.8 by default)
  // to what we write, so estimate the real drive with that curve.
  float ma = this->n_ * 1.0f;  // quiescent
  for (auto &c : this->frame_)
    ma += 12.0f * (powf(c.r / 255.0f, 2.8f) + powf(c.g / 255.0f, 2.8f) + powf(c.b / 255.0f, 2.8f));
  if (ma <= this->max_current_ma_)
    return;
  float s = powf((this->max_current_ma_ - this->n_) / (ma - this->n_), 1.0f / 2.8f);
  for (auto &c : this->frame_)
    c = scale(c, s);
}

void TinkerRing::render(light::AddressableLight &it) {
  uint32_t now = millis();

  // Timer bookkeeping.
  if (this->timer_running_ && int32_t(now - this->timer_end_) >= 0) {
    this->timer_running_ = false;
    this->timer_done_at_ = now;
    this->timer_total_ = 0;
  }
  if (this->timer_done_at_ != 0 && now - this->timer_done_at_ > 60000)
    this->timer_done_at_ = 0;

  bool online = network::is_connected();
  if (this->note_until_ != 0 && int32_t(now - this->note_until_) < 0) {
    this->draw_notification_(now);
  } else if (this->timer_running_ || this->timer_done_at_ != 0 || this->timer_paused_left_ > 0) {
    this->draw_timer_(now);  // an active timer always takes over
  } else {
    Mode m = this->current_mode_();
    bool needs_net = m != Mode::TIMER && m != Mode::CLOCK;
    if (!online && needs_net) {
      this->draw_status_(now);
    } else {
      PowerData pw;
      PriceData pr;
      WeatherData wx;
      {
        Lock l(this->lock_);
        pw = this->power_;
        pr = this->price_;
        wx = this->weather_;
      }
      bool ok = true;
      switch (m) {
        case Mode::GRID:
          this->draw_grid_(now, pw);
          ok = fresh(pw.at, now) && !std::isnan(pw.grid_w);
          break;
        case Mode::SOLAR:
          this->draw_solar_(now, pw);
          ok = fresh(pw.at, now) && !std::isnan(pw.solar_w);
          break;
        case Mode::BATTERY:
          this->draw_battery_(now, pw);
          ok = fresh(pw.at, now) && !std::isnan(pw.soc);
          break;
        case Mode::PRICE:
          this->draw_price_(now, pr);
          ok = fresh(pr.at, now);
          break;
        case Mode::FORECAST:
          this->draw_forecast_(now, pr);
          ok = fresh(pr.at, now);
          break;
        case Mode::WEATHER:
          this->draw_weather_(now, wx);
          ok = fresh_wx(wx.at, now);
          break;
        case Mode::UV:
          this->draw_uv_(now, wx);
          ok = fresh_wx(wx.at, now) && !std::isnan(wx.uv);
          break;
        case Mode::TIMER:
          this->draw_timer_(now);
          break;
        case Mode::CLOCK:
        default:
          this->draw_clock_(now);
          break;
      }
      if (!ok) {
        // No fresh data for this mode: dim what we have and blink the marker.
        for (auto &c : this->frame_)
          c = scale(c, 0.2f);
        this->draw_stale_marker_(now);
      }
    }
  }

  this->limit_current_();

  // Map logical positions (0 = 12 o'clock, clockwise) to physical pixels.
  int offset = int(this->offset_->state);
  bool rev = this->reverse_->state;
  int n = std::min<int>(it.size(), this->n_);
  for (int i = 0; i < n; i++) {
    int phys = rev ? (offset - i) : (offset + i);
    phys = ((phys % n) + n) % n;
    it[phys] = this->frame_[i];
  }
}

}  // namespace esphome::tinkerring
