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

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

namespace esphome::tinkerring {

static constexpr int MAX_LEDS = 48;  // array capacity; the real count comes from num_leds

enum class Mode : uint8_t { GRID, SOLAR, BATTERY, PRICE, FORECAST, WEATHER, UV, TIMER, CLOCK };
enum class InverterSource : uint8_t { NONE, FRONIUS, HOME_ASSISTANT };
enum class WeatherSource : uint8_t { OFF, OPEN_METEO, HOME_ASSISTANT };
enum class Pattern : uint8_t { SOLID, PULSE, SPIN, FLASH };

// Amber price descriptors, cheapest first.
enum Descriptor : uint8_t { D_UNKNOWN, D_EXTREMELY_LOW, D_VERY_LOW, D_LOW, D_NEUTRAL, D_HIGH, D_SPIKE };

struct PowerData {
  float grid_w{0};     // + import, - export
  float solar_w{0};    // PV production
  float load_w{0};     // house consumption (positive)
  float battery_w{0};  // + discharging, - charging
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
  uint8_t n{0};
  uint32_t at{0};
};

struct Settings {
  std::string amber_token, inverter_host, postcode, location, weather_key;
  InverterSource inverter{InverterSource::NONE};
  WeatherSource weather{WeatherSource::OFF};
};

class TinkerRing : public Component {
 public:
  // ---- wiring (from codegen) ----
  void set_http(http_request::HttpRequestComponent *h) { http_ = h; }
  void set_clock(time::RealTimeClock *c) { clock_ = c; }
  void set_mode(select::Select *s) { mode_sel_ = s; }
  void set_inverter_source(select::Select *s) { inverter_sel_ = s; }
  void set_weather_source(select::Select *s) { weather_sel_ = s; }
  void set_timezone(select::Select *s) { tz_sel_ = s; }
  void set_amber_token(text::Text *t) { amber_token_ = t; }
  void set_inverter_host(text::Text *t) { inverter_host_ = t; }
  void set_postcode(text::Text *t) { postcode_ = t; }
  void set_location(text::Text *t) { location_ = t; }
  void set_weather_api_key(text::Text *t) { weather_key_ = t; }
  void set_full_scale_kw(number::Number *n) { full_scale_ = n; }
  void set_price_full_scale(number::Number *n) { price_scale_ = n; }
  void set_timer_minutes(number::Number *n) { timer_min_ = n; }
  void set_led_offset(number::Number *n) { offset_ = n; }
  void set_reverse(switch_::Switch *s) { reverse_ = s; }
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
  void apply_timezone();

  // Read-only views for template sensors.
  float price_now() { return locked_price_().general; }
  float feed_in_now() { return locked_price_().feed_in; }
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
  bool fetch_weather_(const Settings &s);
  Settings snapshot_settings_();

  PriceData locked_price_();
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
  void draw_forecast_(uint32_t now, const PriceData &p);
  void draw_weather_(uint32_t now, const WeatherData &w);
  void draw_uv_(uint32_t now, const WeatherData &w);
  void draw_timer_(uint32_t now);
  void draw_clock_(uint32_t now);
  void draw_notification_(uint32_t now);
  void draw_stale_marker_(uint32_t now);
  void limit_current_();

  static Color descriptor_color_(uint8_t d);
  static Color temp_color_(float c);
  static Color uv_color_(float uv);
  static uint8_t parse_descriptor_(const char *s);

  // wiring
  http_request::HttpRequestComponent *http_{nullptr};
  time::RealTimeClock *clock_{nullptr};
  select::Select *mode_sel_{nullptr}, *inverter_sel_{nullptr}, *weather_sel_{nullptr}, *tz_sel_{nullptr};
  text::Text *amber_token_{nullptr}, *inverter_host_{nullptr}, *postcode_{nullptr}, *location_{nullptr},
      *weather_key_{nullptr};
  number::Number *full_scale_{nullptr}, *price_scale_{nullptr}, *timer_min_{nullptr}, *offset_{nullptr};
  switch_::Switch *reverse_{nullptr};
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
  std::string resolved_for_;
  volatile bool force_refresh_{false};

  // frame buffer (main thread only)
  Color frame_[MAX_LEDS];
  int n_{24};  // LEDs on the ring

  // timer
  bool timer_running_{false};
  uint32_t timer_end_{0}, timer_total_{0}, timer_paused_left_{0}, timer_done_at_{0};

  // notification
  Color note_color_{255, 255, 255};
  Pattern note_pattern_{Pattern::PULSE};
  uint32_t note_until_{0}, note_start_{0};

  TaskHandle_t task_{nullptr};
};

}  // namespace esphome::tinkerring
