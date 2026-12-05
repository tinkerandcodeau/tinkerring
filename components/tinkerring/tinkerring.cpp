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
#endif
#ifdef USE_WIFI
#include "esphome/components/wifi/wifi_component.h"
#endif

#include <ArduinoJson.h>

namespace esphome::tinkerring {

static const char *const TAG = "tinkerring";

// Option strings must match the select options in common/tinkerring-core.yaml, in the order of enum Mode.
static const char *const MODE_NAMES[] = {"Grid flow", "Solar",    "Battery",  "Amber price", "Price forecast",
                                         "Weather",   "UV index", "Timer",    "Clock"};
static constexpr int MODE_COUNT = sizeof(MODE_NAMES) / sizeof(MODE_NAMES[0]);

static constexpr uint32_t STALE_MS = 15 * 60 * 1000;
static constexpr uint32_t FRONIUS_EVERY_MS = 5 * 1000;
static constexpr uint32_t AMBER_EVERY_MS = 60 * 1000;
static constexpr uint32_t WEATHER_EVERY_MS = 30 * 60 * 1000;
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

// ---------------------------------------------------------------------------
// setup / loop
// ---------------------------------------------------------------------------

void TinkerRing::setup() {
  this->lock_ = xSemaphoreCreateMutex();
  for (auto &c : this->frame_)
    c = Color::BLACK;
  // HTTPS + JSON parsing needs a roomy stack. Priority 1 = below the main loop's work.
  xTaskCreate(TinkerRing::task_entry_, "tinkerring", 12288, this, 1, &this->task_);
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
  s.postcode = this->postcode_->state;
  s.location = this->location_->state;
  s.weather_key = this->weather_key_->state;
  std::string inv = sel_str(this->inverter_sel_);
  s.inverter = inv.rfind("Fronius", 0) == 0     ? InverterSource::FRONIUS
               : inv == "Home Assistant"         ? InverterSource::HOME_ASSISTANT
                                                 : InverterSource::NONE;
  std::string wx = sel_str(this->weather_sel_);
  s.weather = wx == "Open-Meteo"       ? WeatherSource::OPEN_METEO
              : wx == "Home Assistant" ? WeatherSource::HOME_ASSISTANT
                                       : WeatherSource::OFF;
  {
    Lock l(this->lock_);
    this->settings_ = std::move(s);
  }

  // Re-assert the chosen timezone every minute (Home Assistant may push its own on connect).
  static uint32_t tz_last = 0;
  static std::string tz_applied;
  std::string tz = sel_str(this->tz_sel_);
  if (tz != tz_applied || now - tz_last > 60000) {
    tz_applied = tz;
    tz_last = now;
    this->apply_timezone();
  }
}

void TinkerRing::apply_timezone() {
#ifdef USE_TIME_TIMEZONE
  std::string tz = sel_str(this->tz_sel_);
  if (tz.empty() || tz.rfind("Auto", 0) == 0)
    return;  // leave it to Home Assistant / the compile-time default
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
  this->power_.grid_w = grid_w;
  this->power_.solar_w = std::max(solar_w, 0.0f);
  this->power_.load_w = std::max(load_w, 0.0f);
  this->power_.battery_w = battery_w;
  this->power_.soc = (soc >= 0 && soc <= 100) ? soc : NAN;
  this->power_.at = millis();
}

void TinkerRing::push_weather(float temp_c, float uv) {
  Lock l(this->lock_);
  this->weather_.temp_c = temp_c;
  this->weather_.uv = uv;
  this->weather_.n = 0;  // no hourly forecast from this source
  this->weather_.at = millis();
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
  uint32_t next_inv = 0, next_amber = 0, next_wx = 0;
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
    std::string loc_key = s.postcode + "|" + s.location + "|" + s.weather_key;
    if (loc_key != last_loc) {
      last_loc = loc_key;
      next_wx = now;
    }

    if (s.inverter == InverterSource::FRONIUS && !s.inverter_host.empty() && int32_t(now - next_inv) >= 0) {
      next_inv = now + (this->fetch_fronius_(s) ? FRONIUS_EVERY_MS : RETRY_MS);
    }

    if (!s.amber_token.empty() && int32_t(now - next_amber) >= 0) {
      bool ok = this->fetch_amber_sites_(s) && this->fetch_amber_prices_(s);
      next_amber = millis() + (ok ? AMBER_EVERY_MS : RETRY_MS);
    }

    bool weather_allowed = !s.weather_key.empty() || this->allow_free_weather_;
    if (s.weather == WeatherSource::OPEN_METEO && weather_allowed && int32_t(now - next_wx) >= 0) {
      bool ok = this->resolve_location_(s) && this->fetch_weather_(s);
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
    return false;
  }
  if (c->status_code != 200) {
    ESP_LOGW(TAG, "GET %s -> HTTP %d", url.c_str(), c->status_code);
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
  this->power_.grid_w = site["P_Grid"] | 0.0f;             // + import
  this->power_.solar_w = std::max(site["P_PV"] | 0.0f, 0.0f);  // null at night
  this->power_.load_w = std::fabs(site["P_Load"] | 0.0f);   // reported negative
  this->power_.battery_w = site["P_Akku"] | 0.0f;          // + discharge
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
  // Current interval plus the next (LEDs - 1) half-hours: one LED per half-hour.
  std::string url = "https://api.amber.com.au/v1/sites/" + site + "/prices/current?next=" +
                    std::to_string(this->n_ - 1) + "&previous=0&resolution=30";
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
      if (p.forecast_n < this->n_) {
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
  // Manual "lat,lon" wins over the postcode.
  if (!s.location.empty()) {
    float la, lo;
    if (sscanf(s.location.c_str(), "%f , %f", &la, &lo) == 2) {
      Lock l(this->lock_);
      this->lat_ = la;
      this->lon_ = lo;
      return true;
    }
  }
  if (s.postcode.empty())
    return false;
  {
    Lock l(this->lock_);
    if (this->resolved_for_ == s.postcode && !std::isnan(this->lat_))
      return true;
  }
  std::string url = s.weather_key.empty() ? "https://geocoding-api.open-meteo.com/v1/search?name="
                                          : "https://customer-geocoding-api.open-meteo.com/v1/search?name=";
  url += s.postcode + "&countryCode=AU&count=1&format=json";
  if (!s.weather_key.empty())
    url += "&apikey=" + s.weather_key;
  std::string body;
  if (!this->http_get_(url, {}, body, 8192))
    return false;
  JsonDocument doc;
  if (deserializeJson(doc, body))
    return false;
  JsonObject r = doc["results"][0];
  if (r.isNull()) {
    ESP_LOGW(TAG, "Postcode %s not found; enter 'lat,lon' in Location instead", s.postcode.c_str());
    return false;
  }
  Lock l(this->lock_);
  this->lat_ = r["latitude"] | NAN;
  this->lon_ = r["longitude"] | NAN;
  this->resolved_for_ = s.postcode;
  ESP_LOGI(TAG, "Postcode %s -> %.3f,%.3f (%s)", s.postcode.c_str(), this->lat_, this->lon_, r["name"] | "?");
  return !std::isnan(this->lat_);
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
           la, lo, this->n_);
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
  for (size_t i = 0; i < t.size() && i < size_t(this->n_); i++) {
    w.hourly_temp[i] = t[i] | NAN;
    w.hourly_rain[i] = r[i] | 0;
    w.n = i + 1;
  }
  if (std::isnan(w.temp_c))
    return false;
  w.at = millis();
  Lock l(this->lock_);
  this->weather_ = w;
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
    case D_NEUTRAL:
      return Color(255, 190, 0);
    case D_HIGH:
      return Color(255, 80, 0);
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
  if (p.solar_w < 15.0f) {
    // Night: a small moon at the top.
    this->put_(0, Color(20, 30, 90));
    return;
  }
  this->fill_fraction_(p.solar_w / full, Color(255, 150, 0), Color::BLACK);
  // House load marker: white dot where consumption sits on the same scale.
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

void TinkerRing::draw_forecast_(uint32_t now, const PriceData &p) {
  this->clear_();
  for (int i = 0; i < p.forecast_n; i++) {
    Color c = p.forecast_desc[i] != D_UNKNOWN ? descriptor_color_(p.forecast_desc[i])
                                              : (p.forecast[i] <= 0 ? Color(0, 120, 255) : Color(120, 120, 120));
    if (p.forecast[i] <= 0)
      c = Color(0, 120, 255);
    this->put_(i, scale(c, i == 0 ? 0.6f + 0.4f * breathe(now, 1500) : 0.45f));
  }
}

void TinkerRing::draw_weather_(uint32_t now, const WeatherData &w) {
  this->clear_();
  if (w.n == 0) {
    // Only a current temperature (e.g. pushed from Home Assistant): fill by temperature, 0..40°C.
    this->fill_fraction_(std::clamp(w.temp_c / 40.0f, 0.04f, 1.0f), temp_color_(w.temp_c), Color::BLACK);
    return;
  }
  // One LED per hour for the next 24 hours; 12 o'clock = now.
  for (int i = 0; i < w.n; i++) {
    Color c = scale(temp_color_(w.hourly_temp[i]), i == 0 ? 0.9f : 0.4f);
    if (w.hourly_rain[i] >= 50) {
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
          ok = fresh(pw.at, now);
          break;
        case Mode::SOLAR:
          this->draw_solar_(now, pw);
          ok = fresh(pw.at, now);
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
          ok = fresh(wx.at, now);
          break;
        case Mode::UV:
          this->draw_uv_(now, wx);
          ok = fresh(wx.at, now) && !std::isnan(wx.uv);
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
