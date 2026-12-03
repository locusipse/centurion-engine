// Runs the hello-activity example end to end, so it keeps working as the engine changes: its bundle
// installs, its run calls the consumer's activity and completes with the greeting, and a failing
// activity fails the run.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.example.hello_activity.greeter;
import centurion.engine.store;
import std;

namespace {

namespace hello = centurion::engine::example::hello_activity;
namespace st    = centurion::engine::store;

// The example's own bundles, from the source tree (set by CMakeLists.txt).
auto bundles() -> std::filesystem::path {
  return HELLO_ACTIVITY_BUNDLES;
}

// A temporary directory removed when the test ends.
struct scratch {
  std::filesystem::path path_;
  scratch()
      : path_(std::filesystem::temp_directory_path() /
              std::format("hello-activity-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(path_);
  }
  scratch(scratch const&)                    = delete;
  auto operator=(scratch const&) -> scratch& = delete;
  ~scratch() {
    auto ignored = std::error_code{};
    std::filesystem::remove_all(path_, ignored);
  }
};

} // namespace

TEST_CASE("hello-activity completes its run with the activity's greeting", "[example][hello_activity]") {
  auto const run = hello::greet({.database_ = ":memory:", .bundles_ = bundles(), .name_ = "Ada"});
  REQUIRE(run.has_value());
  CHECK(run->status_ == st::run_status::completed);
  CHECK(run->result_json_ == R"({"greeting":"Hello, Ada!"})");
}

TEST_CASE("hello-activity fails the run when the activity refuses its input", "[example][hello_activity]") {
  auto const run = hello::greet({.database_ = ":memory:", .bundles_ = bundles(), .name_ = ""});
  REQUIRE(run.has_value());
  CHECK(run->status_ == st::run_status::failed);
  REQUIRE(run->error_json_.has_value());
  CHECK(run->error_json_->find("invalid_input") != std::string::npos);
}

TEST_CASE("hello-activity runs again over the same database, reusing the installed bundle", "[example][hello_activity]") {
  auto const space    = scratch{};
  auto const database = space.path_ / "hello.db";
  auto const first    = hello::greet({.database_ = database, .bundles_ = bundles(), .name_ = "Ada"});
  auto const second   = hello::greet({.database_ = database, .bundles_ = bundles(), .name_ = "Grace"});
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());
  CHECK(first->id_ != second->id_);
  CHECK(second->result_json_ == R"({"greeting":"Hello, Grace!"})");
}

TEST_CASE("hello-activity registers its activity under the name the workflow calls", "[example][hello_activity]") {
  auto       executor   = centurion::engine::async::thread_executor{};
  auto const extensions = hello::make_extensions(executor);
  REQUIRE(extensions.has_value());
  CHECK(hello::greet_activity == "example.greet@1");
}
