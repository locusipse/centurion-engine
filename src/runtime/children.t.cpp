// Child workflows through a whole runtime: installed bundles resolve the children, the scheduler pass
// starts them within the group's concurrency and resolves the group, `fail_fast` cancels what is left, and run
// control pauses, resumes and cancels a parent that waits on children.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.crypto;
import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;
import centurion.engine.telemetry;
import centurion.engine.workflow;
import std;

#include "manifest_testing.hpp"

namespace {

namespace rt        = centurion::engine::runtime;
namespace st        = centurion::engine::store;
namespace telemetry = centurion::engine::telemetry;

// Keeps the spans a pipeline sends it.
class span_recorder final : public telemetry::exporter {
  std::shared_ptr<std::pair<std::mutex, std::vector<telemetry::span>>> _into;

public:
  explicit span_recorder(std::shared_ptr<std::pair<std::mutex, std::vector<telemetry::span>>> into) : _into(std::move(into)) {
  }
  auto export_spans(std::span<telemetry::span const> batch, std::chrono::steady_clock::time_point /*deadline*/) -> bool override {
    std::scoped_lock const lock{_into->first};
    _into->second.insert(_into->second.end(), batch.begin(), batch.end());
    return true;
  }
  auto export_metrics(std::span<telemetry::metric_point const> /*batch*/, std::chrono::steady_clock::time_point /*deadline*/)
      -> bool override {
    return true;
  }
  auto export_logs(std::span<telemetry::log_record const> /*batch*/, std::chrono::steady_clock::time_point /*deadline*/)
      -> bool override {
    return true;
  }
};

class workspace {
  std::filesystem::path _path;

public:
  workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-children-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }
  ~workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }
  workspace(workspace const&)                    = delete;
  auto operator=(workspace const&) -> workspace& = delete;

  [[nodiscard]] auto path() const -> std::filesystem::path const& {
    return _path;
  }
  auto write(std::filesystem::path const& relative, std::string_view text) const -> void {
    std::filesystem::create_directories((_path / relative).parent_path());
    std::ofstream(_path / relative, std::ios::binary) << text;
  }
};

// One gallery: fails for n = 2, waits on an answer for n = 9, otherwise completes.
auto const gallery_manifest = centurion::engine::testing::manifest_text(
    {.name_ = "gallery", .engine_version_ = "lua-5.5-v5", .required_ = R"({"n":"number"})", .additional_ = false});
constexpr std::string_view gallery_source = R"lua(
local input = json.decode(workflow.input())
if input.n == 2 then error("boom") end
if input.n == 9 then
  return workflow.complete(workflow.interact("hold", [[{"version":1,"prompt":"Go?","type":"approval"}]]))
end
return workflow.complete(json.encode({ n = input.n }))
)lua";

// A scan fans out one gallery per number; 0 names a workflow that isn't installed.
auto const scan_manifest = centurion::engine::testing::manifest_text({.name_           = "scan",
                                                                      .engine_version_ = "lua-5.5-v6",
                                                                      .required_       = R"({"mode":"string","ns":"array"})",
                                                                      .additional_     = false,
                                                                      .children_       = R"(["gallery@1"])"});
constexpr std::string_view scan_source = R"lua(
local spec = json.decode(workflow.input())
local items = {}
for i, n in ipairs(spec.ns) do
  items[i] = { key = string.format("g%d", n), input = json.encode({ n = n }), workflow = (n == 0) and "missing" or nil }
end
local outcome = workflow.children("galleries",
  { workflow = "gallery", items = items, concurrency = 2, on_failure = spec.mode })
local status = workflow.child_result("galleries", items[1].key)
return workflow.complete(json.encode({ total = outcome.total, succeeded = outcome.succeeded, failed = outcome.failed,
  cancelled = outcome.cancelled, skipped = outcome.skipped, triggered_by = outcome.triggered_by or "none", first = status }))
)lua";

struct host_fixture {
  workspace   space_;
  rt::runtime host_ = [this] {
    space_.write("bundles/gallery/bundle.json", gallery_manifest);
    space_.write("bundles/gallery/main.lua", gallery_source);
    space_.write("bundles/scan/bundle.json", scan_manifest);
    space_.write("bundles/scan/main.lua", scan_source);
    auto opened = rt::runtime::open(rt::runtime_options{.database_ = st::options{.path_ = space_.path() / "engine.db"}});
    REQUIRE(opened.has_value());
    auto installed = rt::install_bundles(
        opened->bundles(), space_.path() / "bundles", [&opened] { return opened->new_identifier(); }, rt::utc_now());
    REQUIRE(installed.has_value());
    return std::move(*opened);
  }();

  auto start(std::string_view mode, std::string_view ns) -> std::string {
    auto run = rt::start_bundle_run(host_, rt::bundle_start{.name_        = "scan",
                                                            .input_json_  = std::format(R"({{"mode":"{}","ns":{}}})", mode, ns),
                                                            .principal_   = "local",
                                                            .request_key_ = host_.new_identifier()});
    INFO((run.has_value() ? std::string_view{} : run.error().message()));
    REQUIRE(run.has_value());
    return run->id_;
  }

  auto drain() -> void {
    auto drained = host_.drain();
    INFO((drained.has_value() ? std::string_view{} : drained.error().message()));
    REQUIRE(drained.has_value());
  }

  auto read(std::string const& id) -> st::workflow_run {
    auto found = host_.workflows().run(id);
    REQUIRE(found.has_value());
    REQUIRE(found->has_value());
    return **found;
  }

  auto child(std::string const& parent, std::string_view item) -> st::workflow_run {
    auto items = host_.workflows().child_items(parent, "galleries");
    REQUIRE(items.has_value());
    auto const found = std::ranges::find(*items, item, &st::child_item::item_key_);
    REQUIRE(found != items->end());
    REQUIRE(found->child_run_id_.has_value());
    return read(*found->child_run_id_);
  }

  auto control(st::run_control_operation operation, std::string const& run_id) -> void {
    auto result = host_.controls().control(st::run_control_request{
        .operation_               = operation,
        .lineage_ref_             = std::nullopt,
        .run_id_                  = run_id,
        .expected_event_sequence_ = read(run_id).last_event_sequence_,
        .correlation_id_          = run_id,
        .reason_                  = "test",
        .requested_at_            = rt::utc_now(),
        .request_ =
            st::request_identity{.scope_ = "local", .key_ = host_.new_identifier(), .operation_digest_ = std::string(64, 'c')},
        .event_factory_ = [this](std::string_view, std::string_view event_type, std::optional<std::string_view>,
                                 std::uint64_t generation,
                                 std::uint64_t) -> std::expected<st::run_control_event_values, st::error> {
          return st::run_control_event_values{
              .id_           = host_.new_identifier(),
              .payload_json_ = std::format(R"json({{"schema_version":1,"control_generation":{},"event_type":"{}"}})json",
                                           generation, event_type)};
        },
    });
    INFO((result.has_value() ? std::string_view{} : result.error().message()));
    REQUIRE(result.has_value());
  }
};

} // namespace

TEST_CASE("a collect_all fan-out runs its children and completes with their outcome", "[runtime][children]") {
  host_fixture at;
  auto const   parent = at.start("collect_all", "[1,2,3,0]");
  at.drain();
  auto done = at.read(parent);
  REQUIRE(done.status_ == st::run_status::completed);
  CHECK(done.result_json_ == std::optional<std::string>{R"({"cancelled":0,"failed":2,"first":"completed","skipped":0,)"
                                                        R"("succeeded":2,"total":4,"triggered_by":"none"})"});
  auto first = at.child(parent, "g1");
  CHECK(first.parent_run_id_ == std::optional{parent});
  CHECK(first.root_run_id_ == parent);
  CHECK(first.status_ == st::run_status::completed);
  CHECK(at.child(parent, "g2").status_ == st::run_status::failed);

  auto items = at.host_.workflows().child_items(parent, "galleries");
  REQUIRE(items.has_value());
  CHECK((*items)[3].terminal_status_ == std::optional<std::string>{"refused"});
  CHECK((*items)[3].refusal_json_->contains("not_found"));

  auto replayed = at.host_.replay(parent);
  REQUIRE(replayed.has_value());
  CHECK(replayed->verdict_ == centurion::engine::workflow::replay_verdict::consistent);
}

TEST_CASE("a fail_fast group resolves at its first failure and the engine cancels what is still live", "[runtime][children]") {
  host_fixture at;
  auto const   parent = at.start("fail_fast", "[2,9,3]");
  at.drain();
  auto done = at.read(parent);
  REQUIRE(done.status_ == st::run_status::completed);
  CHECK(done.result_json_ == std::optional<std::string>{R"({"cancelled":0,"failed":1,"first":"failed","skipped":2,)"
                                                        R"("succeeded":0,"total":3,"triggered_by":"g2"})"});
  CHECK(at.child(parent, "g9").status_ == st::run_status::cancelled);
  auto items = at.host_.workflows().child_items(parent, "galleries");
  REQUIRE(items.has_value());
  CHECK((*items)[1].terminal_status_ == std::optional<std::string>{"cancelled"});
  CHECK((*items)[2].status_ == st::child_item_status::skipped);
  CHECK_FALSE((*items)[2].child_run_id_.has_value());
}
TEST_CASE("a parent waiting on children pauses with them, resumes to waiting, and cancels its tree",
          "[runtime][children][control]") {
  host_fixture at;
  auto const   parent = at.start("collect_all", "[9]");
  at.drain();
  REQUIRE(at.read(parent).status_ == st::run_status::waiting_children);
  REQUIRE(at.child(parent, "g9").status_ == st::run_status::waiting_user);

  at.control(st::run_control_operation::pause, parent);
  at.drain();
  CHECK(at.read(parent).status_ == st::run_status::paused);
  CHECK(at.child(parent, "g9").status_ == st::run_status::paused);

  at.control(st::run_control_operation::resume, parent);
  at.drain();
  CHECK(at.read(parent).status_ == st::run_status::waiting_children);
  CHECK(at.child(parent, "g9").status_ == st::run_status::waiting_user);

  at.control(st::run_control_operation::cancel, parent);
  at.drain();
  CHECK(at.read(parent).status_ == st::run_status::cancelled);
  CHECK(at.child(parent, "g9").status_ == st::run_status::cancelled);
}

TEST_CASE("a child run's span is a child of its parent's run span, in the root run's trace", "[runtime][children][telemetry]") {
  auto recorded = std::make_shared<std::pair<std::mutex, std::vector<telemetry::span>>>();
  auto pipeline = std::make_shared<telemetry::pipeline>(std::make_unique<span_recorder>(recorded));
  telemetry::install(pipeline);
  {
    host_fixture at;
    auto const   parent = at.start("collect_all", "[1,3]");
    at.drain();
    REQUIRE(at.read(parent).status_ == st::run_status::completed);
    auto const child = at.child(parent, "g1");
    REQUIRE(pipeline->flush(std::chrono::seconds{5}));

    std::scoped_lock const lock{recorded->first};
    auto const&            spans = recorded->second;
    auto const             of    = [&spans](std::string const& run_id) {
      return std::ranges::find(spans, telemetry::span_id_of(run_id, 0), &telemetry::span::span_id_);
    };
    auto const parent_span = of(parent);
    auto const child_span  = of(child.id_);
    REQUIRE(parent_span != spans.end());
    REQUIRE(child_span != spans.end());
    CHECK(parent_span->name_ == "run");
    CHECK_FALSE(parent_span->parent_span_id_.has_value());
    CHECK(child_span->name_ == "run");
    CHECK(child_span->trace_id_ == telemetry::trace_id_of(parent));
    CHECK(child_span->parent_span_id_ == std::optional{parent_span->span_id_});
  }
  telemetry::install({});
  pipeline->shutdown();
}
