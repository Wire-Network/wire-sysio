#include <boost/test/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fc/exception/exception.hpp>
#include <fc/log/logger.hpp>
#include <format>
#include <memory>
#include <mutex>
#include <thread>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <sysio/services/cron_service.hpp>

using namespace std::literals;
using svc = sysio::services::cron_service;

namespace {
  auto cron_service_factory(
    const std::optional<std::string>& name = std::nullopt,
    const std::optional<std::size_t>& worker_count = std::nullopt
  ) {
    return svc::create(
      svc::options{.name = name.value_or("cron_service_test"), .num_threads = worker_count.value_or(1)}
    );
  }

  // Utility: busy-wait with small sleeps until predicate true or timeout
  template <typename Pred>
  bool wait_until(
    Pred&& p,
    std::chrono::milliseconds timeout,
    std::chrono::milliseconds step = std::chrono::milliseconds(2)
  ) {
    auto start = std::chrono::steady_clock::now();
    while (!p()) {
      if (std::chrono::steady_clock::now() - start > timeout) return false;
      std::this_thread::sleep_for(step);
    }
    return true;
  }

  long current_ms_in_minute() {
    using namespace std::chrono;
    auto now = system_clock::now();
    auto tp_days = floor<days>(now);
    auto day_offset = now - tp_days;
    auto h = duration_cast<hours>(day_offset);
    day_offset -= h;
    auto m = duration_cast<minutes>(day_offset);
    day_offset -= m;
    auto ms = duration_cast<milliseconds>(day_offset);
    return static_cast<long>(ms.count());
  }

  using schedule_field = std::set<svc::job_schedule::schedule_value>;

  /// A schedule field listing each of `values` as an exact_value.
  schedule_field exact(const std::set<std::uint64_t>& values) {
    schedule_field field;
    for (std::uint64_t value : values)
      field.insert(svc::job_schedule::exact_value{value});
    return field;
  }

  std::string format_time(std::chrono::sys_time<std::chrono::milliseconds> tp) {
    using namespace std::chrono;
    const sys_days day = floor<days>(tp);
    const year_month_day ymd{day};
    const hh_mm_ss<milliseconds> tod{tp - day};
    return std::format("{}-{:02}-{:02} {:02}:{:02}:{:02}.{:03}", static_cast<int>(ymd.year()),
                       static_cast<unsigned>(ymd.month()), static_cast<unsigned>(ymd.day()), tod.hours().count(),
                       tod.minutes().count(), tod.seconds().count(), tod.subseconds().count());
  }

  std::string format_time(svc::time_point tp) {
    return format_time(std::chrono::floor<std::chrono::milliseconds>(tp));
  }

  /// A calendar rule with an independent, day-by-day answer to "when does it next fire". Empty sets match any value;
  /// weekdays count from Sunday as 0, and 7 is Sunday too. It fires once on each matching day, at `time_of_day`.
  struct date_rule {
    std::set<std::uint64_t> months;
    std::set<std::uint64_t> days_of_month;
    std::set<std::uint64_t> weekdays;
    std::chrono::milliseconds time_of_day{};

    svc::job_schedule schedule() const {
      const std::chrono::hh_mm_ss<std::chrono::milliseconds> tod{time_of_day};
      svc::job_schedule s;
      s.milliseconds = exact({static_cast<std::uint64_t>((tod.seconds() + tod.subseconds()).count())});
      s.minutes      = exact({static_cast<std::uint64_t>(tod.minutes().count())});
      s.hours        = exact({static_cast<std::uint64_t>(tod.hours().count())});
      s.day_of_month = exact(days_of_month);
      s.month        = exact(months);
      s.day_of_week  = exact(weekdays);
      return s;
    }

    bool matches(std::chrono::sys_days day) const {
      const std::chrono::year_month_day ymd{day};
      const unsigned weekday = std::chrono::weekday{day}.c_encoding();
      return (months.empty() || months.contains(static_cast<unsigned>(ymd.month()))) &&
             (days_of_month.empty() || days_of_month.contains(static_cast<unsigned>(ymd.day()))) &&
             (weekdays.empty() || weekdays.contains(weekday) || (weekday == 0 && weekdays.contains(7)));
    }

    /// The first firing strictly after `after`, found by walking one Gregorian cycle day by day.
    std::optional<std::chrono::sys_time<std::chrono::milliseconds>> next_after(svc::time_point after) const {
      using namespace std::chrono;
      const sys_days first = floor<days>(after);
      for (sys_days day = first; day <= first + days{400 * 366}; day += days{1}) {
        if (matches(day) && day + time_of_day > after)
          return day + time_of_day;
      }
      return std::nullopt;
    }
  };

  /// Blocks callers of wait() until open(), for at most ten seconds so a failing test cannot hang.
  class gate {
  public:
    void open() {
      {
        std::scoped_lock lock(_mutex);
        _open = true;
      }
      _cv.notify_all();
    }

    void wait() {
      std::unique_lock lock(_mutex);
      _cv.wait_for(lock, std::chrono::seconds(10), [this] { return _open; });
    }

  private:
    std::mutex _mutex;
    std::condition_variable _cv;
    bool _open = false;
  };

  const svc::job_schedule every_100ms{.milliseconds = {svc::job_schedule::step_value{100}}};
  const svc::job_metadata_t exclusive{.one_at_a_time = true};

  /// The most invocations of an `every_100ms` job counted `elapsed` after one is released: one already started, one
  /// per trigger in the window, and one for a trigger dispatched late.
  int most_calls_after_release(std::chrono::steady_clock::duration elapsed) {
    return 3 + static_cast<int>(elapsed / std::chrono::milliseconds(100));
  }
}

BOOST_AUTO_TEST_SUITE(cron_service)

  // -----------------------------------------------------------------------
  // Original tests — adapted for new API
  // -----------------------------------------------------------------------

  BOOST_AUTO_TEST_CASE(create_with_options_and_basic_add) try {
    std::atomic_int calls{0};
    auto service = cron_service_factory("cron_service_test_A", 2);

    svc::job_schedule s;
    s.milliseconds.insert(svc::job_schedule::step_value{1000}); // every second

    auto id = service->add(
      s,
      [&]() {
        calls.fetch_add(1);
      }
    );
    BOOST_CHECK(id > 0);

    // With wildcard schedule (fires every second at each ms), expect invocations
    bool ok = wait_until(
      [&]() {
        return calls.load() >= 3;
      },
      std::chrono::milliseconds(5000)
    );
    BOOST_CHECK(ok);

    service->cancel(id);

    int snapshot = calls.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    // After cancel, calls should not increase significantly
    BOOST_CHECK_LE(calls.load() - snapshot, 1);
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(milliseconds_field_precise_triggers_same_second) try {
    std::atomic_int calls{0};
    auto service = cron_service_factory("cron_service_test_ms", 1);

    // Build a schedule for a few ms offsets
    auto now_ms = current_ms_in_minute();
    svc::job_schedule s;
    s.milliseconds.insert(svc::job_schedule::exact_value{static_cast<std::uint64_t>((now_ms + 100) % 60000)});
    s.milliseconds.insert(svc::job_schedule::exact_value{static_cast<std::uint64_t>((now_ms + 200) % 60000)});
    s.milliseconds.insert(svc::job_schedule::exact_value{static_cast<std::uint64_t>((now_ms + 300) % 60000)});

    auto id = service->add(
      s,
      [&]() {
        calls.fetch_add(1);
      }
    );
    BOOST_REQUIRE(id > 0);

    // We expect three callbacks within a reasonable time
    bool ok = wait_until(
      [&]() {
        return calls.load() >= 3;
      },
      std::chrono::milliseconds(3000)
    );
    BOOST_CHECK(ok);
    service->cancel(id);

    int snapshot = calls.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    BOOST_CHECK_LE(calls.load() - snapshot, 1);
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(cancel_all_stops_multiple_jobs) try {
    std::atomic_int a{0}, b{0};
    auto service = cron_service_factory("cron_service_test_cancel_all", 2);

    svc::job_schedule s;
    s.milliseconds.insert(svc::job_schedule::step_value{1000}); // every second
    auto id1 = service->add(
      s,
      [&]() {
        a.fetch_add(1);
      }
    );
    auto id2 = service->add(
      s,
      [&]() {
        b.fetch_add(1);
      }
    );
    BOOST_REQUIRE(id1 != id2);

    bool a_started = wait_until(
      [&]() {
        return a.load() > 0;
      },
      std::chrono::milliseconds(3000)
    );
    bool b_started = wait_until(
      [&]() {
        return b.load() > 0;
      },
      std::chrono::milliseconds(3000)
    );
    BOOST_CHECK(a_started && b_started);

    service->cancel_all();
    int a_snap = a.load();
    int b_snap = b.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    BOOST_CHECK_LE(a.load() - a_snap, 1);
    BOOST_CHECK_LE(b.load() - b_snap, 1);
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(destructor_stops_service_cleanly) try {
    std::atomic_int calls{0};
    {
      auto service = cron_service_factory("cron_service_test_dtor", 1);
      svc::job_schedule s;
      s.milliseconds.insert(svc::job_schedule::step_value{1000}); // every second
      service->add(
        s,
        [&]() {
          calls.fetch_add(1);
        }
      );
      bool ok = wait_until(
        [&]() {
          return calls.load() > 0;
        },
        std::chrono::milliseconds(3000)
      );
      BOOST_CHECK(ok);
      // Service goes out of scope here
    }
    // No assertions after, just ensuring no crash/deadlock
    BOOST_CHECK(true);
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(multiple_independent_jobs_progress) try {
    std::atomic_int a{0}, b{0};
    auto service = cron_service_factory("cron_service_test_multi", 2);

    svc::job_schedule fast;
    fast.milliseconds.insert(svc::job_schedule::step_value{1000}); // every second

    auto id_a = service->add(
      fast,
      [&]() {
        a.fetch_add(1);
      }
    );
    auto id_b = service->add(
      fast,
      [&]() {
        b.fetch_add(1);
      }
    );
    BOOST_REQUIRE(id_a != id_b);

    bool ok_a = wait_until(
      [&]() {
        return a.load() >= 3;
      },
      std::chrono::milliseconds(5000)
    );
    bool ok_b = wait_until(
      [&]() {
        return b.load() >= 3;
      },
      std::chrono::milliseconds(5000)
    );
    BOOST_CHECK(ok_a && ok_b);

    service->cancel(id_a);
    int a_snap = a.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    BOOST_CHECK_LE(std::abs(a_snap - a.load()), 1);

    // B still progresses
    int b_before = b.load();
    bool b_progressed = wait_until(
      [&]() {
        return b.load() >= b_before + 3;
      },
      std::chrono::milliseconds(5000)
    );
    BOOST_CHECK(b_progressed);
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(list_filtering) try {
    auto service = cron_service_factory("cron_service_test_list", 1);

    svc::job_schedule s;
    auto id1 = service->add(s, [](){});
    auto id2 = service->add(s, [](){});
    auto id3 = service->add(s, [](){});

    {
       auto rv = service->list();
       BOOST_CHECK_EQUAL(rv.size(), 3);
    }

    auto ids = service->list(id1, id3);
    BOOST_CHECK_EQUAL(ids.size(), 2);
    BOOST_CHECK(std::ranges::contains(ids, id1));
    BOOST_CHECK(std::ranges::contains(ids, id3));
    BOOST_CHECK(!std::ranges::contains(ids, id2));

    auto all_ids = service->list();
    BOOST_CHECK_EQUAL(all_ids.size(), 3);

  } FC_LOG_AND_RETHROW();

  // -----------------------------------------------------------------------
  // New tests for expanded schedule model
  // -----------------------------------------------------------------------

  BOOST_AUTO_TEST_CASE(test_expand_field_exact) try {
    std::set<svc::job_schedule::schedule_value> field;
    field.insert(svc::job_schedule::exact_value{5});
    field.insert(svc::job_schedule::exact_value{10});
    field.insert(svc::job_schedule::exact_value{15});

    auto result = svc::job_schedule::expand_field(field, 0, 59);
    BOOST_CHECK_EQUAL(result.size(), 3);
    BOOST_CHECK(result.contains(5));
    BOOST_CHECK(result.contains(10));
    BOOST_CHECK(result.contains(15));
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(test_expand_field_step) try {
    std::set<svc::job_schedule::schedule_value> field;
    field.insert(svc::job_schedule::step_value{15});

    auto result = svc::job_schedule::expand_field(field, 0, 59);
    BOOST_CHECK_EQUAL(result.size(), 4);
    BOOST_CHECK(result.contains(0));
    BOOST_CHECK(result.contains(15));
    BOOST_CHECK(result.contains(30));
    BOOST_CHECK(result.contains(45));
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(test_expand_field_range) try {
    std::set<svc::job_schedule::schedule_value> field;
    field.insert(svc::job_schedule::range_value{3, 7});

    auto result = svc::job_schedule::expand_field(field, 1, 31);
    BOOST_CHECK_EQUAL(result.size(), 5);
    for (std::uint64_t i = 3; i <= 7; ++i)
      BOOST_CHECK(result.contains(i));
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(test_expand_field_wildcard) try {
    std::set<svc::job_schedule::schedule_value> field; // empty = wildcard
    auto result = svc::job_schedule::expand_field(field, 0, 59);
    BOOST_CHECK(result.empty()); // expand_field returns empty for wildcards
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(test_step_value_schedule) try {
    // step_value{250} for milliseconds should fire at ms 0, 250, 500, 750
    // within each second of each minute.
    std::atomic_int calls{0};
    auto service = cron_service_factory("cron_svc_step", 2);

    svc::job_schedule s;
    s.milliseconds.insert(svc::job_schedule::step_value{250});

    auto id = service->add(
      s,
      [&]() {
        calls.fetch_add(1);
      }
    );

    // 4 fires per second => should get many calls within 3 seconds
    bool ok = wait_until(
      [&]() {
        return calls.load() >= 8;
      },
      std::chrono::milliseconds(5000)
    );
    BOOST_CHECK(ok);
    service->cancel(id);
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(test_range_value_schedule) try {
    // range_value for minutes: fire only in minutes 0-2
    // We verify that next_fire_time produces times within that range.
    using namespace std::chrono;

    svc::job_schedule s;
    s.minutes.insert(svc::job_schedule::range_value{0, 2});
    s.milliseconds.insert(svc::job_schedule::exact_value{0});

    auto now = system_clock::now();
    auto triggers = svc::compute_next_n_triggers(s, now, 5);
    BOOST_CHECK_EQUAL(triggers.size(), 5);

    for (const auto& tp : triggers) {
      auto tp_days = floor<days>(tp);
      auto day_offset = tp - tp_days;
      auto h = duration_cast<hours>(day_offset);
      day_offset -= h;
      auto m = duration_cast<minutes>(day_offset);
      auto minute_val = static_cast<unsigned>(m.count());
      BOOST_CHECK_LE(minute_val, 2u);
    }
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(test_next_fire_time_algorithm) try {
    using namespace std::chrono;

    // Schedule: minute 30, hour 14, ms 0, all other fields wildcard.
    // From any time before 14:30, the next fire should be today at 14:30:00.000.
    // From after 14:30, it should be tomorrow at 14:30:00.000.
    svc::job_schedule s;
    s.hours.insert(svc::job_schedule::exact_value{14});
    s.minutes.insert(svc::job_schedule::exact_value{30});
    s.milliseconds.insert(svc::job_schedule::exact_value{0});

    // Construct a known time: 2025-06-15 10:00:00.000 UTC
    auto base = sys_days{year{2025} / month{6} / day{15}} + hours{10};

    auto next = svc::next_fire_time(s, base);
    BOOST_REQUIRE(next);
    auto tp_days = floor<days>(*next);
    year_month_day ymd{tp_days};
    auto day_offset = *next - tp_days;
    auto h = duration_cast<hours>(day_offset);
    day_offset -= h;
    auto m = duration_cast<minutes>(day_offset);

    BOOST_CHECK_EQUAL(static_cast<int>(ymd.year()), 2025);
    BOOST_CHECK_EQUAL(static_cast<unsigned>(ymd.month()), 6u);
    BOOST_CHECK_EQUAL(static_cast<unsigned>(ymd.day()), 15u);
    BOOST_CHECK_EQUAL(h.count(), 14);
    BOOST_CHECK_EQUAL(m.count(), 30);

    // Now test from after 14:30 — should be next day
    auto after = sys_days{year{2025} / month{6} / day{15}} + hours{15};
    auto next2 = svc::next_fire_time(s, after);
    BOOST_REQUIRE(next2);
    auto tp_days2 = floor<days>(*next2);
    year_month_day ymd2{tp_days2};
    BOOST_CHECK_EQUAL(static_cast<unsigned>(ymd2.day()), 16u);
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(test_trigger_precomputation) try {
    using namespace std::chrono;

    // Schedule: every hour at minute 0, second 0, ms 0.
    svc::job_schedule s;
    s.minutes.insert(svc::job_schedule::exact_value{0});
    s.milliseconds.insert(svc::job_schedule::exact_value{0});

    auto now = system_clock::now();
    auto triggers = svc::compute_next_n_triggers(s, now, 8);
    BOOST_CHECK_EQUAL(triggers.size(), 8);

    // Triggers should be in chronological order
    for (std::size_t i = 1; i < triggers.size(); ++i) {
      BOOST_CHECK(triggers[i] > triggers[i - 1]);
    }
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(test_scheduler_wakes_on_new_job) try {
    std::atomic_int calls{0};
    auto service = cron_service_factory("cron_svc_wake", 1);

    // Wait a bit, then add a job and verify it fires.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    svc::job_schedule s;
    s.milliseconds.insert(svc::job_schedule::step_value{1000}); // every second
    auto id = service->add(
      s,
      [&]() {
        calls.fetch_add(1);
      }
    );

    bool ok = wait_until(
      [&]() {
        return calls.load() >= 1;
      },
      std::chrono::milliseconds(5000)
    );
    BOOST_CHECK(ok);
    service->cancel(id);
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(test_day_of_week_schedule) try {
    using namespace std::chrono;

    // Schedule constrained to Wednesdays (day_of_week = 3), at 12:00:00.000
    svc::job_schedule s;
    s.day_of_week.insert(svc::job_schedule::exact_value{3}); // Wednesday
    s.hours.insert(svc::job_schedule::exact_value{12});
    s.minutes.insert(svc::job_schedule::exact_value{0});
    s.milliseconds.insert(svc::job_schedule::exact_value{0});

    // Start from a known Monday: 2025-06-16 is a Monday
    auto base = sys_days{year{2025} / month{6} / day{16}} + hours{10};
    auto next = svc::next_fire_time(s, base);
    BOOST_REQUIRE(next);

    auto tp_days = floor<days>(*next);
    year_month_day ymd{tp_days};
    weekday wd{tp_days};

    // Should land on Wednesday 2025-06-18
    BOOST_CHECK_EQUAL(static_cast<unsigned>(ymd.day()), 18u);
    BOOST_CHECK_EQUAL(wd.c_encoding(), 3u); // Wednesday
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(test_empty_milliseconds_fires_at_minute_start) try {
    using namespace std::chrono;

    // An empty milliseconds field matches only the start of the minute.
    const svc::job_schedule every_minute{};
    const auto base = sys_days{year{2025} / month{6} / day{15}} + hours{10} + minutes{5};

    BOOST_CHECK(svc::next_fire_time(every_minute, base) == base + minutes{1});
    BOOST_CHECK(svc::next_fire_time(every_minute, base + seconds{30}) == base + minutes{1});

    // A schedule pinned to a minute fires once in that minute, not once per second of it.
    svc::job_schedule half_past{};
    half_past.minutes.insert(svc::job_schedule::exact_value{30});
    const auto triggers = svc::compute_next_n_triggers(half_past, base, 2);
    BOOST_REQUIRE_EQUAL(triggers.size(), 2u);
    BOOST_CHECK(triggers[0] == base + minutes{25});
    BOOST_CHECK(triggers[1] == base + minutes{25} + hours{1});
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(next_fire_time_skips_short_months_and_finds_sparse_dates) try {
    using namespace std::chrono;
    const svc::time_point jan_31 = sys_days{year{2026} / 1 / 31};

    const svc::job_schedule midnight_31st{.minutes = exact({0}), .hours = exact({0}), .day_of_month = exact({31})};
    BOOST_CHECK(svc::next_fire_time(midnight_31st, jan_31) == sys_days{year{2026} / 3 / 31});

    const svc::job_schedule feb_29{
      .minutes = exact({0}), .hours = exact({0}), .day_of_month = exact({29}), .month = exact({2})};
    BOOST_CHECK(svc::next_fire_time(feb_29, jan_31) == sys_days{year{2028} / 2 / 29});
    // 2100 is not a leap year.
    BOOST_CHECK(svc::next_fire_time(feb_29, sys_days{year{2096} / 3 / 1}) == sys_days{year{2104} / 2 / 29});

    const svc::job_schedule jan_1_thursday{.minutes      = exact({0}),
                                           .hours        = exact({0}),
                                           .day_of_month = exact({1}),
                                           .month        = exact({1}),
                                           .day_of_week  = exact({4})};
    BOOST_CHECK(svc::next_fire_time(jan_1_thursday, jan_31) == sys_days{year{2032} / 1 / 1});
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(next_fire_time_at_clock_limit) try {
    using namespace std::chrono;
    const sys_time<milliseconds> last = floor<milliseconds>(svc::time_point::max());
    // Fires once a minute, at the millisecond of the minute that the clock's last millisecond falls on.
    const svc::job_schedule at_last_ms{
      .milliseconds = exact({static_cast<std::uint64_t>((last - floor<minutes>(last)).count())})};

    // Nothing after the clock's last millisecond, and no overflow on the way.
    BOOST_CHECK(!svc::next_fire_time(at_last_ms, last));
    BOOST_CHECK(!svc::next_fire_time(at_last_ms, svc::time_point::max()));

    // The last millisecond is itself a fire time. A microsecond clock (libc++) ends past std::chrono::year's range,
    // so only a nanosecond clock (libstdc++, ending in 2262) has a calendar date there.
    if constexpr (std::is_same_v<svc::clock_t::duration, nanoseconds>) {
      BOOST_CHECK(svc::next_fire_time(at_last_ms, last - milliseconds{1}) == last);
      BOOST_CHECK(svc::next_fire_time(at_last_ms, last - minutes{1}) == last);
      BOOST_CHECK_EQUAL(svc::compute_next_n_triggers(at_last_ms, last - minutes{3}, 8).size(), 3u);
    }
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(next_fire_time_matches_calendar_oracle) try {
    using namespace std::chrono;
    const std::vector<date_rule> rules = {
      {.days_of_month = {31}},
      {.days_of_month = {30}},
      {.days_of_month = {29, 30, 31}, .time_of_day = hours{23} + minutes{59} + milliseconds{59999}},
      {.months = {2}, .days_of_month = {29}},
      {.months = {2}, .days_of_month = {28, 29}, .time_of_day = hours{6} + milliseconds{1}},
      {.months = {2, 4}, .days_of_month = {29, 30, 31}},
      {.months = {1}, .days_of_month = {1}, .weekdays = {4}},
      {.days_of_month = {13}, .weekdays = {5}},
      {.months = {2}, .days_of_month = {29}, .weekdays = {1}},
      {.weekdays = {7}, .time_of_day = hours{12}},
      {.days_of_month = {1, 2, 3, 4, 5, 6, 7}, .weekdays = {6}},
    };
    const std::vector<sys_time<milliseconds>> anchors = {
      sys_days{year{2026} / 1 / 31},
      sys_days{year{2027} / 12 / 31} + hours{23} + minutes{59} + milliseconds{59999},
      sys_days{year{2028} / 2 / 28} + hours{12},
      sys_days{year{2029} / 2 / 28},
      sys_days{year{1999} / 12 / 31},
      sys_days{year{2099} / 12 / 31},
    };
    const sys_time<milliseconds> clock_limit = floor<milliseconds>(svc::time_point::max());

    for (const date_rule& rule : rules) {
      const svc::job_schedule schedule = rule.schedule();
      for (const sys_time<milliseconds>& anchor : anchors) {
        svc::time_point after = anchor;
        for (int step = 0; step < 6; ++step) {
          const std::optional<sys_time<milliseconds>> expected = rule.next_after(after);
          BOOST_REQUIRE(expected);
          const std::optional<svc::time_point> next = svc::next_fire_time(schedule, after);
          if (*expected >= clock_limit) {
            BOOST_CHECK(!next);
            break;
          }
          BOOST_REQUIRE_MESSAGE(next, "no fire time after " << format_time(after));
          BOOST_CHECK_MESSAGE(*next == *expected, "after " << format_time(after) << ": got " << format_time(*next)
                                                            << ", expected " << format_time(*expected));
          after = *next;
        }
      }
    }
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(impossible_schedules_never_fire) try {
    using namespace std::chrono;
    struct named_schedule {
      std::string_view name;
      svc::job_schedule schedule;
    };
    const std::vector<named_schedule> impossible = {
      {"February 30", {.day_of_month = exact({30}), .month = exact({2})}},
      {"day 31 of 30-day months", {.day_of_month = exact({31}), .month = exact({4, 6, 9, 11})}},
      {"day 0", {.day_of_month = exact({0})}},
      {"month 13", {.month = exact({13})}},
      {"hour 24", {.hours = exact({24})}},
      {"minute 60", {.minutes = exact({60})}},
      {"millisecond 60000", {.milliseconds = exact({60000})}},
      {"weekday 8", {.day_of_week = exact({8})}},
      {"step 0", {.minutes = {svc::job_schedule::step_value{0}}}},
      {"range past the end", {.hours = {svc::job_schedule::range_value{24, 30}}}},
    };
    const svc::time_point base = sys_days{year{2026} / 1 / 31};
    for (const named_schedule& entry : impossible) {
      BOOST_TEST_CONTEXT(entry.name) {
        BOOST_CHECK(!svc::next_fire_time(entry.schedule, base));
        BOOST_CHECK(svc::compute_next_n_triggers(entry.schedule, base, svc::schedule_trigger_count).empty());
      }
    }

    auto service = cron_service_factory("cron_svc_impossible", 1);
    BOOST_CHECK_THROW(service->add(impossible.front().schedule, [] {}), fc::assert_exception);
    BOOST_CHECK(service->list().empty());
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(one_at_a_time_skips_triggers_while_running) try {
    for (const std::size_t workers : {std::size_t{1}, std::size_t{4}}) {
      BOOST_TEST_CONTEXT("workers: " << workers) {
        std::atomic_int calls{0};
        gate release;
        auto service = cron_service_factory("cron_svc_exclusive_running", workers);
        service->add(every_100ms, [&] {
          if (calls.fetch_add(1) == 0)
            release.wait();
        }, exclusive);
        BOOST_REQUIRE(wait_until([&] { return calls.load() == 1; }, std::chrono::seconds(3)));

        // About seven triggers come due while the first invocation runs; none overlaps it.
        std::this_thread::sleep_for(std::chrono::milliseconds(750));
        BOOST_CHECK_EQUAL(calls.load(), 1);

        // They were skipped, not queued to run back to back once it returns.
        const std::chrono::steady_clock::time_point released = std::chrono::steady_clock::now();
        release.open();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const int after_release = calls.load();
        BOOST_CHECK_LE(after_release, most_calls_after_release(std::chrono::steady_clock::now() - released));

        BOOST_CHECK(wait_until([&] { return calls.load() >= 4; }, std::chrono::seconds(3)));
      }
    }
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(one_at_a_time_skips_triggers_while_queued) try {
    std::atomic_int blocker_calls{0};
    std::atomic_int calls{0};
    gate release;
    auto service = cron_service_factory("cron_svc_exclusive_queued", 1);
    service->add(every_100ms, [&] {
      if (blocker_calls.fetch_add(1) == 0)
        release.wait();
    }, exclusive);
    BOOST_REQUIRE(wait_until([&] { return blocker_calls.load() == 1; }, std::chrono::seconds(3)));

    // The only worker is held, so this job's first trigger waits in the pool and the ones after it are skipped.
    service->add(every_100ms, [&] { calls.fetch_add(1); }, exclusive);
    std::this_thread::sleep_for(std::chrono::milliseconds(750));
    BOOST_CHECK_EQUAL(calls.load(), 0);

    const std::chrono::steady_clock::time_point released = std::chrono::steady_clock::now();
    release.open();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const int after_release = calls.load();
    BOOST_CHECK_LE(after_release, most_calls_after_release(std::chrono::steady_clock::now() - released));

    BOOST_CHECK(wait_until([&] { return calls.load() >= 4; }, std::chrono::seconds(3)));
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(one_at_a_time_runs_again_after_throwing) try {
    std::atomic_int calls{0};
    auto service = cron_service_factory("cron_svc_exclusive_throws", 1);
    service->add(every_100ms, [&] {
      if (calls.fetch_add(1) % 2 == 0)
        throw std::runtime_error("cron test job failure");
      throw 0;
    }, exclusive);
    BOOST_CHECK(wait_until([&] { return calls.load() >= 4; }, std::chrono::seconds(3)));
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(cancel_drops_queued_invocation) try {
    std::atomic_int blocker_calls{0};
    std::atomic_int calls{0};
    gate release;
    const std::shared_ptr<int> job_state = std::make_shared<int>(0);
    auto service = cron_service_factory("cron_svc_exclusive_cancelled", 1);
    service->add(every_100ms, [&] {
      if (blocker_calls.fetch_add(1) == 0)
        release.wait();
    }, exclusive);
    BOOST_REQUIRE(wait_until([&] { return blocker_calls.load() == 1; }, std::chrono::seconds(3)));

    const svc::job_id_t id = service->add(every_100ms, [&calls, job_state] { calls.fetch_add(1); }, exclusive);
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    service->cancel(id);
    release.open();

    // The queued invocation never runs, and dropping it releases the last reference to the job.
    BOOST_CHECK(wait_until([&] { return job_state.use_count() == 1; }, std::chrono::seconds(3)));
    BOOST_CHECK_EQUAL(calls.load(), 0);

    const int blocker_before = blocker_calls.load();
    BOOST_CHECK(wait_until([&] { return blocker_calls.load() >= blocker_before + 2; }, std::chrono::seconds(3)));
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(stop_drops_queued_invocation) try {
    std::atomic_int blocker_calls{0};
    std::atomic_int calls{0};
    gate release;
    const std::shared_ptr<int> job_state = std::make_shared<int>(0);
    auto service = cron_service_factory("cron_svc_exclusive_stopped", 1);
    service->add(every_100ms, [&] {
      if (blocker_calls.fetch_add(1) == 0)
        release.wait();
    }, exclusive);
    BOOST_REQUIRE(wait_until([&] { return blocker_calls.load() == 1; }, std::chrono::seconds(3)));

    service->add(every_100ms, [&calls, job_state] { calls.fetch_add(1); }, exclusive);
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    std::thread stopper([&] { service->stop(); });
    // stop() cancels every job before it stops the pool.
    BOOST_CHECK(wait_until([&] { return service->list().empty(); }, std::chrono::seconds(3)));
    release.open();
    stopper.join();

    BOOST_CHECK(!service->is_running());
    BOOST_CHECK_EQUAL(calls.load(), 0);
    BOOST_CHECK_EQUAL(job_state.use_count(), 1);
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(overlapping_invocations_allowed_without_one_at_a_time) try {
    std::atomic_int calls{0};
    std::atomic_bool overlapped{false};
    auto service = cron_service_factory("cron_svc_overlapping", 2);
    service->add(every_100ms, [&] {
      if (calls.fetch_add(1) == 0)
        overlapped = wait_until([&] { return calls.load() >= 2; }, std::chrono::seconds(3));
    });
    BOOST_CHECK(wait_until([&] { return overlapped.load(); }, std::chrono::seconds(5)));
  } FC_LOG_AND_RETHROW();

  BOOST_AUTO_TEST_CASE(requires_at_least_one_worker) try {
    // Refused at construction, so a service without workers never reports running, whether it would start itself
    // or wait for start().
    BOOST_CHECK_THROW(svc::create(svc::options{.name = "cron_svc_no_workers", .num_threads = 0}),
                      fc::assert_exception);
    BOOST_CHECK_THROW(
      std::make_unique<svc>(svc::options{.name = "cron_svc_no_workers", .num_threads = 0, .autostart = false}),
      fc::assert_exception);

    std::atomic_int calls{0};
    auto autostarted = svc::create(svc::options{.name = "cron_svc_one_worker_auto", .num_threads = 1});
    BOOST_CHECK(autostarted->is_running());

    svc explicit_start{svc::options{.name = "cron_svc_one_worker", .num_threads = 1, .autostart = false}};
    BOOST_CHECK(!explicit_start.is_running());
    explicit_start.add(every_100ms, [&] { calls.fetch_add(1); });
    BOOST_CHECK(explicit_start.start());
    BOOST_CHECK(explicit_start.is_running());
    BOOST_CHECK(wait_until([&] { return calls.load() >= 1; }, std::chrono::seconds(3)));
  } FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_SUITE_END()
