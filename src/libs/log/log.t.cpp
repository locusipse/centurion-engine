// Contract tests for centurion.engine.log: level filtering, formatting, and
// routing to a consumer-installed sink.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.log;

namespace logging = centurion::engine::log;

namespace {

// Captures records for one test and restores the defaults afterwards.
class capture {
  std::mutex                                          _mutex;
  std::vector<std::pair<logging::level, std::string>> _records;

public:
  capture() {
    logging::set_level(logging::level::trace);
    logging::set_sink([this](logging::record const& entry) {
      std::scoped_lock const lock{_mutex};
      _records.emplace_back(entry.level_, std::string{entry.message_});
    });
  }
  capture(capture const&)                    = delete;
  auto operator=(capture const&) -> capture& = delete;
  ~capture() {
    logging::set_sink({});
    logging::set_level(logging::level::info);
  }
  auto records() -> std::vector<std::pair<logging::level, std::string>> {
    std::scoped_lock const lock{_mutex};
    return _records;
  }
};

} // namespace

TEST_CASE("messages are formatted and routed to the installed sink", "[log]") {
  capture sink;
  logging::info("admitted run {} (sequence {})", "r-1", 42);
  logging::debug("{} decision(s)", 3);
  CHECK(sink.records() ==
        std::vector<std::pair<logging::level, std::string>>{{logging::level::info, "admitted run r-1 (sequence 42)"},
                                                            {logging::level::debug, "3 decision(s)"}});
}

TEST_CASE("messages below the minimum level never reach the sink", "[log]") {
  capture sink;
  logging::set_level(logging::level::warn);
  logging::info("dropped {}", 1);
  logging::warn("kept");
  logging::error("kept too");
  auto const records = sink.records();
  REQUIRE(records.size() == 2);
  CHECK(records[0].first == logging::level::warn);
  CHECK(records[1].first == logging::level::error);
}

TEST_CASE("the off level disables every message", "[log]") {
  capture sink;
  logging::set_level(logging::level::off);
  CHECK_FALSE(logging::enabled(logging::level::critical));
  logging::critical("dropped");
  CHECK(sink.records().empty());
}

TEST_CASE("the default level is info", "[log]") {
  CHECK(logging::minimum_level() == logging::level::info);
  CHECK(logging::enabled(logging::level::info));
  CHECK_FALSE(logging::enabled(logging::level::debug));
}

TEST_CASE("levels have stable names", "[log]") {
  CHECK(logging::level_name(logging::level::trace) == "trace");
  CHECK(logging::level_name(logging::level::warn) == "warn");
  CHECK(logging::level_name(logging::level::critical) == "critical");
}

TEST_CASE("concurrent messages all reach the sink", "[log]") {
  capture sink;
  {
    std::vector<std::jthread> threads;
    for (int thread = 0; thread < 4; ++thread) {
      threads.emplace_back([thread] {
        for (int index = 0; index < 50; ++index) {
          logging::info("thread {} message {}", thread, index);
        }
      });
    }
  }
  CHECK(sink.records().size() == 200);
}
