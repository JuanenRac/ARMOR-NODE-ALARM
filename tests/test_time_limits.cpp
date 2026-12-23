// ARMOR-NODE-ALARM - host tests of the limits and the failures of the two time rules with no library behind them: the calendar arithmetic of the clock's offset and the heartbeat of the watched tasks.
// Copyright (C) 2026 JuanenRac (Electro Hobby 3D) <electrohobby3d@gmail.com>. GPL-3.0-or-later.
// Nothing here touches hardware: the times are numbers the test chooses, including a clock that goes back.
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#if __has_include("../core/civil_time.hpp")
#include "../core/civil_time.hpp"
#include "../core/task_beat.hpp"
#else
#include "../main/core/civil_time.hpp"
#include "../main/core/task_beat.hpp"
#endif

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

using namespace armor::civil;
using namespace armor::taskbeat;

static void test_civil_days_known_dates() {
  CHECK(days_from_civil(1970, 1, 1) == 0);
  CHECK(days_from_civil(1969, 12, 31) == -1);            // before the epoch is negative, not wrapped
  CHECK(days_from_civil(2000, 1, 1) == 10957);
  CHECK(days_from_civil(2024, 1, 1) == 19723);
  CHECK(days_from_civil(2024, 2, 29) == 19782);          // the leap day exists
  CHECK(days_from_civil(2024, 3, 1) - days_from_civil(2024, 2, 28) == 2);
  CHECK(days_from_civil(1900, 3, 1) - days_from_civil(1900, 2, 28) == 1);   // 1900 is not a leap year
  CHECK(days_from_civil(2000, 3, 1) - days_from_civil(2000, 2, 28) == 2);   // 2000 is
  CHECK(days_from_civil(2100, 3, 1) - days_from_civil(2100, 2, 28) == 1);   // 2100 is not
}

static void test_civil_year_boundaries() {
  CHECK(days_from_civil(2025, 1, 1) - days_from_civil(2024, 12, 31) == 1);
  CHECK(days_from_civil(2025, 1, 1) - days_from_civil(2024, 1, 1) == 366);
  CHECK(days_from_civil(2026, 1, 1) - days_from_civil(2025, 1, 1) == 365);
  CHECK(days_from_civil(2000, 1, 1) - days_from_civil(1999, 1, 1) == 365);
  CHECK(days_from_civil(2001, 1, 1) - days_from_civil(2000, 1, 1) == 366);
  CHECK(days_from_civil(1970, 3, 1) - days_from_civil(1970, 2, 1) == 28);   // January and February are counted as the end of the previous year inside the formula
  CHECK(days_from_civil(1970, 2, 1) - days_from_civil(1970, 1, 1) == 31);
}

static void test_seconds_as_utc() {
  CHECK(seconds_as_utc(1970, 1, 1, 0, 0, 0) == 0);
  CHECK(seconds_as_utc(1970, 1, 1, 0, 0, 59) == 59);
  CHECK(seconds_as_utc(1970, 1, 1, 23, 59, 59) == 86399);
  CHECK(seconds_as_utc(1970, 1, 2, 0, 0, 0) == 86400);
  CHECK(seconds_as_utc(1969, 12, 31, 23, 59, 59) == -1);
  CHECK(seconds_as_utc(2000, 1, 1, 0, 0, 0) == 946684800LL);
  CHECK(seconds_as_utc(2038, 1, 19, 3, 14, 8) == 2147483648LL);   // past the signed 32-bit second
}

static void test_offset_from_utc() {
  const std::int64_t utc = seconds_as_utc(2026, 6, 1, 10, 0, 0);
  CHECK(utc_offset_minutes(utc, 2026, 6, 1, 10, 0, 0) == 0);
  CHECK(utc_offset_minutes(utc, 2026, 6, 1, 12, 0, 0) == 120);     // summer time of central Europe
  CHECK(utc_offset_minutes(utc, 2026, 6, 1, 11, 0, 0) == 60);
  CHECK(utc_offset_minutes(utc, 2026, 6, 1, 5, 0, 0) == -300);     // west of Greenwich
  CHECK(utc_offset_minutes(utc, 2026, 6, 1, 15, 30, 0) == 330);    // a zone that is not a whole hour
  CHECK(utc_offset_minutes(utc, 2026, 6, 1, 22, 45, 0) == 765);    // the largest quarter-hour zone (+12:45)
  CHECK(utc_offset_minutes(utc, 2026, 5, 31, 22, 0, 0) == -720);   // the local date is the day before
  CHECK(utc_offset_minutes(utc, 2026, 6, 2, 0, 0, 0) == 840);      // +14:00, the date is the day after
}

static void test_offset_across_calendar_edges() {
  const std::int64_t new_year = seconds_as_utc(2025, 1, 1, 0, 0, 0);
  CHECK(utc_offset_minutes(new_year, 2024, 12, 31, 19, 0, 0) == -300);   // the local clock is still in the old year
  CHECK(utc_offset_minutes(new_year, 2025, 1, 1, 9, 0, 0) == 540);
  const std::int64_t leap = seconds_as_utc(2024, 2, 28, 23, 0, 0);
  CHECK(utc_offset_minutes(leap, 2024, 2, 29, 1, 0, 0) == 120);          // across the leap day
  const std::int64_t before_epoch = seconds_as_utc(1969, 12, 31, 23, 0, 0);
  CHECK(utc_offset_minutes(before_epoch, 1970, 1, 1, 0, 0, 0) == 60);
}

static void test_offset_rounds_toward_zero() {
  // the offset is whole minutes: the seconds that do not fill one are dropped, with the same sign on both sides
  const std::int64_t utc = seconds_as_utc(2026, 6, 1, 10, 0, 0);
  CHECK(utc_offset_minutes(utc, 2026, 6, 1, 10, 1, 30) == 1);
  CHECK(utc_offset_minutes(utc, 2026, 6, 1, 9, 58, 30) == -1);
  CHECK(utc_offset_minutes(utc, 2026, 6, 1, 10, 0, 59) == 0);
  CHECK(utc_offset_minutes(utc, 2026, 6, 1, 9, 59, 1) == 0);
}

static void test_offset_with_a_wrong_clock() {
  // a node whose UTC time is far from the local reading (the clock was never set) gives a large offset, never a crash or a wrap
  CHECK(utc_offset_minutes(0, 2026, 6, 1, 12, 0, 0) == static_cast<int>(seconds_as_utc(2026, 6, 1, 12, 0, 0) / 60));
  CHECK(utc_offset_minutes(seconds_as_utc(2026, 6, 1, 12, 0, 0), 1970, 1, 1, 0, 0, 0) < 0);
}

static void test_is_stuck_limit() {
  const std::uint64_t limit = 1000;
  CHECK(!is_stuck(1000, 0, 0, limit));       // exactly at the limit is not yet stuck
  CHECK(is_stuck(1001, 0, 0, limit));        // one millisecond more is
  CHECK(!is_stuck(5000, 4500, 0, limit));
  CHECK(is_stuck(5600, 4500, 0, limit));
  CHECK(!is_stuck(0, 0, 0, limit));
  CHECK(is_stuck(1, 0, 0, 0));               // a limit of zero judges any silence
  CHECK(!is_stuck(0, 0, 0, 0));
}

static void test_is_stuck_counts_from_the_excuse() {
  const std::uint64_t limit = 1000;
  CHECK(!is_stuck(5000, 0, 4500, limit));    // the silence is counted from the end of the excuse, not from the last beat
  CHECK(is_stuck(5501, 0, 4500, limit));
  CHECK(!is_stuck(5500, 0, 4500, limit));
  CHECK(!is_stuck(5000, 0, 9000, limit));    // an excuse that reaches the future is never stuck
  CHECK(is_stuck(5501, 4500, 100, limit));   // an old excuse does not move the start before the last beat
}

static void test_is_stuck_when_the_clock_goes_back() {
  const std::uint64_t limit = 1000;
  CHECK(!is_stuck(100, 5000, 0, limit));      // now before the last beat: the subtraction would wrap, the answer is "not stuck"
  CHECK(!is_stuck(100, 5000, 7000, limit));
  CHECK(!is_stuck(0, UINT64_MAX, 0, limit));
  CHECK(!is_stuck(UINT64_MAX, UINT64_MAX, 0, limit));
  CHECK(is_stuck(UINT64_MAX, 0, 0, limit));   // the largest time is a plain long silence
}

static void test_excused_by_each_reason_and_the_start() {
  Excuses none;
  CHECK(!excused(none, kStartGraceMs));
  CHECK(excused(none, kStartGraceMs - 1));    // the first minutes of a run are never judged
  CHECK(excused(none, 0));
  Excuses battery; battery.battery_busy = true;
  Excuses writing; writing.writing_firmware = true;
  Excuses paused; paused.not_working = true;
  Excuses restart; restart.restart_pending = true;
  CHECK(excused(battery, kStartGraceMs * 10));
  CHECK(excused(writing, kStartGraceMs * 10));
  CHECK(excused(paused, kStartGraceMs * 10));
  CHECK(excused(restart, kStartGraceMs * 10));
  CHECK(kLimitMs > kStartGraceMs);            // the limit is longer than the grace, or a task could be found stuck at the first judging
}

static void test_board_refuses_bad_names_and_a_full_table() {
  Board board;
  CHECK(board.add(nullptr, 0) == -1);
  CHECK(board.add("", 0) == -1);
  CHECK(board.size() == 0u);
  for (std::size_t i = 0; i < kMaxWatched; ++i) {
    char name[32];
    std::snprintf(name, sizeof(name), "t%zu", i);
    CHECK(board.add(name, 10) == static_cast<int>(i));
  }
  CHECK(board.size() == kMaxWatched);
  CHECK(board.add("one-more", 10) == -1);     // the table is full: refused, nothing is overwritten
  CHECK(board.size() == kMaxWatched);
  CHECK(board.add("t3", 20) == 3);            // a name that is already there is still found when the table is full
  CHECK(board.last(3) == 20u);
}

static void test_board_long_names_collapse() {
  Board board;
  const int first = board.add("abcdefghijklmnop", 5);     // 16 characters: only 15 are kept
  CHECK(first == 0);
  CHECK(board.add("abcdefghijklmnoX", 6) == first);       // the same first 15 characters is the same task
  CHECK(board.size() == 1u);
  CHECK(board.add("abcdefghijklmn", 7) == 1);             // shorter, so a different one
}

static void test_board_beat_limits() {
  Board board;
  const int index = board.add("radar", 100);
  board.beat(-1, 500);                                     // out of range: ignored, no crash
  board.beat(static_cast<int>(kMaxWatched), 500);
  board.beat(1000, 500);
  CHECK(board.last(index) == 100u);
  CHECK(board.last(-1) == 0u);
  CHECK(board.last(static_cast<int>(kMaxWatched)) == 0u);
  board.beat(index, 700);
  CHECK(board.last(index) == 700u);
}

static void test_board_stuck_and_removed() {
  Board board;
  const int quiet = board.add("quiet", 0);
  const int busy = board.add("busy", 0);
  const std::uint64_t now = kLimitMs + 100;
  board.beat(busy, now - 10);
  const std::vector<std::string> found = board.stuck(now, 0);
  CHECK(found.size() == 1u);
  CHECK(found.size() == 1u && found[0] == "quiet");
  CHECK(board.stuck(kLimitMs, 0).empty());                 // exactly at the limit: nobody
  CHECK(board.stuck(now, now).empty());                    // excused up to now: nobody
  CHECK(board.stuck(now, 0, now + 1).empty());             // a longer limit given by the caller
  board.remove(quiet);
  CHECK(board.stuck(now, 0).empty());                      // a task that ended on purpose is not waited for
  board.remove(-1);                                        // out of range: ignored
  board.remove(1000);
  const int again = board.add("quiet", now);               // it starts again: found by name, counted as just beaten
  CHECK(again == quiet);
  CHECK(board.stuck(now + 10, 0).empty());
  CHECK(board.stuck(now + kLimitMs + 1, 0).size() == 2u);
}

static void test_board_with_a_clock_that_goes_back() {
  Board board;
  board.add("a", 1000000);
  CHECK(board.stuck(500, 0).empty());                      // the time is before the last beat: no wrapped subtraction, no false find
  CHECK(board.stuck(0, 0).empty());
}

static void test_excuse_moves_only_while_excused() {
  Excuse excuse;
  CHECK(excuse.until_ms() == 0u);
  excuse.look(false, 500);
  CHECK(excuse.until_ms() == 0u);
  excuse.look(true, 600);
  CHECK(excuse.until_ms() == 600u);
  excuse.look(false, 900);                                 // the excuse ended: the time stays where it was
  CHECK(excuse.until_ms() == 600u);
  excuse.look(true, 1200);
  CHECK(excuse.until_ms() == 1200u);
  // the silence of a task is counted only from the end of the excuse
  CHECK(!is_stuck(1200 + kLimitMs, 0, excuse.until_ms(), kLimitMs));
  CHECK(is_stuck(1200 + kLimitMs + 1, 0, excuse.until_ms(), kLimitMs));
}

int main() {
  test_civil_days_known_dates();
  test_civil_year_boundaries();
  test_seconds_as_utc();
  test_offset_from_utc();
  test_offset_across_calendar_edges();
  test_offset_rounds_toward_zero();
  test_offset_with_a_wrong_clock();
  test_is_stuck_limit();
  test_is_stuck_counts_from_the_excuse();
  test_is_stuck_when_the_clock_goes_back();
  test_excused_by_each_reason_and_the_start();
  test_board_refuses_bad_names_and_a_full_table();
  test_board_long_names_collapse();
  test_board_beat_limits();
  test_board_stuck_and_removed();
  test_board_with_a_clock_that_goes_back();
  test_excuse_moves_only_while_excused();
  if (failures != 0) {
    std::printf("%d of %d checks FAILED\n", failures, checks);
    return 1;
  }
  std::printf("time limits: %d checks passed\n", checks);
  return 0;
}
