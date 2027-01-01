/*
 * ARMOR-NODE-ALARM - ESP32-S3 alarm node (the Waveshare ESP32-S3-ETH on its cable, or an ESP32-S3-WROOM-1 N16R8 on Wi-Fi): reads the wired zones of the house (a loop with an end-of-line resistor on an
 * analog pin), runs the alarm panel (arming, the delays, the alarm, the siren, the PIN) and tells the A.R.M.O.R. server what it sees. Its base board also carries a Zigbee radio it lends to Zigbee2MQTT.
 * Copyright (C) 2026 JuanenRac (Electro Hobby 3D) <electrohobby3d@gmail.com>. GPL-3.0-or-later.
 *
 * The hardware-independent core under core/ (the zones, the loop, the panel's rules, the settings, the messages) is built and tested on a computer (tests/); the files beside this one are built
 * with ESP-IDF 5.5.5 (tools/build_node.sh does it in a container). None of it has run on a board yet, no zone has been wired and no siren connected. This is not a certified alarm system.
 *
 * What a node is, in one paragraph: everything that differs from node to node (its identity, its Wi-Fi, its broker, its zones and its panel) is one settings
 * document in flash, edited from the node's own web panel, so the same firmware image serves every node and no password is compiled in. A node with no user yet is in
 * setup: it opens the network "ARMOR-SETUP-xxxxxx" and shows a setup code on its USB console. The firmware can be replaced from the panel; a new image that does not
 * come up is rolled back by the boot loader.
 */
#include <cstdio>
#include <cstring>
extern "C" {
#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
}
#include "core/update_confirm.hpp"
#include "core/command_sig.hpp"
#include "core/image_board.hpp"
#include "core/netplan.hpp"
#include "log_buffer.hpp"
#include "psram_mem.hpp"
#include "improv_serial.hpp"
#include "ble_provision.hpp"
#include "gateway_rescue.hpp"
#include "github_update.hpp"
#include "clock_sync.hpp"
#include "mqtt_link.hpp"
#include "node_health.hpp"
#include "node_control.hpp"
#include "network.hpp"
#include "node_store.hpp"
#include "alarm_manager.hpp"
#include "relay_outputs.hpp"
#include "web_server.hpp"
#include "zigbee_bridge.hpp"

namespace {
constexpr char kTag[] = "armor-node";

// While the node has no user, says every 15 seconds how to set it up. The code appears only here, on the USB console.
void setup_reminder_task(void*) {
  for (;;) {
    if (!armor::store::users_empty()) vTaskDelete(nullptr);
    const armor::network::Status n = armor::network::status();
    bool random_pin = false;
    std::string fixed_pin;   // the PIN the operator chose (ble.passkey_mode "fixed"), empty otherwise
    armor::store::with_settings([&](const armor::config::Settings& s) { random_pin = s.ble_passkey == armor::config::BlePasskeyMode::kRandomDisplay; if (s.ble_passkey == armor::config::BlePasskeyMode::kFixed) fixed_pin = s.ble_passkey_pin; });
    if (random_pin) {
      // To the cable's console only: the log the panel shows is read by anyone signed in, and the set-up code and the PIN made from it stay valid.
      std::printf("SETUP: this node has no user yet. Join the Wi-Fi \"%s\", open http://192.168.4.1/ and enter the setup code %s (to pair over Bluetooth the PIN is random and appears here when a phone starts pairing)\n",
               n.ap_ssid.empty() ? "ARMOR-SETUP-..." : n.ap_ssid.c_str(), armor::store::setup_code().c_str());
    } else {
    std::printf("SETUP: this node has no user yet. Join the Wi-Fi \"%s\", open http://192.168.4.1/ and enter the setup code %s (to pair over Bluetooth the phone asks for the PIN %06u)\n",
             n.ap_ssid.empty() ? "ARMOR-SETUP-..." : n.ap_ssid.c_str(), armor::store::setup_code().c_str(), static_cast<unsigned>(armor::auth::ble_effective_passkey(fixed_pin, armor::store::setup_code())));
    }
    vTaskDelay(pdMS_TO_TICKS(15000));
  }
}

// Holding the BOOT button for 8 seconds in the first 30 after power-up erases the settings and the users: the node is back in setup.
// (Skipped when the operator gave GPIO 0 to the radio, a relay or a zone.)
void boot_button_task(void*) {
  constexpr gpio_num_t kButton = GPIO_NUM_0;
  gpio_config_t io{};
  io.pin_bit_mask = 1ULL << kButton;
  io.mode = GPIO_MODE_INPUT;
  io.pull_up_en = GPIO_PULLUP_ENABLE;
  gpio_config(&io);
  int held_ms = 0;
  for (int elapsed_ms = 0; elapsed_ms < 30000; elapsed_ms += 100) {
    held_ms = gpio_get_level(kButton) == 0 ? held_ms + 100 : 0;
    if (held_ms >= 8000) {
      // Whoever stands at the node must not be able to wipe an alarm that is guarding the house: while it is armed or ringing the button does nothing.
      if (armor::manager::guarding()) { ESP_LOGW(kTag, "BOOT held for 8 s, but the alarm is armed: nothing is erased"); held_ms = 0; vTaskDelay(pdMS_TO_TICKS(100)); continue; }
      ESP_LOGW(kTag, "BOOT held for 8 s: erasing the settings and the users");
      armor::manager::forget();
      armor::store::factory_reset();
      armor::network::disconnect_before_restart();
      esp_restart();
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  vTaskDelete(nullptr);
}

// A freshly installed firmware is on probation (core/update_confirm.hpp): with its panel up it is confirmed once the node has the address it is set up for (its own access point counts only when no
// network is set up); without that for five minutes, or when the panel could not start, the boot loader goes back to the previous image.
constexpr std::uintptr_t kPanelOk = 1, kNeedsAddress = 2;
constexpr std::uint32_t kConfirmDeadlineS = 300;
void confirm_firmware_task(void* argument) {
  const auto flags = reinterpret_cast<std::uintptr_t>(argument);
  const bool panel_ok = (flags & kPanelOk) != 0;
  const esp_partition_t* running = esp_ota_get_running_partition();
  esp_ota_img_states_t state;
  if (esp_ota_get_state_partition(running, &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY) {
    if (!panel_ok) {
      ESP_LOGE(kTag, "the new firmware could not start its panel: going back to the previous one");
      esp_ota_mark_app_invalid_rollback_and_reboot();
    }
    armor::update_confirm::Facts facts;
    facts.needs_address = (flags & kNeedsAddress) != 0;
    auto verdict = armor::update_confirm::Verdict::kWait;
    while (verdict == armor::update_confirm::Verdict::kWait) {
      vTaskDelay(pdMS_TO_TICKS(5000));
      const armor::network::Status link = armor::network::status();
      facts.has_address = link.has_ip;
      facts.own_ap = link.ap_active;
      facts.up_s += 5;
      verdict = armor::update_confirm::judge(facts, kConfirmDeadlineS);
    }
    if (verdict == armor::update_confirm::Verdict::kGoBack) {
      ESP_LOGE(kTag, "the new firmware has %s: going back to the previous one", facts.needs_address ? "no address from the network" : "no way to be reached");
      esp_ota_mark_app_invalid_rollback_and_reboot();
    } else {
      esp_ota_mark_app_valid_cancel_rollback();
      ESP_LOGI(kTag, "the new firmware is confirmed");
    }
  }
  // The image that runs is a good one once its panel has stayed up (nothing is written while it is still on probation): it may be gone back to by hand.
  if (panel_ok) {
    vTaskDelay(pdMS_TO_TICKS(30000));
    armor::github_update::remember_running();
  }
  vTaskDelete(nullptr);
}
}  // namespace

extern "C" void app_main() {
  armor::logbuf::start();
  armor::memory::install_tls_allocator();   // TLS memory: the external RAM, and the internal one where a board has none
  armor::memory::start_monitor();           // the log says the state of the memory every minute
  armor::store::init();
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  const armor::config::Settings settings = armor::store::settings();
  // Users that are stored but cannot be read are not a new node: it keeps guarding with the settings it has (the panel still asks for the set-up code to create an administrator again).
  std::string stored_users;
  const bool users_damaged = armor::store::users_empty() && armor::store::blob_read("users", stored_users) && !stored_users.empty();
  const bool setup = armor::store::users_empty() && !users_damaged;
  if (users_damaged) ESP_LOGE(kTag, "the stored users cannot be read: the alarm keeps working; create an administrator again from the panel with the set-up code");
  armor::image_board::keep();   // the mark of the board this image was built for (what an upload of a firmware is checked against) stays in the image
  ESP_LOGI(kTag, "A.R.M.O.R. alarm node %s, firmware %s, MAC tail %s%s", settings.node_id.c_str(), esp_app_get_description()->version, armor::store::mac_tail().c_str(), setup ? ", NOT SET UP YET" : "");
  if (armor::store::settings_are_stored()) {
    const armor::config::Problems problems = armor::config::validate(settings);
    for (const armor::config::Problem& problem : problems) ESP_LOGE(kTag, "settings problem: %s (%s)", problem.path.c_str(), problem.code.c_str());
  }

  // What the server can order (armor/control/<node>/...: restart, pause, standby, identify, diagnostics, maintenance; two steps with a one-time token the node gives, never a factory reset).
  // A node that was put in standby boots straight into it, so this comes BEFORE the work starts. It listens from the broker's first connection, so it is set up before the link starts.
  if (!setup && settings.mqtt.enabled) {
    armor::node_control::Options control;
    control.node_id = settings.node_id;
    control.publish = [](const std::string& topic, const std::string& payload) { armor::mqtt_link::publish(topic, payload); };
    control.publish_retained = [](const std::string& topic, const std::string& payload) { armor::mqtt_link::publish_retained(topic, payload); };
    control.on_state = [](armor::control::State state) { armor::relay_outputs::hold_open(state != armor::control::State::kRunning); };   // paused or in standby: every relay is open and none moves
    // The orders to the node itself may need the same signature as the commands of the panel (server.control_require_sig); the nonces of the last ones are kept for the replay check.
    control.authorize = [require = settings.server.control_require_sig || (settings.control_require_sig && !settings.server.command_key.empty()), key = settings.server.command_key](const std::string& payload, std::string& plain) {
      static armor::command_sig::NonceCache nonces;
      const std::int64_t wall = armor::mqtt_link::clock_is_set() ? static_cast<std::int64_t>(armor::mqtt_link::wall_clock_ms()) : 0;
      return armor::command_sig::control_authorized(require, key, payload, nonces, wall, plain);
    };
    // A pause or a standby would leave the house unwatched: refused while the panel guards (server.refuse_pause_armed, on by default).
    if (settings.server.refuse_pause_armed) control.busy = [] { return armor::manager::guarding() ? armor::control::Busy::kGuarding : armor::control::Busy::kNone; };
    armor::node_control::start(control);
  }
  // The relays first (every one starts open), then the alarm that drives the siren through one of them. A node in setup guards nothing yet.
  if (!setup) {
    armor::relay_outputs::start(settings, settings.node_id, settings.server.command_key);   // every relay starts open
  }
  if (!setup) armor::manager::start(settings, [](const std::string& topic, const std::string& payload) { armor::mqtt_link::publish(topic, payload); });

  const armor::netplan::Plan plan = armor::netplan::plan_network(settings, setup, armor::store::setup_code(), armor::store::mac_tail(), armor::store::mac_sum());
  const bool network_ok = armor::network::start(settings, plan);
  if (network_ok && !plan.ap.enabled) {
    // Without an address after 90 s (no cable, no Wi-Fi it can join) the node would be unreachable: it opens the set-up access point again.
    armor::network::arm_rescue(armor::netplan::plan_network(settings, true, armor::store::setup_code(), armor::store::mac_tail(), armor::store::mac_sum()), 90);
  }
  if (!network_ok) ESP_LOGE(kTag, "the network could not be started: the node stays local");
  // A fixed address that is wrong: after a while with no answer from the gateway the set-up network opens beside it, and closes when the gateway is back (system.gateway_rescue).
  if (network_ok) {
    const armor::netplan::Plan rescue_plan = armor::netplan::plan_network(settings, true, armor::store::setup_code(), armor::store::mac_tail(), armor::store::mac_sum());
    armor::gatewayrescue::Config rescue;
    rescue.enabled = settings.gateway_rescue;
    rescue.setup = setup;
    rescue.dhcp = settings.ip.dhcp;
    rescue.own_access_point = plan.ap.enabled;
    rescue.station = plan.station;
    rescue.wired = plan.wired;
    rescue.after_s = settings.gateway_rescue_after_s;
    rescue.ap.ssid = rescue_plan.ap.ssid;
    rescue.ap.password = rescue_plan.ap.password;
    rescue.ap.country = rescue_plan.ap.country;
    rescue.ap.channel = rescue_plan.ap.channel;
    rescue.ap.max_clients = rescue_plan.ap.max_clients;
    rescue.ap.tx_power_dbm = rescue_plan.ap.tx_power_dbm;
    rescue.has_ip = [] { return armor::network::status().has_ip; };
    rescue.other_access_point = [] { return armor::network::status().ap_active; };
    rescue.broker_connected = [] { return armor::mqtt_link::connected(); };
    rescue.upload_running = [] { return armor::github_update::writing(); };
    armor::gatewayrescue::start(rescue);
  }
  armor::clocksync::start(settings);
  armor::improv_serial::start();   // Improv Wi-Fi over the USB cable (ESP Web Tools)
  const bool panel_ok = network_ok && armor::web::start(settings);
  if (!setup) armor::zigbee_bridge::listen_for_server(settings, settings.zigbee_local.bridge_state_topic);   // before the broker link starts: it subscribes with the first connection
  armor::mqtt_link::start(settings);
  // The health report every node says about itself (uptime, why it restarted, memory, link, broker reconnects, the last error): armor/health/<node>, see ARMOR-COMMON node_health.schema.json.
  if (!setup && settings.mqtt.enabled) {
    armor::node_health::Options health;
    health.node_id = settings.node_id;
    health.family = "alarm";
    health.publish = [](const std::string& topic, const std::string& payload) { armor::mqtt_link::publish(topic, payload); };
    health.connected = []() { return armor::mqtt_link::connected(); };
    armor::node_health::start(health);
  }
  if (!setup) { armor::zigbee_bridge::start(settings); armor::zigbee_bridge::start_network(settings); }   // the radio's serial line, lent to one client once the network is up

  // A periodic, unconditional restart the panel can turn on (0: never) - a board left running for weeks without anyone touching it.
  if (settings.auto_restart_hours > 0) armor::web::restart_after(static_cast<unsigned>(settings.auto_restart_hours) * 3600u * 1000u);

  if (setup) xTaskCreate(setup_reminder_task, "setup-hint", 3072, nullptr, 2, nullptr);
  bool button_is_a_pin = false;
  if (settings.zigbee.enabled && (settings.zigbee.rx == 0 || settings.zigbee.tx == 0 || settings.zigbee.reset == 0 || settings.zigbee.bootloader == 0)) button_is_a_pin = true;
  for (const auto& relay : settings.relays) if (relay.enabled && relay.pin == 0) button_is_a_pin = true;
  for (const auto& zone : settings.zones) if (zone.enabled && zone.pin == 0) button_is_a_pin = true;
  for (const auto& button : settings.buttons) if (button.enabled && button.pin == 0) button_is_a_pin = true;
#if CONFIG_ARMOR_BOOT_FACTORY_RESET
  if (!button_is_a_pin) xTaskCreate(boot_button_task, "boot-button", 3072, nullptr, 2, nullptr);
#endif
  // an address is expected when the node is set up for a network (the rescue access point opened later does not change that)
  const std::uintptr_t confirm_flags = (panel_ok ? kPanelOk : 0) | ((plan.station || plan.wired) && !plan.ap.setup ? kNeedsAddress : 0);
  xTaskCreate(confirm_firmware_task, "confirm", 4096, reinterpret_cast<void*>(confirm_flags), 2, nullptr);
  // Bluetooth goes last: its controller takes a large share of the internal memory, and every task above (the broker link, the health report, the confirmation of a new image) must already exist.
  armor::ble_provision::start(settings, setup);   // only when the settings say so: Bluetooth stays unused otherwise
}
