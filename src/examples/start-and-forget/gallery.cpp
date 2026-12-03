/// @file
/// @brief The gallery activities, and starting the warm-up run.
module;

module centurion.engine.example.start_and_forget.gallery;

import std;
import centurion.engine.activity;
import centurion.engine.example.support;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::example::start_and_forget {
namespace {

auto gallery_input(std::string_view gallery) -> std::string {
  return json::writer{}.begin_object().key("gallery").value(gallery).end_object().finish().value_or("{}");
}

} // namespace

auto start_warmup(std::filesystem::path const& database, std::string_view parent_run_id, std::string_view gallery)
    -> std::expected<std::string, runtime::error> {
  auto host = runtime::runtime::open({.database_ = {.path_ = database.string()}});
  if (!host) {
    return std::unexpected(host.error());
  }
  auto run = runtime::start_bundle_run(*host, runtime::bundle_start{.name_        = "warmup",
                                                                    .input_json_  = gallery_input(gallery),
                                                                    .principal_   = "local",
                                                                    .request_key_ = std::format("{}/warmup", parent_run_id)});
  if (!run) {
    return std::unexpected(run.error());
  }
  return run->id_;
}

auto activities(std::filesystem::path database) -> std::vector<support::function_activity> {
  auto ingest = [](activity::activity_context const&) { return support::succeeded(R"({"images":3})"); };
  auto warm   = [](activity::activity_context const&) { return support::succeeded(R"({"thumbnails":3})"); };
  auto start  = [database](activity::activity_context const& context) {
    auto const gallery = support::member<std::string>(context.claim_.activity_.input_json_, "gallery");
    if (!gallery) {
      return support::failed("invalid_input", "the input needs a \"gallery\"");
    }
    auto run = start_warmup(database, context.claim_.activity_.run_id_, *gallery);
    if (!run) {
      return support::failed("start_failed", std::string(run.error().message()));
    }
    auto out = json::writer{}.begin_object().key("run").value(*run).end_object().finish();
    return out ? support::succeeded(std::move(*out)) : support::failed("internal", std::string(out.error().message()));
  };
  return {
      {.namespace_ = "example", .name_ = "ingest", .effect_ = store::activity_effect::pure, .run_ = ingest},
      {.namespace_ = "example", .name_ = "start_warmup", .effect_ = store::activity_effect::idempotent, .run_ = start},
      {.namespace_ = "example", .name_ = "warm", .effect_ = store::activity_effect::pure, .run_ = warm},
  };
}

auto install(runtime::runtime& host) -> std::expected<void, runtime::error> {
  auto installed = runtime::install_bundles(
      host.bundles(), std::filesystem::path{EXAMPLE_DIR} / "bundles", [&host] { return host.new_identifier(); },
      runtime::utc_now());
  if (!installed) {
    return std::unexpected(installed.error());
  }
  return {};
}

} // namespace centurion::engine::example::start_and_forget
