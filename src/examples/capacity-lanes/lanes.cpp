/// @file
/// @brief The lanes' activities, counting how many of their attempts run at once.
module;

module centurion.engine.example.capacity_lanes.lanes;

import std;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.crypto;
import centurion.engine.example.support;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::example::capacity_lanes {
namespace {

// How many attempts of one lane are running now, and the most there have been.
struct gauge {
  std::atomic<std::size_t>                    running_{0};
  std::atomic<std::size_t>                    peak_{0};
  std::atomic<std::size_t>                    done_{0};
  std::atomic<std::chrono::steady_clock::rep> last_finish_{0};

  auto enter() -> void {
    auto const now = running_.fetch_add(1) + 1;
    for (auto seen = peak_.load(); now > seen && !peak_.compare_exchange_weak(seen, now);) {
    }
  }
  auto leave() -> void {
    running_.fetch_sub(1);
    done_.fetch_add(1);
    last_finish_.store(std::chrono::steady_clock::now().time_since_epoch().count());
  }
};

class lane_handler final : public extension::activity_handler {
  std::chrono::milliseconds _work_time;
  std::shared_ptr<gauge>    _gauge;

public:
  lane_handler(std::chrono::milliseconds work_time, std::shared_ptr<gauge> counted)
      : _work_time(work_time), _gauge(std::move(counted)) {
  }

  auto execute(async::task_scope& /*owned_work*/, activity::activity_context context)
      -> async::task<activity::execution_result> override {
    _gauge->enter();
    auto const waited = co_await async::sleep_for(_work_time, context.cancellation_);
    _gauge->leave();
    if (waited == async::wait_status::cancelled) {
      co_return support::failed("cancelled", "the run was cancelled");
    }
    co_return support::succeeded(R"({"ok":true})");
  }
};

} // namespace

auto run_lanes(std::vector<lane> const& lanes, std::size_t process_limit) -> std::expected<report, runtime::error> {
  auto executor = async::thread_executor{};
  auto registry = std::make_shared<extension::registry>();
  auto gauges   = std::vector<std::shared_ptr<gauge>>{};
  for (auto const& each : lanes) {
    auto const digest     = crypto::sha256_hex("example." + each.name_);
    auto const descriptor = extension::activity_descriptor{.namespace_               = "example",
                                                           .name_                    = each.name_,
                                                           .contract_version_        = 1,
                                                           .input_schema_digest_     = digest,
                                                           .result_schema_digest_    = digest,
                                                           .result_nullable_         = false,
                                                           .effect_                  = store::activity_effect::pure,
                                                           .required_capabilities_   = {},
                                                           .max_concurrent_attempts_ = each.limit_};
    auto       counted    = gauges.emplace_back(std::make_shared<gauge>());
    if (auto registered = registry->register_extension(
            descriptor, [work = each.work_time_, counted] { return std::make_unique<lane_handler>(work, counted); }, executor);
        !registered) {
      return std::unexpected(runtime::error{runtime::error_code::registration, std::string(registered.error().message())});
    }
    if (auto authorized = registry->authorize(descriptor.qualified_name(), {}); !authorized) {
      return std::unexpected(runtime::error{runtime::error_code::registration, std::string(authorized.error().message())});
    }
  }
  auto host = runtime::runtime::open(
      {.database_ = {.path_ = ":memory:"}, .extensions_ = registry, .scheduling_ = {.limits_ = {.activities_ = process_limit}}});
  if (!host) {
    return std::unexpected(host.error());
  }
  auto source = support::read_text(std::filesystem::path{EXAMPLE_DIR} / "job.lua");
  if (!source) {
    return std::unexpected(source.error());
  }

  // Every run is started before the scheduler, which owns the connection once it runs (ADR-0013).
  auto runs = std::vector<std::string>{};
  for (auto const& each : lanes) {
    for (auto item = std::size_t{0}; item < each.jobs_; ++item) {
      auto run = runtime::start_script_run(*host, {.source_         = *source,
                                                   .name_           = "job",
                                                   .engine_version_ = "lua-5.5-v5",
                                                   .input_json_ = std::format(R"({{"item":{},"lane":"{}"}})", item, each.name_),
                                                   .principal_  = "local"});
      if (!run) {
        return std::unexpected(run.error());
      }
      runs.push_back(run->id_);
    }
  }
  auto const started = std::chrono::steady_clock::now();
  if (auto running = host->start(); !running) {
    return std::unexpected(running.error());
  }
  auto found = report{};
  for (auto const& id : runs) {
    auto settled = support::settle(*host, id, std::chrono::seconds{60});
    if (!settled) {
      (void)host->stop();
      return std::unexpected(settled.error());
    }
    found.completed_ += settled->status_ == store::run_status::completed ? 1 : 0;
  }
  found.elapsed_ = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
  if (auto stopped = host->stop(); !stopped) {
    return std::unexpected(stopped.error());
  }
  for (auto index = std::size_t{0}; index < lanes.size(); ++index) {
    found.lanes_.push_back(
        {.name_           = lanes[index].name_,
         .limit_          = lanes[index].limit_,
         .peak_           = gauges[index]->peak_.load(),
         .done_           = gauges[index]->done_.load(),
         .finished_after_ = std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::time_point{std::chrono::steady_clock::duration{gauges[index]->last_finish_.load()}} -
             started)});
  }
  return found;
}

} // namespace centurion::engine::example::capacity_lanes
