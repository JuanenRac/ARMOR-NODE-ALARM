// ARMOR-NODE-ALARM - the alarm at work, without the hardware: the wired zones' readings go in, the panel's state and the siren come out.
// Copyright (C) 2026 JuanenRac (Electro Hobby 3D) <electrohobby3d@gmail.com>. GPL-3.0-or-later.
//
// What the node does on every turn of its loop: each enabled zone's reading (millivolts at its pin, from the ADC) is classified (alarm_zone.hpp), debounced and handed to the panel
// (alarm_panel.hpp); the panel's clock runs; the siren is on while the panel says so; and the state message is made. The readings and the clock are handed in, so the firmware gives it the
// ADC and the tests give it numbers. A zone that has not been read yet counts as normal, and a zone whose pin cannot be read says nothing at all (it is never taken for a tamper).
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "alarm_config.hpp"
#include "alarm_message.hpp"
#include "alarm_panel.hpp"
#include "alarm_policy.hpp"
#include "alarm_zone.hpp"
#include "radio_watch.hpp"
#include "backup_battery.hpp"
#include "keypad.hpp"
#include "walk_test.hpp"
#include "command_sig.hpp"
#include "siren_loop.hpp"

namespace armor::alarm {

// What the panel's page shows of a zone, beyond what the message carries.
struct ZoneView {
  std::size_t number = 0;     // 1 to 8: its place in the settings
  bool enabled = false;
  std::string id, name;
  ZoneKind kind = ZoneKind::kInstant;
  ZoneState state = ZoneState::kNormal;
  bool bypassed = false;
  bool has_reading = false;
  double millivolts = 0;
  bool digital = false;       // a plain contact on a digital pin: no millivolts, only whether the pin is high
  bool pin_high = false;      // what a digital zone's pin read last
  bool zigbee = false;        // a Zigbee sensor, not a wired loop: it has no millivolts, and a reading only when the node holds the radio
  bool battery_low = false;   // what a Zigbee sensor says of its battery
  bool silent = false;        // a Zigbee sensor that has not been heard for longer than the limit of the settings (see Timing::zigbee_silence_min)
  std::uint64_t heard_ms = 0; // when a Zigbee sensor was last heard
};

// The answer to a command from the server.
struct Reply {
  bool understood = false;   // false: not the contract's command, no answer is sent
  bool signature_refused = false;   // the panel holds a command key and the command did not verify: no answer is sent (see `verdict`)
  command_sig::Verdict verdict = command_sig::Verdict::kOk;
  Command command;
  Refusal refusal = Refusal::kNone;
};

class Runner {
 public:
  explicit Runner(const config::Settings& settings)
      : settings_(settings), panel_(settings.panel.timing, zones_of(settings), settings.panel.pin),
        siren_loop_(settings.siren_loop.enabled, settings.siren_loop.limits, settings.siren_loop.timing),
        walk_(settings.walk_test.enabled), radio_watch_(settings.radio_watch.enabled, settings.radio_watch.limits),
        pad_(static_cast<std::uint32_t>(settings.keypad.idle_s) * 1000u, static_cast<std::size_t>(settings.keypad.max_digits)), battery_(settings.backup_battery.limits) {
    for (std::size_t i = 0; i < config::kZoneCount; ++i) {
      ZoneView& view = views_[i];
      const config::ZoneSetting& zone = settings.zones[i];
      view.number = i + 1; view.enabled = zone.enabled; view.zigbee = zone.is_zigbee(); view.digital = zone.is_digital(); view.id = zone.id; view.name = zone.name; view.kind = zone.kind;
      filters_[i] = Debouncer(static_cast<std::uint64_t>(zone.hold_ms));
    }
  }

  // The reading of zone `index` (0 to 7) in millivolts at its pin.
  void feed(std::size_t index, double millivolts, std::uint64_t now_ms) {
    if (index >= config::kZoneCount || !views_[index].enabled || views_[index].zigbee || views_[index].digital) return;
    ZoneView& view = views_[index];
    view.has_reading = true;
    unreadable_[index] = 0;
    view.millivolts = millivolts;
    const ZoneState stable = filters_[index].feed(classify_loop(millivolts, settings_.loop), now_ms);
    view.state = stable;
    note_walk(index, stable, now_ms);
    panel_.set_zone(view.id, stable, now_ms);
    view.bypassed = panel_.bypassed(view.id);
  }

  // The converter or the input of a wired zone gave no reading this round. After kUnreadableRounds rounds in a row the zone is in trouble: it is not guarding and the panel will not arm with it
  // (unless it is left out), instead of showing a normal zone that nobody is watching. It sounds nothing; a reading that comes back ends the trouble after the zone's own hold time.
  static constexpr std::uint8_t kUnreadableRounds = 5;
  void feed_unreadable(std::size_t index, std::uint64_t now_ms) {
    if (index >= config::kZoneCount || !views_[index].enabled || views_[index].zigbee) return;
    if (unreadable_[index] < kUnreadableRounds) ++unreadable_[index];
    if (unreadable_[index] < kUnreadableRounds) return;
    ZoneView& view = views_[index];
    view.state = ZoneState::kTrouble;
    panel_.set_zone(view.id, ZoneState::kTrouble, now_ms);
    view.bypassed = panel_.bypassed(view.id);
  }

  // The reading, in millivolts, of the return line of the siren (core/siren_loop.hpp); ignored when the loop is not supervised (siren_loop.enabled).
  void feed_siren_loop(double millivolts, std::uint64_t now_ms) { siren_loop_.feed(millivolts, panel_.siren(), now_ms); }
  // The converter gave no reading of the return line this round.
  void feed_siren_loop_unreadable(std::uint64_t now_ms) { siren_loop_.feed_unreadable(panel_.siren(), now_ms); }
  const SirenLoop& siren_loop() const { return siren_loop_; }

  // The level of the pin of a digital zone (a contact to ground, pulled up): true when the pin reads high. A zone that is not digital ignores it.
  void feed_digital(std::size_t index, bool pin_high, std::uint64_t now_ms) {
    if (index >= config::kZoneCount || !views_[index].enabled || !views_[index].digital) return;
    ZoneView& view = views_[index];
    const config::ZoneSetting& zone = settings_.zones[index];
    view.has_reading = true;
    unreadable_[index] = 0;
    view.pin_high = pin_high;
    const ZoneState stable = filters_[index].feed(classify_contact(pin_high, zone.contact != "no", zone.role == "tamper"), now_ms);
    view.state = stable;
    note_walk(index, stable, now_ms);
    panel_.set_zone(view.id, stable, now_ms);
    view.bypassed = panel_.bypassed(view.id);
  }

  // The level of a button's pin (pressed when it reads low). A press arms the panel once (no PIN: anyone may leave); the answer says whether it did, and why not. A button that is not
  // set up, or is not pressed, answers nothing.
  struct ButtonPress { bool fired = false; Refusal refusal = Refusal::kNone; Mode mode = Mode::kDisarmed; };
  ButtonPress feed_button(std::size_t index, bool pin_high, std::uint64_t now_ms) {
    ButtonPress press;
    if (index >= config::kButtonCount || !settings_.buttons[index].enabled) return press;
    if (!buttons_[index].feed(!pin_high, now_ms)) return press;
    press.fired = true;
    press.mode = settings_.buttons[index].action == "arm_stay" ? Mode::kStay : Mode::kAway;
    press.refusal = arm_checked(press.mode, false, now_ms, nullptr);
    return press;
  }

  // What a Zigbee sensor said (the node holds the radio): the state of its zone. An update for a zone that is not a Zigbee one is ignored.
  void feed_zigbee(const std::string& zone_id, ZoneState state, bool battery_low, std::uint64_t now_ms) {
    for (std::size_t slot = 0; slot < views_.size(); ++slot) {
      ZoneView& view = views_[slot];
      if (!view.enabled || !view.zigbee || view.id != zone_id) continue;
      view.has_reading = true;
      view.heard_ms = now_ms;
      view.silent = false;
      silence_tamper_[slot] = false;
      view.state = state;
      note_walk(slot, state, now_ms);
      view.battery_low = battery_low;
      panel_.set_zone(view.id, state, now_ms);
      view.bypassed = panel_.bypassed(view.id);
    }
  }

  void tick(std::uint64_t now_ms) {
    panel_.tick(now_ms);
    if (panel_.phase() == Phase::kDisarmed) left_out_.fill(false);   // a sensor left out lasts until the system is disarmed
    supervise_zigbee(now_ms);
    for (ZoneView& view : views_) if (view.enabled) view.bypassed = panel_.bypassed(view.id);
  }

  // Whether the node's work is on. Paused or in standby nothing is read and no siren sounds, so an arming would be a promise the node cannot keep: it is refused ("paused").
  void set_working(bool working) { working_ = working; }

  // From the panel's own page: arming needs no PIN, disarming does. (The panel's page arms without a profile; the server's command may carry one.)
  Refusal arm(Mode mode, bool force, std::uint64_t now_ms) { return arm_checked(mode, force, now_ms, nullptr); }
  // With the PIN not asked (the server's alarm.disarm_pin is "never", or this panel was told so) the PIN is neither read nor counted, and nobody is locked out.
  Refusal disarm(const std::string& pin, std::uint64_t now_ms) { return effective().pin_asked() ? panel_.disarm(pin, now_ms) : panel_.disarm_authorized(now_ms); }
  // Silences the siren with the system still armed: needs the PIN, like disarming.
  Refusal silence(const std::string& pin, std::uint64_t now_ms) { return effective().pin_asked() ? panel_.silence(pin, now_ms) : panel_.silence_authorized(now_ms); }
  // Whether the panel's page and the central's API ask for the PIN to disarm or silence.
  bool pin_asked() const { return effective().pin_asked(); }

  // The state of a Zigbee zone as the server tells it. It counts only while the server holds the radio: when this node holds it, the node hears the sensors itself and what the server says
  // would be older than what it hears. A message that is not the contract's, or for a zone that is not a Zigbee one, changes nothing. True when it was taken.
  // The server's options decide first (alarm_policy.hpp): a feed that is off, unsigned where a signature is required, signed wrongly or with a sequence number that does not go up changes nothing,
  // and the reason is kept (last_feed_verdict) for the panel's page and the log.
  bool handle_zone_feed(const std::string& text, std::uint64_t now_ms) {
    ZoneFeed feed;
    if (radio_) return false;
    if (!parse_zone_feed(text, feed)) { last_feed_verdict_ = FeedVerdict::kMalformed; return false; }
    last_feed_verdict_ = check_zone_feed(effective(), settings_.server, settings_.node_id, feed, last_feed_seq_);
    if (last_feed_verdict_ != FeedVerdict::kAccepted) { ++feeds_refused_; return false; }
    for (const ZoneView& view : views_) {
      if (view.enabled && view.zigbee && view.id == feed.zone_id) {
        feed_zigbee(feed.zone_id, feed.state, feed.battery_low, now_ms);
        return true;
      }
    }
    return false;
  }

  // The options the server keeps for this panel (armor/alarm/<node>/policy). A message that is not the contract's changes nothing. True when it was taken.
  // With server.policy_signature the message must carry the signature of the server (the nonce and the signature are taken off before the contract is read); the message is kept by the broker, so
  // its age is not checked: the signature stops a forged policy, and a nonce is taken once per start.
  bool handle_policy(const std::string& text) {
    Policy next;
    const config::Choice mode = settings_.server.policy_signature;
    const bool required = mode == config::Choice::kOn || (mode == config::Choice::kPolicy && command_sig::key_is_valid(settings_.server.command_key));
    std::string plain;
    if (!command_sig::control_authorized(required, settings_.server.command_key, text, nonces_, 0, plain)) return false;
    if (!parse_policy(plain, next)) return false;
    policy_ = next;
    return true;
  }
  void set_policy(const Policy& policy) { policy_ = policy; }
  const Policy& policy() const { return policy_; }
  Effective effective() const { return alarm::effective(settings_.server, policy_); }
  FeedVerdict last_feed_verdict() const { return last_feed_verdict_; }
  unsigned feeds_refused() const { return feeds_refused_; }

  // From the server, as a message. A command that is not the contract's is not understood and gets no answer.
  // `wall_ms` is the real time in milliseconds since 1970 (0 while the node has none): with a command key the freshness of a command is checked against it.
  Reply handle(const std::string& text, std::uint64_t now_ms, std::int64_t wall_ms = 0) {
    Reply reply;
    if (settings_.server.commands && !settings_.server.command_key.empty()) {
      reply.verdict = command_sig::verify(text, settings_.server.command_key, nonces_, wall_ms, settings_.server.persist_replay_floor ? command_floor_ms_ : 0);
      if (reply.verdict != command_sig::Verdict::kOk) { reply.signature_refused = true; return reply; }
      if (const std::int64_t stamp = command_sig::timestamp_of(text); stamp > command_floor_ms_) command_floor_ms_ = stamp;
    }
    Command command;
    if (!settings_.server.commands || !parse_command(text, settings_.node_id, command)) return reply;
    reply.understood = true;
    reply.command = command;
    reply.refusal = command.action == Action::kArm ? arm_checked(command.mode, command.force, now_ms, command.has_profile ? &command.profile : nullptr) : command.action == Action::kSilence ? panel_.silence_authorized(now_ms) : panel_.disarm_authorized(now_ms);
    return reply;
  }

  // What a restart must not forget (see Panel::saved): the manager keeps it in flash when it changes and gives it back at start.
  Panel::Saved saved() const { return panel_.saved(); }
  // The profile the panel was armed with (kept in flash by the manager) goes back with it, so that the house is guarded the way it was.
  const ArmProfile* profile() const { return panel_.profile(); }
  bool restore(const Panel::Saved& saved, std::uint64_t now_ms, const ArmProfile* profile = nullptr) {
    const bool armed = panel_.restore(saved, now_ms, profile);
    for (ZoneView& view : views_) if (view.enabled) view.bypassed = panel_.bypassed(view.id);
    // A Zigbee sensor that was left out stays left out after a restart: still silent, it must not be taken for sabotage.
    if (armed) for (std::size_t i = 0; i < views_.size(); ++i) left_out_[i] = views_[i].enabled && views_[i].zigbee && views_[i].bypassed;
    return armed;
  }

  // A Zigbee sensor that went quiet is lost (a flat battery, an inhibited radio) and must not keep its last "normal": past the limit it is marked silent and, while the system is armed
  // or arming, its zone says tamper until it is heard again. With the limit at 0 nothing is supervised. A sensor never heard is judged from the moment the node began to listen (the
  // start, or the moment the radio changed hands): one that was dead from the start is how a perimeter is defeated too.
  // Whether the radio is this node's: the sensors reach the node itself while it holds the radio, and reach it through the server's feed otherwise; either way what is not heard for the
  // limit is lost. When the radio changes hands the sensors are given their whole allowance again from that moment.
  void radio_held(bool held, std::uint64_t now_ms) {
    if (held != radio_) { for (ZoneView& view : views_) if (view.zigbee) { view.heard_ms = now_ms; view.silent = false; } listening_since_ms_ = now_ms; }
    radio_ = held;
  }

  void supervise_zigbee(std::uint64_t now_ms) {
    const std::uint64_t limit = static_cast<std::uint64_t>(settings_.panel.timing.zigbee_silence_min) * 60000ULL;
    if (limit == 0) return;
    for (ZoneView& view : views_) {
      if (!view.enabled || !view.zigbee) continue;
      const std::size_t slot = static_cast<std::size_t>(&view - views_.data());
      const std::uint64_t last = view.has_reading ? view.heard_ms : listening_since_ms_;
      const bool quiet = now_ms > last && now_ms - last > limit;   // heard after the caller read its clock: not quiet
      view.silent = quiet;
      if (quiet) judge_silent(slot, now_ms);
    }
  }

  void set_epoch(std::int64_t epoch) { panel_.set_epoch(epoch); }

  // What a restart must not forget about replays (setting server.persist_replay_floor): "<last zone-feed sequence>,<highest command timestamp>". Empty while the setting is off.
  bool persist_replay_floor() const { return settings_.server.persist_replay_floor; }
  std::string replay_text() const {
    if (!settings_.server.persist_replay_floor) return std::string();
    return std::to_string(last_feed_seq_) + "," + std::to_string(command_floor_ms_);
  }
  // Takes the text back; a record that cannot be read is ignored, and a value never lowers what the node already knows.
  void restore_replay(const std::string& text) {
    if (!settings_.server.persist_replay_floor) return;
    const std::size_t comma = text.find(',');
    if (comma == std::string::npos || comma == 0 || comma + 1 >= text.size() || text.size() > 40) return;
    std::uint64_t seq = 0, floor = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
      if (i == comma) continue;
      if (text[i] < '0' || text[i] > '9') return;
      std::uint64_t& target = i < comma ? seq : floor;
      target = target * 10 + static_cast<std::uint64_t>(text[i] - '0');
    }
    if (seq > last_feed_seq_) last_feed_seq_ = seq;
    if (static_cast<std::int64_t>(floor) > command_floor_ms_) command_floor_ms_ = static_cast<std::int64_t>(floor);
  }
  void restore_events(std::vector<Event> older) { panel_.restore_events(std::move(older)); }
  bool siren() const { return panel_.siren(); }
  bool siren_fire() const { return panel_.siren_fire(); }
  std::uint32_t siren_seconds_left(std::uint64_t now_ms) const { return panel_.siren_seconds_left(now_ms); }
  // Goes up every time the alarm starts the siren (or starts its time again): a siren on the radio has to be told again.
  std::uint32_t siren_generation() const { return panel_.siren_generation(); }
  const Panel& panel() const { return panel_; }
  const std::array<ZoneView, config::kZoneCount>& zones() const { return views_; }

  // The walk test (core/walk_test.hpp): only with the panel disarmed, only when the setting allows it. Arming ends it.
  bool start_walk_test(std::uint64_t now_ms) { return panel_.phase() == Phase::kDisarmed && walk_.start(now_ms, static_cast<std::uint32_t>(settings_.walk_test.seconds)); }
  void stop_walk_test() { walk_.stop(); }
  bool walk_test_running(std::uint64_t now_ms) const { return walk_.running(now_ms); }
  std::string walk_test_report(std::uint64_t now_ms) const {
    std::uint32_t enabled = 0;
    for (std::size_t i = 0; i < views_.size(); ++i) if (views_[i].enabled) enabled |= 1u << i;
    return walk_.report(now_ms, enabled);
  }

  // The suspicion of a jammed radio (core/radio_watch.hpp), from when each Zigbee sensor was last heard; call it now and then.
  RadioVerdict radio_verdict(std::uint64_t now_ms) {
    std::vector<std::uint64_t> heard;
    for (const ZoneView& view : views_) if (view.enabled && view.zigbee) heard.push_back(view.has_reading ? view.heard_ms : 0);
    return radio_watch_.update(heard, listening_since_ms_, now_ms);
  }
  bool locked_out(std::uint64_t now_ms) const { return panel_.locked_out(now_ms); }

  // The keypad at the door (core/keypad.hpp): a key pressed. Nothing happens while the setting is off. The `#` hands the digits typed to the panel exactly as its page would (the PIN is
  // checked, wrong ones count toward the lockout); `attempted` says whether a PIN was tried, and the result is the panel's answer.
  Refusal keypad_press(const KeyPress& key, std::uint64_t now_ms, bool& attempted) {
    attempted = false;
    if (!settings_.keypad.enabled) return Refusal::kNone;
    if (!pad_.press(key, now_ms)) return Refusal::kNone;
    attempted = true;
    return disarm(pad_.entered(), now_ms);
  }
  // The reading of the pin of the backup battery in millivolts; ignored while the setting is off.
  void battery_feed(double pin_mv) { if (settings_.backup_battery.enabled) battery_reading_ = battery_.update(pin_mv); }
  // What the keypad and the backup battery say now, as JSON for the panel's page (not part of the state message of the contract).
  std::string keypad_battery_json() const {
    static const char* const kNames[] = {"unknown", "missing", "critical", "low", "good"};
    std::string out = std::string("{\"keypad\":{\"enabled\":") + (settings_.keypad.enabled ? "true" : "false") + ",\"typed\":" + std::to_string(pad_.typed()) + "},\"backup_battery\":{\"enabled\":" +
                      (settings_.backup_battery.enabled ? "true" : "false") + ",\"state\":\"" + kNames[static_cast<int>(battery_reading_.state)] + "\",\"percent\":" + std::to_string(battery_reading_.percent) +
                      ",\"battery_mv\":" + std::to_string(static_cast<long long>(battery_reading_.battery_mv + 0.5)) + "}}";
    return out;
  }

  std::string state_json(std::uint64_t timestamp_ms, std::uint64_t now_ms) const {
    std::vector<ZoneReport> reports;
    std::vector<std::string> unread_zones;
    for (const ZoneView& view : views_) {
      if (!view.enabled) continue;
      // "normal" is not said of a sensor nothing is known of: the zone is in trouble until it is heard
      const bool unknown = unread(view) && view.state == ZoneState::kNormal;
      if (unread(view)) unread_zones.push_back(view.id);
      reports.push_back({view.id, view.name, view.kind, unknown ? ZoneState::kTrouble : view.state, view.bypassed});
    }
    return alarm::state_json(settings_.node_id, timestamp_ms, now_ms, panel_, panel_.locked_out(now_ms), settings_.server.commands, reports, siren_loop_.report(), unread_zones);
  }

  std::string result_json(std::uint64_t timestamp_ms, const Reply& reply) const { return alarm::result_json(settings_.node_id, timestamp_ms, reply.command, reply.refusal, panel_.phase()); }

 private:
  Policy policy_;
  FeedVerdict last_feed_verdict_ = FeedVerdict::kAccepted;
  command_sig::NonceCache nonces_;   // the nonces of the last signed commands that verified (a repeat is a replay)
  std::uint64_t last_feed_seq_ = 0;
  std::int64_t command_floor_ms_ = 0;   // the highest timestamp_ms of a signed command taken
  unsigned feeds_refused_ = 0;
  bool radio_ = false;
  std::uint64_t listening_since_ms_ = 0;
  std::array<bool, config::kZoneCount> left_out_{};   // Zigbee sensors that were silent when a forced arming left them out

  std::array<bool, config::kZoneCount> silence_tamper_{};   // the zones whose "tamper" is only the silence of their sensor: a disarm takes it back
  bool working_ = true;

  // What the silence of a sensor makes of its zone. While the system guards it is sabotage. Disarmed (or for a sensor left out) it is a zone that cannot be read, so that it can be left
  // out of the next arming: a "tamper" can never be left out, and a dead battery would keep the house from being armed for ever. A smoke or panic zone is never left out, so it is not put
  // in trouble either (arm_checked looks at its silence itself). A tamper the sensor itself reported stays.
  void judge_silent(std::size_t slot, std::uint64_t now_ms) {
    ZoneView& view = views_[slot];
    const bool guarded = panel_.phase() != Phase::kDisarmed && !left_out_[slot];
    if (!guarded && view.state == ZoneState::kTamper && !silence_tamper_[slot]) return;
    const ZoneState wanted = guarded ? ZoneState::kTamper : view.kind == ZoneKind::kAlways ? ZoneState::kNormal : ZoneState::kTrouble;
    if (view.state == wanted) return;
    silence_tamper_[slot] = guarded;
    view.state = wanted;
    panel_.set_zone(view.id, wanted, now_ms);
  }

  // A Zigbee zone nothing is known of: its sensor went silent or has not been heard since the start.
  static bool unread(const ZoneView& view) { return view.enabled && view.zigbee && (view.silent || !view.has_reading); }

  // Arming looks at the Zigbee sensors that have gone silent, or have never been heard, as it looks at an open zone: without `force` it is refused ("zones_open"). With it the silent ones
  // are left out until the system is disarmed (a silent sensor that were let through would raise the alarm on the next turn, in the middle of the exit delay); one that has only not been
  // heard yet stays guarded and counts as soon as it speaks.
  Refusal arm_checked(Mode mode, bool force, std::uint64_t now_ms, const ArmProfile* profile) {
    if (!working_ && panel_.phase() == Phase::kDisarmed) return Refusal::kPaused;
    bool any_unread = false;
    if (panel_.phase() == Phase::kDisarmed && mode != Mode::kDisarmed) for (const ZoneView& view : views_) any_unread = any_unread || unread(view);
    // a siren that is cut stops an arming without `force` only when the settings say so (siren_loop.block_arming); it is reported in the state message either way
    if (settings_.siren_loop.block_arming && siren_loop_.fault() && panel_.phase() == Phase::kDisarmed && mode != Mode::kDisarmed && !force) return Refusal::kZonesOpen;
    if (any_unread && !force) return Refusal::kZonesOpen;
    const Refusal result = panel_.arm(mode, force, now_ms, profile);
    if (result == Refusal::kNone) walk_.stop();
    if (result == Refusal::kNone) for (std::size_t i = 0; i < views_.size(); ++i) left_out_[i] = views_[i].enabled && views_[i].zigbee && views_[i].silent;
    return result;
  }
  static std::vector<Zone> zones_of(const config::Settings& settings) {
    std::vector<Zone> zones;
    for (const config::ZoneSetting& zone : settings.zones) if (zone.enabled) zones.push_back({zone.id, zone.name, zone.kind});
    return zones;
  }

  config::Settings settings_;
  Panel panel_;
  SirenLoop siren_loop_;
  WalkTest walk_;
  RadioWatch radio_watch_;
  PinEntry pad_;
  BackupBattery battery_;
  BatteryReading battery_reading_;
  // A zone that is not normal while a walk test runs is written down (zone numbers start at 1).
  void note_walk(std::size_t index, ZoneState state, std::uint64_t now_ms) {
    if (state != ZoneState::kNormal) walk_.seen(index + 1, now_ms);
  }
  std::array<ZoneView, config::kZoneCount> views_;
  std::array<Debouncer, config::kZoneCount> filters_;
  std::array<std::uint8_t, config::kZoneCount> unreadable_{};
  std::array<ButtonFilter, config::kButtonCount> buttons_;
};

}  // namespace armor::alarm
