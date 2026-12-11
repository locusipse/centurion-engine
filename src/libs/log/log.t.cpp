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

namespace {

// One record as a test keeps it: owned copies of everything the sink saw.
struct kept_record {
  logging::level                                            level_;
  std::string                                               component_;
  std::string                                               message_;
  std::vector<std::pair<std::string, logging::field_value>> fields_;
  std::vector<std::string>                                  texts_; // owns the string values the fields view
  std::optional<logging::trace_context>                     trace_;
};

// Captures whole records for one test and restores the defaults afterwards.
class record_capture {
  std::mutex               _mutex;
  std::vector<kept_record> _records;

public:
  record_capture() {
    logging::set_level(logging::level::trace);
    logging::set_sink([this](logging::record const& entry) {
      auto kept = kept_record{.level_     = entry.level_,
                              .component_ = std::string{entry.component_},
                              .message_   = std::string{entry.message_},
                              .fields_    = {},
                              .texts_     = {},
                              .trace_     = entry.trace_};
      kept.texts_.reserve(entry.fields_.size());
      for (auto const& item : entry.fields_) {
        if (auto const* text = std::get_if<std::string_view>(&item.value_)) {
          kept.texts_.emplace_back(*text);
          kept.fields_.emplace_back(std::string{item.key_}, std::string_view{kept.texts_.back()});
        } else {
          kept.fields_.emplace_back(std::string{item.key_}, item.value_);
        }
      }
      std::scoped_lock const lock{_mutex};
      _records.push_back(std::move(kept));
    });
  }
  record_capture(record_capture const&)                    = delete;
  auto operator=(record_capture const&) -> record_capture& = delete;
  ~record_capture() {
    logging::set_sink({});
    logging::set_level(logging::level::info);
  }
  auto records() -> std::vector<kept_record> {
    std::scoped_lock const lock{_mutex};
    return _records;
  }
};

constexpr auto a_trace = logging::trace_context{
    .trace_id_ = {0x4b, 0xf9, 0x2f, 0x35, 0x77, 0xb3, 0x4d, 0xa6, 0xa3, 0xce, 0x92, 0x9d, 0x0e, 0x0e, 0x47, 0x36},
    .span_id_  = {0x00, 0xf0, 0x67, 0xaa, 0x0b, 0xa9, 0x02, 0xb7},
};

constexpr auto another_trace = logging::trace_context{.trace_id_ = {1}, .span_id_ = {2}};

} // namespace

TEST_CASE("a logger writes its component, a fixed message and typed fields", "[log]") {
  record_capture sink;
  auto const     owned = std::string{"r-1"};
  logging::logger{"engine.workflow"}.info("run admitted", {{"run_id", owned},
                                                           {"sequence", std::uint64_t{42}},
                                                           {"children", 3},
                                                           {"recovered", true},
                                                           {"reason", "continuous_admission"}});
  auto const records = sink.records();
  REQUIRE(records.size() == 1);
  auto const& entry = records[0];
  CHECK(entry.level_ == logging::level::info);
  CHECK(entry.component_ == "engine.workflow");
  CHECK(entry.message_ == "run admitted");
  REQUIRE(entry.fields_.size() == 5);
  CHECK(entry.fields_[0].first == "run_id");
  CHECK(std::get<std::string_view>(entry.fields_[0].second) == "r-1");
  CHECK(std::get<std::int64_t>(entry.fields_[1].second) == 42);
  CHECK(std::get<std::int64_t>(entry.fields_[2].second) == 3);
  CHECK(std::get<bool>(entry.fields_[3].second));
  CHECK(std::get<std::string_view>(entry.fields_[4].second) == "continuous_admission");
  CHECK_FALSE(entry.trace_.has_value());
}

TEST_CASE("an unsigned field above the signed range is clamped", "[log]") {
  CHECK(std::get<std::int64_t>(logging::field{"n", std::numeric_limits<std::uint64_t>::max()}.value_) ==
        std::numeric_limits<std::int64_t>::max());
}

TEST_CASE("a logger's records below the minimum level never reach the sink", "[log]") {
  record_capture sink;
  logging::set_level(logging::level::warn);
  logging::logger const log{"engine.test"};
  log.info("dropped");
  log.warn("kept", {{"run_id", "r-1"}});
  auto const records = sink.records();
  REQUIRE(records.size() == 1);
  CHECK(records[0].level_ == logging::level::warn);
}

TEST_CASE("a record written inside a scoped trace carries its trace and span ids", "[log]") {
  record_capture        sink;
  logging::logger const log{"engine.test"};
  {
    logging::scoped_trace const outer{a_trace};
    CHECK(logging::current_trace() == a_trace);
    log.info("inside");
    {
      logging::scoped_trace const inner{another_trace};
      log.info("nested");
    }
    logging::info("formatted {}", 1);
  }
  log.info("outside");
  CHECK_FALSE(logging::current_trace().has_value());
  auto const records = sink.records();
  REQUIRE(records.size() == 4);
  CHECK(records[0].trace_ == a_trace);
  CHECK(records[1].trace_ == another_trace);
  CHECK(records[2].trace_ == a_trace);
  CHECK(records[2].component_.empty());
  CHECK_FALSE(records[3].trace_.has_value());
}

TEST_CASE("a scoped trace belongs to its thread", "[log]") {
  record_capture              sink;
  logging::scoped_trace const here{a_trace};
  std::jthread{[] { logging::logger{"engine.test"}.info("elsewhere"); }}.join();
  auto const records = sink.records();
  REQUIRE(records.size() == 1);
  CHECK_FALSE(records[0].trace_.has_value());
}

TEST_CASE("a logger given a context uses it over the thread's", "[log]") {
  record_capture              sink;
  logging::scoped_trace const here{a_trace};
  logging::logger{"engine.test"}.in(another_trace).info("named");
  logging::logger{"engine.test"}.in(std::nullopt).info("thread's");
  auto const records = sink.records();
  REQUIRE(records.size() == 2);
  CHECK(records[0].trace_ == another_trace);
  CHECK(records[1].trace_ == a_trace);
}

TEST_CASE("the stderr sink can be called by a sink that adds a destination", "[log]") {
  auto const write_stderr = logging::stderr_sink();
  REQUIRE(write_stderr);
  std::array const fields{logging::field{"run_id", "r-1"}, logging::field{"reason", "it moved"}};
  write_stderr(logging::record{.level_     = logging::level::info,
                               .message_   = "run left as it is",
                               .time_      = std::chrono::system_clock::now(),
                               .component_ = "engine.test",
                               .fields_    = fields,
                               .trace_     = std::nullopt});
}

TEST_CASE("the stderr text names the component and writes each field as key=value", "[log]") {
  std::array const fields{logging::field{"run_id", "r-1"}, logging::field{"reason", "it moved"}, logging::field{"sequence", 7},
                          logging::field{"held", false},   logging::field{"quoted", "a\"b\\c"},  logging::field{"empty", ""}};
  auto             entry = logging::record{.level_     = logging::level::info,
                                           .message_   = "run left as it is",
                                           .time_      = std::chrono::system_clock::now(),
                                           .component_ = "engine.workflow",
                                           .fields_    = fields,
                                           .trace_     = std::nullopt};
  CHECK(logging::stderr_text(entry) ==
        R"(engine.workflow: run left as it is run_id=r-1 reason="it moved" sequence=7 held=false quoted="a\"b\\c" empty="")");
  entry.component_ = {};
  entry.fields_    = {};
  CHECK(logging::stderr_text(entry) == "run left as it is");
}
