// Copyright (C) 2026 JuanenRac (Electro Hobby 3D) <electrohobby3d@gmail.com>
// GPL-3.0-or-later - see LICENSE
// ARMOR-NODE-ALARM - host tests of what is refused: arming while the node's work is off, and a save that changes what keeps the house while it is armed.
#include <cstdio>
#include <string>

#include "../core/alarm_config.hpp"
#include "../core/alarm_runner.hpp"

static int failures = 0;
static int checks = 0;
#define CHECK(condition)                                                              \
  do {                                                                                \
    ++checks;                                                                         \
    if (!(condition)) {                                                               \
      ++failures;                                                                     \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #condition);                \
    }                                                                                 \
  } while (0)

using namespace armor;

static void test_paused() {
  config::Settings s = config::default_settings("a1b2c3");
  s.zones[0].enabled = true; s.zones[0].id = "window";
  s.panel.pin = "1234";
  alarm::Runner node(s);
  node.set_working(false);
  CHECK(node.arm(alarm::Mode::kAway, false, 0) == alarm::Refusal::kPaused);
  CHECK(node.arm(alarm::Mode::kStay, true, 0) == alarm::Refusal::kPaused);
  CHECK(node.panel().phase() == alarm::Phase::kDisarmed);
  CHECK(std::string(alarm::refusal_text(alarm::Refusal::kPaused)) == "paused");
  node.set_working(true);
  CHECK(node.arm(alarm::Mode::kAway, false, 0) == alarm::Refusal::kNone);
}

static void test_touches_the_alarm() {
  config::Settings before = config::default_settings("a1b2c3");
  before.panel.pin = "1234";
  config::Settings after = before;
  CHECK(!config::touches_the_alarm(before, after));
  after.node_name = "hall";
  after.language = "es";
  after.sta.ssid = "casa";
  CHECK(!config::touches_the_alarm(before, after));   // the name, the language and the network may change while armed
  const auto changed = [&](auto&& change) { config::Settings other = before; change(other); return config::touches_the_alarm(before, other); };
  CHECK(changed([](config::Settings& s) { s.panel.pin = "9999"; }));
  CHECK(changed([](config::Settings& s) { s.panel.siren_relay = "siren"; }));
  CHECK(changed([](config::Settings& s) { s.panel.timing.entry_delay_s = 3600; }));
  CHECK(changed([](config::Settings& s) { s.zones[0].enabled = true; }));
  CHECK(changed([](config::Settings& s) { s.server.disarm_pin = config::PinChoice::kNever; }));
  CHECK(changed([](config::Settings& s) { s.server.commands = !s.server.commands; }));
  CHECK(changed([](config::Settings& s) { s.buttons[0].enabled = true; }));
  CHECK(changed([](config::Settings& s) { s.siren_loop.enabled = true; }));
  CHECK(changed([](config::Settings& s) { s.relays[0].pin = 5; }));
}

int main() {
  test_paused();
  test_touches_the_alarm();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
