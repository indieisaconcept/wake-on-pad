# SPDX-License-Identifier: MIT
# Copyright (c) 2026 indieisaconcept
"""Wake-on-Pad: wake a Nintendo Switch 2 and PlayStation consoles from one ESP32.

The component owns the ESP32 Bluetooth controller directly over VHCI (no
Bluedroid/NimBLE host stack) so it can switch between BLE advertising
(Switch 2) and Classic BT paging (PlayStation) at runtime, each with a
different spoofed BD_ADDR, without rebooting.
"""

import re

import esphome.codegen as cg
from esphome.components import button, socket, text, text_sensor, web_server_base
from esphome.components.web_server_base import CONF_WEB_SERVER_BASE_ID
from esphome.components.esp32 import (
    VARIANT_ESP32,
    add_idf_sdkconfig_option,
    include_builtin_idf_component,
    only_on_variant,
    request_bluetooth,
    request_software_coexistence,
)
import esphome.config_validation as cv
from esphome.const import CONF_ID

CODEOWNERS = ["@indieisaconcept"]
DEPENDENCIES = ["esp32", "wifi"]
AUTO_LOAD = ["text_sensor", "text", "socket", "button", "web_server_base"]
# ESPHome's BLE stack releases Classic BT memory and owns the controller.
CONFLICTS_WITH = ["esp32_ble", "esp32_ble_tracker", "bluetooth_proxy", "esp32_improv"]

CONF_SWITCH_STATUS = "switch_status"
CONF_PSX_STATUS = "psx_status"
CONF_LAST_PACKET = "last_packet"
CONF_ROUTES = "routes"
CONF_JOYCON_ADDRESS = "joycon_address"
CONF_WAKE_PACKET = "wake_packet"
CONF_JOYCON_STATUS = "joycon_status"
CONF_BUTTON = "button"
CONF_CONSOLE = "console"


def _slug(value):
    value = cv.string_strict(value)
    if not re.fullmatch(r"[a-z0-9]+(-[a-z0-9]+)*", value):
        raise cv.Invalid("Use lowercase letters, digits and single dashes, e.g. playstation-1")
    return value

wake_on_pad_ns = cg.esphome_ns.namespace("wake_on_pad")
WakeOnPad = wake_on_pad_ns.class_("WakeOnPad", cg.Component)

CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(WakeOnPad),
            cv.Optional(CONF_SWITCH_STATUS): cv.use_id(text_sensor.TextSensor),
            cv.Optional(CONF_PSX_STATUS): cv.use_id(text_sensor.TextSensor),
            cv.Optional(CONF_LAST_PACKET): cv.use_id(text_sensor.TextSensor),
            cv.Optional(CONF_JOYCON_STATUS): cv.use_id(text_sensor.TextSensor),
            cv.Optional(CONF_JOYCON_ADDRESS): cv.use_id(text.Text),
            cv.Optional(CONF_WAKE_PACKET): cv.use_id(text.Text),
            cv.GenerateID(CONF_WEB_SERVER_BASE_ID): cv.use_id(web_server_base.WebServerBase),
            # POST /wake/<slug> presses the button:
            #   {switch: {button: wake_switch_btn, console: switch}, ...}
            cv.Optional(CONF_ROUTES, default={}): cv.Schema(
                {
                    _slug: cv.Schema(
                        {
                            cv.Required(CONF_BUTTON): cv.use_id(button.Button),
                            cv.Required(CONF_CONSOLE): cv.one_of("switch", "playstation", lower=True),
                        }
                    )
                }
            ),
        }
    ).extend(cv.COMPONENT_SCHEMA),
    # Classic BT (needed for PlayStation) only exists on the original ESP32.
    only_on_variant(supported=[VARIANT_ESP32]),
    cv.only_with_framework("esp-idf"),
    socket.consume_sockets(2, "wake_on_pad", socket.SocketType.UDP),
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    for key, setter in (
        (CONF_SWITCH_STATUS, var.set_switch_status),
        (CONF_PSX_STATUS, var.set_psx_status),
        (CONF_LAST_PACKET, var.set_last_packet),
        (CONF_JOYCON_STATUS, var.set_joycon_status),
        (CONF_JOYCON_ADDRESS, var.set_joycon_address),
        (CONF_WAKE_PACKET, var.set_wake_packet),
    ):
        if key in config:
            cg.add(setter(await cg.get_variable(config[key])))

    cg.add(var.set_web_server_base(await cg.get_variable(config[CONF_WEB_SERVER_BASE_ID])))
    for slug, route in config[CONF_ROUTES].items():
        btn = await cg.get_variable(route[CONF_BUTTON])
        cg.add(var.add_route(slug, btn, route[CONF_CONSOLE] == "playstation"))

    request_bluetooth()
    request_software_coexistence()
    include_builtin_idf_component("bt")
    # Controller only, driven over VHCI. Dual mode so one controller can do
    # BLE advertising/scanning and Classic BT paging.
    add_idf_sdkconfig_option("CONFIG_BT_ENABLED", True)
    add_idf_sdkconfig_option("CONFIG_BT_CONTROLLER_ONLY", True)
    add_idf_sdkconfig_option("CONFIG_BT_BLUEDROID_ENABLED", False)
    add_idf_sdkconfig_option("CONFIG_BT_NIMBLE_ENABLED", False)
    add_idf_sdkconfig_option("CONFIG_BT_CLASSIC_ENABLED", True)
    add_idf_sdkconfig_option("CONFIG_BTDM_CTRL_MODE_BLE_ONLY", False)
    add_idf_sdkconfig_option("CONFIG_BTDM_CTRL_MODE_BR_EDR_ONLY", False)
    add_idf_sdkconfig_option("CONFIG_BTDM_CTRL_MODE_BTDM", True)
    add_idf_sdkconfig_option("CONFIG_BTDM_CTRL_HCI_MODE_VHCI", True)
