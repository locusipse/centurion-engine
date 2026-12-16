/// @file
/// @brief The chunk-processing activity and the run around it.
module;

module centurion.engine.example.chunked_checkpoint.chunks;

import std;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.example.support;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::example::chunked_checkpoint {
namespace {

auto now() -> store::timestamp {
  return runtime::utc_now();
}

// The last chunk any attempt of this activity checkpointed, or 0.
auto last_checkpoint(extension::evidence_view const& evidence) -> std::uint64_t {
  auto last = std::uint64_t{0};
  for (auto const& record : evidence.records()) {
    if (record.kind_ == store::effect_record_kind::checkpoint) {
      last = std::max(last, support::member<std::uint64_t>(record.content_json_, "done").value_or(0));
    }
  }
  return last;
}

auto process_chunks(settings const& with, activity::activity_context const& context) -> activity::execution_result {
  auto const& claimed = context.claim_;
  auto const  chunks  = support::member<std::uint64_t>(claimed.activity_.input_json_, "chunks").value_or(0);

  // Read where earlier attempts got to, and publish this attempt's progress, through a connection of our own.
  auto connection = support::evidence_connection::open(with.database_);
  if (!connection) {
    return support::failed("store", std::string(connection.error().message()));
  }
  auto evidence = extension::load_evidence((*connection)->activities(), claimed.activity_.id_);
  if (!evidence) {
    return support::failed("store", std::string(evidence.error().message()));
  }
  auto const resumed_after = last_checkpoint(*evidence);
  auto       publisher     = extension::evidence_publisher((*connection)->activities(), context, support::new_identifier);

  // Evidence starts with an intent: this attempt declares the work it is about to do before doing any. Its
  // checkpoints are only accepted after it, and only while the attempt still holds its lease.
  auto intent = json::writer{}.begin_object().key("resume_after").value(resumed_after).end_object().finish();
  if (!intent) {
    return support::failed("internal", std::string(intent.error().message()));
  }
  if (auto declared = publisher.publish_intent("process", std::move(*intent), now()); !declared) {
    return support::failed("fenced", std::string(declared.error().message()));
  }

  auto log = std::ofstream(with.work_log_, std::ios::app);
  for (auto chunk = resumed_after + 1; chunk <= chunks; ++chunk) {
    // The work itself. Here it's a line in a log; in a media library it would be a batch of face scans.
    log << std::format("chunk {} attempt {}\n", chunk, claimed.attempt_.ordinal_) << std::flush;

    auto content = json::writer{}.begin_object().key("done").value(chunk).end_object().finish();
    if (!content) {
      return support::failed("internal", std::string(content.error().message()));
    }
    if (auto published = publisher.publish_checkpoint(std::format("chunk/{}", chunk), std::move(*content), now()); !published) {
      // Refused: this attempt lost its lease or the run was cancelled, so another attempt owns the work now.
      return support::failed("fenced", std::string(published.error().message()));
    }
    support::crash_point(std::format("after-chunk-{}", chunk));
  }
  auto result =
      json::writer{}.begin_object().key("chunks").value(chunks).key("resumed_after").value(resumed_after).end_object().finish();
  return result ? support::succeeded(std::move(*result)) : support::failed("internal", std::string(result.error().message()));
}

} // namespace

auto open_runtime(settings const& with, async::executor& on) -> std::expected<runtime::runtime, runtime::error> {
  auto registry = support::make_registry(
      {{.namespace_ = "example",
        .name_      = "process_chunks",
        // Redoing a chunk is harmless, so a new attempt after a crash may run; the checkpoint makes it cheap.
        .effect_ = store::activity_effect::idempotent,
        .run_    = [with](activity::activity_context const& context) { return process_chunks(with, context); }}},
      on);
  if (!registry) {
    return std::unexpected(runtime::error{runtime::error_code::registration, std::string(registry.error().message())});
  }
  return runtime::runtime::open({.database_           = {.path_ = with.database_},
                                 .extensions_         = *registry,
                                 .lease_duration_     = std::chrono::seconds{1},
                                 .heartbeat_interval_ = std::chrono::milliseconds{250}});
}

auto process(runtime::runtime& host, settings const& with) -> std::expected<store::workflow_run, runtime::error> {
  if (auto recovered = host.recover(); !recovered) {
    return std::unexpected(recovered.error());
  }
  if (auto installed = runtime::install_bundles(
          host.bundles(), std::filesystem::path{EXAMPLE_DIR} / "bundles", [&host] { return host.new_identifier(); },
          runtime::utc_now());
      !installed) {
    return std::unexpected(installed.error());
  }
  auto input = json::writer{}.begin_object().key("chunks").value(with.chunks_).end_object().finish();
  if (!input) {
    return std::unexpected(runtime::error{runtime::error_code::invalid, std::string(input.error().message())});
  }
  // A fixed request key: after a crash, starting again finds the run the crashed process started.
  auto run = runtime::start_bundle_run(
      host, {.name_ = "process", .input_json_ = std::move(*input), .principal_ = "local", .request_key_ = "chunked-checkpoint"});
  if (!run) {
    return std::unexpected(run.error());
  }
  return support::settle(host, run->id_);
}

} // namespace centurion::engine::example::chunked_checkpoint
