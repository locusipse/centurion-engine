/// @file
/// @brief Entry point of the `capacity-lanes` example: `capacity-lanes`.
import std;
import centurion.engine.example.capacity_lanes.lanes;

/// Runs twelve slow `encode` jobs limited to two at once, and twelve quick `thumbnail` jobs limited to six,
/// all as separate runs in a process that runs at most eight activities at once, and prints each lane's peak
/// concurrency and when its last job finished.
/// @return 0 when every run completed within its lane's limit, 1 otherwise.
auto main() -> int {
  namespace example = centurion::engine::example::capacity_lanes;
  auto const found  = example::run_lanes(
      {
          {.name_ = "encode", .limit_ = 2, .work_time_ = std::chrono::milliseconds{400}, .jobs_ = 12},
          {.name_ = "thumbnail", .limit_ = 6, .work_time_ = std::chrono::milliseconds{50}, .jobs_ = 12},
      },
      8);
  if (!found) {
    std::cerr << "error: " << found.error().message() << '\n';
    return 1;
  }
  auto within = true;
  for (auto const& each : found->lanes_) {
    std::cout << std::format("{:<10} limit {}  peak {}  done {}  last finished at {} ms\n", each.name_, each.limit_, each.peak_,
                             each.done_, each.finished_after_.count());
    within = within && each.peak_ <= each.limit_;
  }
  std::cout << std::format("{} runs completed in {} ms\n", found->completed_, found->elapsed_.count());
  return within ? 0 : 1;
}
