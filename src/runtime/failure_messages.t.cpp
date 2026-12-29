// What a failed run keeps of its failure, through a whole runtime: the message reaches the run and its history, and a
// parent that waited for it, and a replay of either still agrees.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

namespace {

namespace rt = centurion::engine::runtime;
namespace st = centurion::engine::store;
namespace wf = centurion::engine::workflow;

} // namespace

TEST_CASE("a failed run keeps its message, and replays as it ran", "[runtime][errors][replay]") {
  auto host = rt::runtime::open(rt::runtime_options{.database_ = st::options{.path_ = ":memory:"}});
  REQUIRE(host.has_value());
  auto run =
      rt::start_script_run(*host, rt::script_start{.source_ = "local a\nreturn a.b", .name_ = "fails", .principal_ = "local"});
  REQUIRE(run.has_value());
  REQUIRE(host->drain().has_value());
  auto const read = host->workflows().run(run->id_);
  REQUIRE((read.has_value() && read->has_value()));
  CHECK((**read).status_ == st::run_status::failed);
  REQUIRE((**read).error_json_.has_value());
  CHECK((**read).error_json_->find("workflow:2: attempt to index a nil value") != std::string::npos);
  auto const replayed = host->replay(run->id_);
  REQUIRE(replayed.has_value());
  CHECK(replayed->verdict_ == wf::replay_verdict::consistent);
  // Another source that fails in another way still agrees: the message is not a decision.
  auto const other = host->replay(run->id_, "error('different')");
  REQUIRE(other.has_value());
  CHECK(other->verdict_ == wf::replay_verdict::consistent);
}
