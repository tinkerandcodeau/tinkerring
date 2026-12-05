"""TinkerRing: LED ring display logic for ESPHome.

The component owns no hardware. It is fed a light (through an
addressable_lambda effect that calls render()), an http_request client,
a clock, and the settings entities defined in YAML. It fetches data on a
background FreeRTOS task so slow HTTPS calls never stall the main loop.
"""

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import http_request, number, select, switch, text, time
from esphome.const import CONF_ID, CONF_TIME_ID

CODEOWNERS = ["@tinkerandcodeau"]
DEPENDENCIES = ["http_request", "time", "light", "network"]
AUTO_LOAD = ["json"]

tinkerring_ns = cg.esphome_ns.namespace("tinkerring")
TinkerRing = tinkerring_ns.class_("TinkerRing", cg.Component)

CONF_HTTP_REQUEST_ID = "http_request_id"

# select entities
CONF_MODE_SELECT = "mode_select"
CONF_INVERTER_SOURCE_SELECT = "inverter_source_select"
CONF_WEATHER_SOURCE_SELECT = "weather_source_select"
CONF_TIMEZONE_SELECT = "timezone_select"
# text entities
CONF_AMBER_TOKEN = "amber_token"
CONF_INVERTER_HOST = "inverter_host"
CONF_POSTCODE = "postcode"
CONF_LOCATION = "location"
CONF_WEATHER_API_KEY = "weather_api_key"
# number entities
CONF_FULL_SCALE_KW = "full_scale_kw"
CONF_PRICE_FULL_SCALE = "price_full_scale"
CONF_TIMER_MINUTES = "timer_minutes"
CONF_LED_OFFSET = "led_offset"
CONF_MAX_CURRENT = "max_current_ma"
CONF_NUM_LEDS = "num_leds"
# switch entities
CONF_REVERSE = "reverse_switch"
CONF_ALLOW_FREE_WEATHER = "allow_free_weather"

_SELECTS = [
    CONF_MODE_SELECT,
    CONF_INVERTER_SOURCE_SELECT,
    CONF_WEATHER_SOURCE_SELECT,
    CONF_TIMEZONE_SELECT,
]
_TEXTS = [CONF_AMBER_TOKEN, CONF_INVERTER_HOST, CONF_POSTCODE, CONF_LOCATION, CONF_WEATHER_API_KEY]
_NUMBERS = [CONF_FULL_SCALE_KW, CONF_PRICE_FULL_SCALE, CONF_TIMER_MINUTES, CONF_LED_OFFSET]

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(TinkerRing),
        cv.GenerateID(CONF_HTTP_REQUEST_ID): cv.use_id(http_request.HttpRequestComponent),
        cv.GenerateID(CONF_TIME_ID): cv.use_id(time.RealTimeClock),
        **{cv.Required(k): cv.use_id(select.Select) for k in _SELECTS},
        **{cv.Required(k): cv.use_id(text.Text) for k in _TEXTS},
        **{cv.Required(k): cv.use_id(number.Number) for k in _NUMBERS},
        cv.Required(CONF_REVERSE): cv.use_id(switch.Switch),
        # Hobby builds may use Open-Meteo's free, non-commercial API with no key.
        # Leave this false on units you sell.
        cv.Optional(CONF_ALLOW_FREE_WEATHER, default=False): cv.boolean,
        # Keep total LED current inside what a USB port or small supply can give.
        cv.Optional(CONF_MAX_CURRENT, default=450): cv.int_range(min=60, max=1500),
        # Must match num_leds on the light. 12, 16 and 24 are typical rings.
        cv.Optional(CONF_NUM_LEDS, default=16): cv.int_range(min=8, max=48),
    }
).extend(cv.COMPONENT_SCHEMA)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    cg.add(var.set_http(await cg.get_variable(config[CONF_HTTP_REQUEST_ID])))
    cg.add(var.set_clock(await cg.get_variable(config[CONF_TIME_ID])))

    for key in _SELECTS + _TEXTS + _NUMBERS + [CONF_REVERSE]:
        ent = await cg.get_variable(config[key])
        cg.add(getattr(var, f"set_{key.removesuffix('_select').removesuffix('_switch')}")(ent))

    cg.add(var.set_allow_free_weather(config[CONF_ALLOW_FREE_WEATHER]))
    cg.add(var.set_max_current_ma(config[CONF_MAX_CURRENT]))
    cg.add(var.set_num_leds(config[CONF_NUM_LEDS]))
