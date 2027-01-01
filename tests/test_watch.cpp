// Copyright (C) 2026 JuanenRac (Electro Hobby 3D) <electrohobby3d@gmail.com>
// GPL-3.0-or-later - see LICENSE
// ARMOR-NODE-ALARM - host tests of what the panel does about a Zigbee sensor that says nothing (silent, or never heard) and about a siren that does not confirm its command. No radio was used.
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "../core/alarm_config.hpp"
#include "../core/alarm_runner.hpp"
#include "../core/local_zigbee.hpp"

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

constexpr std::uint64_t kMinute = 60'000;

static config::Settings two_sensors() {
  config::Settings s = config::default_settings("a1b2c3");
  s.zigbee.enabled = true;
  s.zones[0].enabled = true; s.zones[0].id = "front-door"; s.zones[0].kind = alarm::ZoneKind::kInstant; s.zones[0].zigbee = "00158d0001a2b3c4"; s.zones[0].pin = -1;
  s.zones[1].enabled = true; s.zones[1].id = "smoke"; s.zones[1].kind = alarm::ZoneKind::kAlways; s.zones[1].zigbee = "00158d0001a2b3c5"; s.zones[1].pin = -1;
  s.panel.pin = "1234"; s.panel.timing.exit_delay_s = 1; s.panel.timing.entry_delay_s = 5; s.panel.timing.siren_max_s = 60; s.panel.timing.zigbee_silence_min = 10;
  return s;
}

static void run(alarm::Runner& node, std::uint64_t from, int turns = 20) { for (int i = 1; i <= turns; ++i) node.tick(from + static_cast<std::uint64_t>(i) * 100); }

static bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

// A door sensor whose battery died while the house was armed: once disarmed, the house can be armed again by leaving it out.
static void test_rearm_after_a_dead_sensor() {
  alarm::Runner node(two_sensors());
  node.radio_held(true, 0);
  node.feed_zigbee("front-door", alarm::ZoneState::kNormal, false, 0);
  node.feed_zigbee("smoke", alarm::ZoneState::kNormal, false, 0);
  CHECK(node.arm(alarm::Mode::kAway, false, 0) == alarm::Refusal::kNone);
  run(node, 0);
  node.feed_zigbee("smoke", alarm::ZoneState::kNormal, false, 11 * kMinute);
  node.tick(11 * kMinute);
  CHECK(node.panel().phase() == alarm::Phase::kAlarm);
  CHECK(node.disarm("1234", 11 * kMinute + 100) == alarm::Refusal::kNone);
  run(node, 11 * kMinute + 100);
  CHECK(node.zones()[0].silent && node.zones()[0].state == alarm::ZoneState::kTrouble);
  const std::uint64_t now = 11 * kMinute + 5000;
  CHECK(node.arm(alarm::Mode::kAway, false, now) == alarm::Refusal::kZonesOpen);
  CHECK(node.arm(alarm::Mode::kAway, true, now) == alarm::Refusal::kNone);
  run(node, now);
  CHECK(node.panel().phase() == alarm::Phase::kArmed && !node.siren() && node.panel().bypassed("front-door"));
}

// A sensor left out of a forced arming stays left out after a restart: the siren does not start on its own.
static void test_left_out_survives_a_restart() {
  const config::Settings s = two_sensors();
  alarm::Runner node(s);
  node.radio_held(true, 0);
  node.feed_zigbee("front-door", alarm::ZoneState::kNormal, false, 0);
  node.feed_zigbee("smoke", alarm::ZoneState::kNormal, false, 11 * kMinute);
  node.tick(11 * kMinute);
  CHECK(node.arm(alarm::Mode::kAway, true, 11 * kMinute) == alarm::Refusal::kNone);
  run(node, 11 * kMinute);
  CHECK(node.panel().phase() == alarm::Phase::kArmed);
  alarm::Panel::Saved saved;
  CHECK(alarm::parse_saved(alarm::saved_text(node.saved()), saved));
  alarm::Runner after(s);
  CHECK(after.restore(saved, 0));
  after.radio_held(true, 0);
  for (int minute = 1; minute <= 25; ++minute) { after.feed_zigbee("smoke", alarm::ZoneState::kNormal, false, minute * kMinute); after.tick(minute * kMinute); }
  CHECK(after.panel().phase() == alarm::Phase::kArmed && !after.siren() && after.panel().bypassed("front-door"));
}

// A sensor never heard is not "normal": the message says trouble, and arming needs force. It is not left out, so it guards as soon as it speaks.
static void test_never_heard() {
  alarm::Runner node(two_sensors());
  node.radio_held(true, 0);
  node.feed_zigbee("smoke", alarm::ZoneState::kNormal, false, 0);
  node.tick(100);
  const std::string message = node.state_json(1, 100);
  CHECK(has(message, "\"id\":\"front-door\",\"kind\":\"instant\",\"state\":\"trouble\""));
  CHECK(has(message, "\"open_zones\":[\"front-door\"]"));
  CHECK(node.arm(alarm::Mode::kAway, false, 200) == alarm::Refusal::kZonesOpen);
  CHECK(node.arm(alarm::Mode::kAway, true, 200) == alarm::Refusal::kNone);
  run(node, 200);
  CHECK(!node.panel().bypassed("front-door"));
  node.feed_zigbee("front-door", alarm::ZoneState::kTriggered, false, 5000);
  CHECK(node.panel().phase() == alarm::Phase::kAlarm);
}

// --- the siren on the radio ---
using Bytes = std::vector<std::uint8_t>;
constexpr std::uint64_t kSiren = 0x00158D0001FFEE01ULL;

static void feed(zigbee::LocalZigbee& z, znp::Type type, std::uint8_t subsystem, std::uint8_t command, Bytes data, std::uint64_t now) {
  const Bytes bytes = znp::encode(znp::Frame{type, subsystem, command, std::move(data)});
  z.feed(bytes.data(), bytes.size(), now);
}
static std::vector<znp::Frame> sent_by(zigbee::LocalZigbee& z) {
  znp::Parser p;
  for (const std::uint8_t b : z.take_output()) p.feed(b);
  std::vector<znp::Frame> warnings;
  znp::Frame f;
  while (p.pop(f)) if (f.is(znp::Type::kSreq, znp::sub::kAf, 0x01)) warnings.push_back(f);
  return warnings;
}
// brought up by the coordinator's own announcement, with the siren's address learnt
static std::uint64_t ready(zigbee::LocalZigbee& z) {
  std::uint64_t now = 1000;
  z.begin(now);
  feed(z, znp::Type::kSrsp, znp::sub::kSys, 0x01, {0x79, 0x00}, now);
  feed(z, znp::Type::kSrsp, znp::sub::kAf, 0x00, {0x00}, now);
  feed(z, znp::Type::kAreq, znp::sub::kZdo, 0xC0, {0x09}, now);
  Bytes address{0};
  znp::put64(address, kSiren); znp::put16(address, 0x4444); address.push_back(0); address.push_back(0);
  feed(z, znp::Type::kAreq, znp::sub::kZdo, 0x80, address, now);
  sent_by(z);
  return now;
}

static void test_the_siren_command_is_repeated_until_confirmed() {
  zigbee::LocalZigbee z({}, {{kSiren}});
  std::uint64_t now = ready(z);
  CHECK(z.state() == zigbee::LocalZigbee::State::kReady);
  CHECK(z.siren(true, 60) == 1);
  const auto first = sent_by(z);
  CHECK(first.size() == 1);
  for (int i = 0; i < 30; ++i) z.tick(now += 100);   // 3 s with no confirmation: the command went out again
  const auto again = sent_by(z);
  CHECK(again.size() == 1);
  if (again.size() == 1) {
    feed(z, znp::Type::kAreq, znp::sub::kAf, 0x80, {0x00, 0x01, again[0].data[6]}, now);   // AF_DATA_CONFIRM of that transaction
    for (int i = 0; i < 100; ++i) z.tick(now += 100);
    CHECK(sent_by(z).empty());
  }
  // never confirmed: a few tries, then it gives up
  CHECK(z.siren(false, 0) == 1);
  std::size_t total = sent_by(z).size();
  for (int i = 0; i < 600; ++i) { z.tick(now += 100); total += sent_by(z).size(); }
  CHECK(total == static_cast<std::size_t>(zigbee::LocalZigbee::kTries));
}

int main() {
  test_rearm_after_a_dead_sensor();
  test_left_out_survives_a_restart();
  test_never_heard();
  test_the_siren_command_is_repeated_until_confirmed();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
