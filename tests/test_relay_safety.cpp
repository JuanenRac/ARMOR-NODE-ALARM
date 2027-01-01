// Host tests of two protections of the relay outputs: the orders of the broker that must be signed (remote.require_sig) and the dead time of an interlock.
// Copyright (C) 2026 JuanenRac (Electro Hobby 3D) <electrohobby3d@gmail.com>. GPL-3.0-or-later.
#include <cstdio>
#include <string>

#include "../core/io_config.hpp"
#include "../core/relay_bank.hpp"
#include "../core/relay_remote.hpp"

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

static const std::string kKey(64, 'a');

static std::string signed_order(const std::string& relay, const std::string& state, const std::string& nonce, const std::string& key = kKey) {
  const std::string body = "{\"relay\":\"" + relay + "\",\"state\":\"" + state + "\",\"nonce\":\"" + nonce + "\"}";
  return body.substr(0, body.size() - 1) + ",\"sig\":\"" + command_sig::signature_of(key, body) + "\"}";
}

static void test_signed_orders() {
  command_sig::NonceCache cache;
  // an unsigned word, as the broker could be told by anyone it allows, is not taken
  for (const char* plain : {"ON", "OFF", "{\"relay\":\"pump\",\"state\":\"ON\"}"}) CHECK(relays::parse_signed_broker_command("pump", plain, kKey, cache, 0) == relays::Action::kNone);
  CHECK(relays::parse_signed_broker_command("pump", signed_order("pump", "ON", "0000000000000001"), kKey, cache, 0) == relays::Action::kOn);
  CHECK(relays::parse_signed_broker_command("pump", signed_order("pump", "ON", "0000000000000001"), kKey, cache, 0) == relays::Action::kNone);   // the same order again
  CHECK(relays::parse_signed_broker_command("lamp", signed_order("pump", "ON", "0000000000000002"), kKey, cache, 0) == relays::Action::kNone);   // for another relay
  CHECK(relays::parse_signed_broker_command("pump", signed_order("pump", "OFF", "0000000000000003"), kKey, cache, 0) == relays::Action::kOff);
  CHECK(relays::parse_signed_broker_command("pump", signed_order("pump", "TOGGLE", "0000000000000004"), kKey, cache, 0) == relays::Action::kNone);
  CHECK(relays::parse_signed_broker_command("pump", signed_order("pump", "ON", "0000000000000005", std::string(64, 'b')), kKey, cache, 0) == relays::Action::kNone);
  CHECK(relays::parse_signed_broker_command("pump", signed_order("pump", "ON", "0000000000000006"), "", cache, 0) == relays::Action::kNone);   // no key: nothing is taken
}

static void test_dead_time() {
  config::IoSettings io;
  io.relays[0].enabled = true; io.relays[0].name = "grid";
  io.relays[1].enabled = true; io.relays[1].name = "generator"; io.relays[1].interlock = "grid";
  CHECK(io.interlock_dead_ms == 500 && !io.remote.require_sig);
  relays::Bank bank(io);
  CHECK(bank.set(0, true, false, 1000));
  CHECK(!bank.set(1, true, false, 1100));                         // its partner is closed
  CHECK(bank.set(0, false, false, 2000));
  CHECK(!bank.set(1, true, false, 2000) && bank.blocked_by(1, 2499) == 0);   // it has only just been told to open
  CHECK(bank.set(1, true, false, 2500) && bank.is_on(1));
  CHECK(bank.set(1, false, false, 3000) && !bank.set(0, true, false, 3100));   // the rule works both ways
  CHECK(bank.set(0, true, true, 3100));                           // the siren is never held back
  io.interlock_dead_ms = 0;
  relays::Bank at_once(io);
  CHECK(at_once.set(0, true, false, 10) && at_once.set(0, false, false, 20) && at_once.set(1, true, false, 20));
}

int main() {
  test_signed_orders();
  test_dead_time();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
