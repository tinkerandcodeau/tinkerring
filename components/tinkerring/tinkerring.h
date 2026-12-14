#pragma once

#include <string>
#include <vector>

#include "esphome/core/component.h"
#include "esphome/core/color.h"
#include "esphome/components/light/addressable_light.h"
#include "esphome/components/http_request/http_request.h"
#include "esphome/components/time/real_time_clock.h"
#include "esphome/components/select/select.h"
#include "esphome/components/text/text.h"
#include "esphome/components/number/number.h"
#include "esphome/components/switch/switch.h"
#include "esphome/components/text_sensor/text_sensor.h"
#include "esphome/core/preferences.h"

#include <ArduinoJson.h>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

namespace esphome::tinkerring {

static constexpr int MAX_LEDS = 48;  // array capacity; the real count comes from num_leds

enum class Mode : uint8_t { GRID, SOLAR, BATTERY, PRICE, FORECAST, WEATHER, UV, TIMER, CLOCK };
enum class InverterSource : uint8_t { NONE, FRONIUS, HOME_ASSISTANT };
enum class WeatherSource : uint8_t { OFF, OPEN_METEO, HOME_ASSISTANT };
enum class PriceSource : uint8_t { OFF, TIME_BASED, AMBER };
enum class Pattern : uint8_t { SOLID, PULSE, SPIN, FLASH };

// Amber price descriptors, cheapest first.
enum Descriptor : uint8_t { D_UNKNOWN, D_EXTREMELY_LOW, D_VERY_LOW, D_LOW, D_NEUTRAL, D_HIGH, D_SPIKE };

struct PowerData {
  // NAN = this reading isn't available from the source (e.g. no smart meter, no battery).
  float grid_w{NAN};     // + import, - export
  float solar_w{NAN};    // PV production
  float load_w{NAN};     // house consumption (positive)
  float battery_w{NAN};  // + discharging, - charging
  float soc{NAN};      // 0..100, NAN when no battery
  uint32_t at{0};      // millis() of last update, 0 = never
};

struct PriceData {
  float general{NAN};  // c/kWh incl. GST
  float feed_in{NAN};  // c/kWh, Amber sign (negative = you are paid)
  uint8_t descriptor{D_UNKNOWN};
  bool spike{false};
  float renewables{NAN};
  float forecast[MAX_LEDS];
  uint8_t forecast_desc[MAX_LEDS];
  uint8_t forecast_n{0};
  uint32_t at{0};
};

struct WeatherData {
  float temp_c{NAN};
  float uv{NAN};
  float hourly_temp[MAX_LEDS];
  uint8_t hourly_rain[MAX_LEDS];  // precipitation probability %
  time_t t0{0};                   // when hourly[0] starts (0 = unknown: assume the current hour)
  uint8_t n{0};
  uint32_t at{0};
};

// One time-of-use band: runs from start until the next band starts (wrapping at midnight).
struct TouBand {
  uint16_t start_min;  // minutes after local midnight
  float import_c;      // c/kWh you pay
  float export_c;      // c/kWh you are paid (negative = exporting costs you)
};
static constexpr int MAX_TOU_BANDS = 6;
struct TouTable {
  TouBand bands[MAX_TOU_BANDS];
  uint8_t n{0};
};

struct Settings {
  std::string amber_token, inverter_host, location, weather_key;
  std::string place_name, place_state, place_country;  // where the owner lives: "Mount Waverley", "VIC", "AU"
  PriceSource price{PriceSource::OFF};
  InverterSource inverter{InverterSource::NONE};
  WeatherSource weather{WeatherSource::OFF};
};

class TinkerRing : public Component {
 public:
  // ---- wiring (from codegen) ----
  void set_http(http_request::HttpRequestComponent *h) { http_ = h; }
  void set_clock(time::RealTimeClock *c) { clock_ = c; }
  void set_mode(select::Select *s) { mode_sel_ = s; }
  void set_price_source(select::Select *s) { price_sel_ = s; }
  void set_tou_bands(text::Text *t) { tou_bands_ = t; }
  void set_inverter_source(select::Select *s) { inverter_sel_ = s; }
  void set_weather_source(select::Select *s) { weather_sel_ = s; }
  void set_timezone(select::Select *s) { tz_sel_ = s; }
  void set_amber_token(text::Text *t) { amber_token_ = t; }
  void set_inverter_host(text::Text *t) { inverter_host_ = t; }
  void set_place_name(text::Text *t) { place_name_ = t; }
  void set_place_state(text::Text *t) { place_state_ = t; }
  void set_place_country(text::Text *t) { place_country_ = t; }
  void set_location_status(text_sensor::TextSensor *t) { location_status_ = t; }
  void set_solar_status(text_sensor::TextSensor *t) { solar_status_ = t; }
  void set_price_status(text_sensor::TextSensor *t) { price_status_ = t; }
  void set_weather_status(text_sensor::TextSensor *t) { weather_status_ = t; }
  void set_display_data(text_sensor::TextSensor *t) { display_data_ = t; }
  void set_location(text::Text *t) { location_ = t; }
  void set_weather_api_key(text::Text *t) { weather_key_ = t; }
  void set_full_scale_kw(number::Number *n) { full_scale_ = n; }
  void set_price_full_scale(number::Number *n) { price_scale_ = n; }
  void set_timer_minutes(number::Number *n) { timer_min_ = n; }
  void set_led_offset(number::Number *n) { offset_ = n; }
  void set_reverse(switch_::Switch *s) { reverse_ = s; }
  // Home Assistant sensors to follow for the Solar source "Home Assistant" (entity ids, may be empty)
  void set_ha_grid_entity(text::Text *t) { ha_ent_[HA_GRID] = t; }
  void set_ha_solar_entity(text::Text *t) { ha_ent_[HA_SOLAR] = t; }
  void set_ha_load_entity(text::Text *t) { ha_ent_[HA_LOAD] = t; }
  void set_ha_battery_entity(text::Text *t) { ha_ent_[HA_BATTERY] = t; }
  void set_ha_soc_entity(text::Text *t) { ha_ent_[HA_SOC] = t; }
  void set_grid_export_positive(switch_::Switch *s) { grid_export_positive_ = s; }
  void set_battery_charge_positive(switch_::Switch *s) { battery_charge_positive_ = s; }
  void set_allow_free_weather(bool b) { allow_free_weather_ = b; }
  void set_max_current_ma(int ma) { max_current_ma_ = ma; }
  void set_num_leds(int n) { n_ = n; }

  // ---- component ----
  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }

  // ---- called from the light effect, ~50 times a second ----
  void render(light::AddressableLight &it);

  // ---- called from YAML: buttons, Home Assistant actions ----
  void next_mode();
  void timer_start(float minutes = -1);
  void timer_toggle();
  void timer_cancel();
  void dismiss();
  void notify(const std::string &hex_color, const std::string &pattern, float seconds);
  void push_power(float grid_w, float solar_w, float load_w, float battery_w, float soc);
  void push_weather(float temp_c, float uv);
  void refresh_all() { force_refresh_ = true; }
  // Home Assistant weather: YAML asks HA for weather.get_forecasts and hands the trimmed reply here.
  bool ha_weather_wanted();
  // True when version a is newer than b ("1.10.0" > "1.9.2"). ESPHome's updater only checks that
  // the versions differ, which would offer an older release as an "update".
  static bool version_newer(const std::string &a, const std::string &b);
  void ha_forecast(JsonObjectConst r);
  void ha_forecast_error(const std::string &err);
  void apply_timezone();

  // Read-only views for template sensors.
  float price_now() { return locked_price_().general; }
  // What you are paid to export (Amber's sign flipped: positive = you are paid).
  float export_now() { return -locked_price_().feed_in; }
  float grid_now() { return locked_power_().grid_w; }

 protected:
  // background fetch task
  static void task_entry_(void *self);
  void task_loop_();
  bool http_get_(const std::string &url, const std::vector<http_request::Header> &headers, std::string &out,
                 size_t max_len);
  bool fetch_fronius_(const Settings &s);
  bool fetch_amber_sites_(const Settings &s);
  bool fetch_amber_prices_(const Settings &s);
  bool resolve_location_(const Settings &s);
  bool find_place_(const Settings &s, const std::string &key);
  void set_status_(const std::string &msg);
  void publish_statuses_(uint32_t now);
  bool fetch_weather_(const Settings &s);
  Settings snapshot_settings_();

  PriceData locked_price_();

  // time-based prices (main thread)
  static bool parse_tou_(const std::string &spec, TouTable &weekday, TouTable &weekend);
  void update_tou_();
  PowerData locked_power_();

  // rendering helpers
  Mode current_mode_();
  void clear_();
  void put_(int i, Color c);  // logical index 0 = 12 o'clock, clockwise
  void add_(int i, Color c);
  void fill_fraction_(float frac, Color c, Color bg);
  void draw_status_(uint32_t now);
  void draw_grid_(uint32_t now, const PowerData &p);
  void draw_solar_(uint32_t now, const PowerData &p);
  void draw_battery_(uint32_t now, const PowerData &p);
  void draw_price_(uint32_t now, const PriceData &p);
  struct ClockFace {
    float led_min, face_min;  // minutes of clock face per LED; current time on the 12 h face
    int minute, now_led;
    time_t epoch;
  };
  bool clock_face_(ClockFace &f);
  float face_ahead_(const ClockFace &f, int i);
  time_t hour_start_();  // start of the current local hour, or 0 if the time is unknown
  void draw_forecast_(uint32_t now, const PriceData &p);
  void draw_weather_(uint32_t now, const WeatherData &w);
  void draw_uv_(uint32_t now, const WeatherData &w);
  void draw_timer_(uint32_t now);
  void draw_clock_(uint32_t now);
  void draw_notification_(uint32_t now);
  void draw_stale_marker_(uint32_t now);
  void limit_current_();
  void subscribe_ha_power_();
  void apply_ha_power_();

  static Color descriptor_color_(uint8_t d);
  static Color temp_color_(float c);
  static Color uv_color_(float uv);
  static uint8_t parse_descriptor_(const char *s);

  // wiring
  http_request::HttpRequestComponent *http_{nullptr};
  time::RealTimeClock *clock_{nullptr};
  select::Select *mode_sel_{nullptr}, *price_sel_{nullptr}, *inverter_sel_{nullptr}, *weather_sel_{nullptr}, *tz_sel_{nullptr};
  text::Text *tou_bands_{nullptr};
  text::Text *amber_token_{nullptr}, *inverter_host_{nullptr}, *location_{nullptr}, *weather_key_{nullptr};
  text::Text *place_name_{nullptr}, *place_state_{nullptr}, *place_country_{nullptr};
  text_sensor::TextSensor *location_status_{nullptr}, *solar_status_{nullptr}, *price_status_{nullptr},
      *weather_status_{nullptr}, *display_data_{nullptr};
  number::Number *full_scale_{nullptr}, *price_scale_{nullptr}, *timer_min_{nullptr}, *offset_{nullptr};
  switch_::Switch *reverse_{nullptr};
  enum { HA_GRID, HA_SOLAR, HA_LOAD, HA_BATTERY, HA_SOC, HA_N };
  text::Text *ha_ent_[HA_N]{};
  switch_::Switch *grid_export_positive_{nullptr}, *battery_charge_positive_{nullptr};
  float ha_val_[HA_N]{NAN, NAN, NAN, NAN, NAN};  // raw HA state
  bool ha_kw_[HA_N]{};                            // unit_of_measurement is kW
  bool ha_seen_{false};
  bool allow_free_weather_{false};
  int max_current_ma_{450};

  // shared state (guarded by lock_)
  SemaphoreHandle_t lock_{nullptr};
  Settings settings_;
  PowerData power_;
  PriceData price_;
  WeatherData weather_;
  std::string amber_site_id_;
  std::string amber_site_for_token_;
  float lat_{NAN}, lon_{NAN};
  // The place found for the owner's suburb/state/country, kept in flash so it is looked up once.
  struct SavedPlace {
    uint32_t key;  // hash of "name|state|country" it was found for
    float lat, lon;
    char tz[40];      // IANA name, e.g. "Australia/Melbourne"
    char label[80];   // "Mount Waverley, Victoria, Australia"
  };
  SavedPlace place_{};
  ESPPreferenceObject place_pref_;
  bool place_dirty_{false};      // save place_ to flash (main thread)
  uint32_t place_failed_key_{0};  // not found: don't search again until the fields change
  std::string forecast_tz_;       // time zone Open-Meteo gave for a manual "lat,lon"
  std::string status_, status_published_;
  // Why the last fetch from each source failed ("" = it worked). Fetch task writes, under lock_.
  std::string err_solar_, err_price_, err_weather_;
  std::string last_http_err_;  // fetch task only
  time_t wx_fetched_{0};        // when the forecast arrived (epoch)
  volatile bool force_refresh_{false};

  // frame buffer (main thread only)
  Color frame_[MAX_LEDS];
  int n_{24};  // LEDs on the ring

  // timer
  bool timer_running_{false};
  PriceSource price_source_{PriceSource::OFF};
  std::string tou_spec_;
  TouTable tou_weekday_, tou_weekend_;
  bool tou_ok_{false};
  uint32_t tou_last_{0};
  uint32_t timer_end_{0}, timer_total_{0}, timer_paused_left_{0}, timer_done_at_{0};

  // notification
  Color note_color_{255, 255, 255};
  Pattern note_pattern_{Pattern::PULSE};
  uint32_t note_until_{0}, note_start_{0};

  TaskHandle_t task_{nullptr};
};

}  // namespace esphome::tinkerring
