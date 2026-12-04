// Runs the capacity-lanes example: each activity type runs at most its limit of attempts at once across
// every run, and a slow lane doesn't hold up a fast one.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.example.capacity_lanes.lanes;
import std;

namespace {

namespace example = centurion::engine::example::capacity_lanes;

} // namespace

TEST_CASE("capacity-lanes keeps each lane within its limit across runs", "[example][capacity_lanes]") {
  auto const found = example::run_lanes(
      {
          {.name_ = "encode", .limit_ = 2, .work_time_ = std::chrono::milliseconds{150}, .jobs_ = 8},
          {.name_ = "thumbnail", .limit_ = 4, .work_time_ = std::chrono::milliseconds{150}, .jobs_ = 8},
      },
      8);
  REQUIRE(found.has_value());
  CHECK(found->completed_ == 16);
  REQUIRE(found->lanes_.size() == 2);
  for (auto const& each : found->lanes_) {
    INFO(each.name_);
    CHECK(each.done_ == 8);
    CHECK(each.peak_ <= each.limit_);
    CHECK(each.peak_ == each.limit_); // eight runs waiting: the lane fills up
  }
}

TEST_CASE("capacity-lanes runs a fast lane while a slow lane is full", "[example][capacity_lanes]") {
  // One encode at a time, each a second; four thumbnails of 50 ms, no more than their lane takes. The
  // thumbnails don't queue behind the encodes: they finish while the first encode is still working.
  auto const found = example::run_lanes(
      {
          {.name_ = "encode", .limit_ = 1, .work_time_ = std::chrono::milliseconds{1000}, .jobs_ = 2},
          {.name_ = "thumbnail", .limit_ = 4, .work_time_ = std::chrono::milliseconds{50}, .jobs_ = 4},
      },
      8);
  REQUIRE(found.has_value());
  CHECK(found->completed_ == 6);
  CHECK(found->lanes_[0].peak_ == 1);
  CHECK(found->lanes_[1].finished_after_ < std::chrono::milliseconds{1000});
  CHECK(found->lanes_[0].finished_after_ >= std::chrono::milliseconds{2000});
}

TEST_CASE("capacity-lanes queues an attempt over its lane's limit until a slot frees (ADR-0017)", "[example][capacity_lanes]") {
  // Eight 50 ms thumbnails in a lane of four. The four over the limit wait, pending, and are claimed as the
  // first four finish: two rounds of 50 ms, not a one-second refusal and retry.
  auto const found = example::run_lanes(
      {
          {.name_ = "thumbnail", .limit_ = 4, .work_time_ = std::chrono::milliseconds{50}, .jobs_ = 8},
      },
      8);
  REQUIRE(found.has_value());
  CHECK(found->completed_ == 8);
  CHECK(found->lanes_[0].peak_ == 4);
  CHECK(found->lanes_[0].finished_after_ < std::chrono::milliseconds{800});
}

TEST_CASE("capacity-lanes doesn't spend a waiting job's attempts (ADR-0017)", "[example][capacity_lanes]") {
  // Twenty 100 ms jobs in a lane of one: the last waits about two seconds. Each wait used to be a refused attempt,
  // and a run admits only 16, so long queues failed jobs. Queued, every job completes on its first attempt.
  auto const found = example::run_lanes(
      {
          {.name_ = "single", .limit_ = 1, .work_time_ = std::chrono::milliseconds{100}, .jobs_ = 20},
      },
      4);
  REQUIRE(found.has_value());
  CHECK(found->completed_ == 20);
  CHECK(found->lanes_[0].peak_ == 1);
  CHECK(found->lanes_[0].finished_after_ < std::chrono::milliseconds{4000});
}

TEST_CASE("capacity-lanes shares the process's activity limit between lanes", "[example][capacity_lanes]") {
  // Four activities at once in the whole process: two go to encode, so thumbnails get two, not six.
  auto const found = example::run_lanes(
      {
          {.name_ = "encode", .limit_ = 2, .work_time_ = std::chrono::milliseconds{300}, .jobs_ = 4},
          {.name_ = "thumbnail", .limit_ = 6, .work_time_ = std::chrono::milliseconds{300}, .jobs_ = 12},
      },
      4);
  REQUIRE(found.has_value());
  CHECK(found->completed_ == 16);
  CHECK(found->lanes_[1].peak_ <= 4);
  CHECK(found->lanes_[1].peak_ < 6);
}
