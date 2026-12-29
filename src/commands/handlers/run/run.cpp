/// @file
/// @brief Implements the `run` command family.
module centurion.engine.commands.handlers.run;

import std;
import centurion.engine.commands.context;
import centurion.engine.commands.handlers.shared;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.workflow;

namespace centurion::engine::commands::handlers {

auto run_start(context& invocation, run_start_arguments const& arguments) -> exit_code {
  auto selector = parse_selector(arguments.bundle_);
  if (!selector) {
    return refuse(invocation, exit_code::usage, "error: " + std::string{selector.error()});
  }
  auto const effects_text = arguments.effects_.value_or("{}");
  auto       effects      = runtime::parse_effects_json(effects_text);
  if (!effects) {
    return refuse(invocation, exit_code::usage, std::format("error: --effects: {}", effects.error().message()));
  }
  if (auto refused = refuse_local(invocation, arguments.local_)) {
    return *refused;
  }
  // Made once: a start the daemon took and never answered is then found again when this process makes it.
  auto const key = arguments.key_.value_or(crypto::random_hex_token());
  if (through_daemon(invocation, arguments.local_)) {
    // Client mode: the daemon starts the run, and evaluates it.
    auto input = json::document::parse(arguments.input_);
    if (!input) {
      return refuse(invocation, exit_code::usage, "error: --input is not JSON");
    }
    auto request = json::writer{};
    request.begin_object().key("bundle").value(selector->first);
    if (selector->second) {
      request.key("version").value(*selector->second);
    }
    if (arguments.effects_) {
      auto const parsed = json::document::parse(effects_text);
      request.key("effects").value(parsed->root());
    }
    request.key("input").value(input->root()).key("request_key").value(std::string_view{key});
    request.end_object();
    if (auto through = start_through_daemon(invocation, "run.start_bundle", request.finish().value_or("{}"), arguments.wait_,
                                            wait_timeout(arguments.timeout_))) {
      return *through;
    }
  }
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto run = runtime::start_bundle_run(*host, runtime::bundle_start{.name_        = selector->first,
                                                                    .version_     = selector->second,
                                                                    .input_json_  = arguments.input_,
                                                                    .principal_   = invocation.principal_,
                                                                    .request_key_ = key,
                                                                    .effects_     = *effects});
  if (!run) {
    return fail(invocation, run.error());
  }
  if (arguments.wait_) {
    return drive(*host, invocation, run->id_, wait_timeout(arguments.timeout_));
  }
  print_run(invocation, *run);
  return exit_code::ok;
}

auto run_list(context& invocation, run_list_arguments const& arguments) -> exit_code {
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto runs = host->workflows().owned_runs_page(
      invocation.principal_, store::run_filter{.live_only_ = !arguments.all_, .status_ = std::nullopt}, std::nullopt, 1000);
  if (!runs) {
    return fail(invocation, runs.error().message());
  }
  json::writer out;
  out.begin_array();
  for (auto const& run : *runs) {
    if (invocation.json_) {
      run_json(out, run);
    } else {
      print_run(invocation, run);
    }
  }
  out.end_array();
  if (invocation.json_) {
    invocation.out_ << out.finish().value_or("[]") << '\n';
  }
  return exit_code::ok;
}

auto run_show(context& invocation, run_id_arguments const& arguments) -> exit_code {
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto run = host->workflows().run(arguments.run_);
  if (!run) {
    return fail(invocation, run.error().message());
  }
  if (!*run) {
    return fail(invocation, std::format("workflow run {} does not exist", arguments.run_));
  }
  print_run(invocation, **run);
  if (!invocation.json_) {
    // What the run may use.
    auto grants = host->workflows().grants((**run).id_);
    if (!grants) {
      return fail(invocation, grants.error().message());
    }
    for (auto const& grant : *grants) {
      invocation.out_ << std::format("  grant: {}{}\n", grant.capability_,
                                     grant.limits_json_ == "{}" ? std::string{} : std::format(" {}", grant.limits_json_));
    }
    // Pending activities, and whether this binary would run them.
    auto pending = host->pending_activities((**run).id_);
    if (!pending) {
      return fail(invocation, pending.error());
    }
    for (auto const& group : *pending) {
      invocation.out_ << std::format("  pending: {} ({}) x{}, {}\n", group.activity_type_,
                                     store::activity_effect_name(group.effect_), group.activities_,
                                     group.served_ ? "served here" : "not served by this process");
    }
  }
  return exit_code::ok;
}

auto run_history(context& invocation, run_id_arguments const& arguments) -> exit_code {
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto events = host->workflows().events(arguments.run_);
  if (!events) {
    return fail(invocation, events.error().message());
  }
  for (auto const& event : *events) {
    if (invocation.json_) {
      json::writer out;
      event_json(out, event);
      invocation.out_ << out.finish().value_or("{}") << '\n';
    } else {
      invocation.out_ << std::format("{:>4}  {}  {}{}\n", event.sequence_, timestamp_text(event.created_at_), event.event_type_,
                                     event.command_key_ ? std::format("  [{}]", *event.command_key_) : std::string{});
    }
  }
  return exit_code::ok;
}

// A run's capability calls, one line each, or as JSON.
auto run_effects(context& invocation, run_effects_arguments const& arguments) -> exit_code {
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto const activity = arguments.activity_;
  auto       calls = host->effects().calls(arguments.run_, activity ? std::optional<std::string_view>{*activity} : std::nullopt);
  if (!calls) {
    return fail(invocation, calls.error().message());
  }
  if (invocation.json_) {
    invocation.out_ << runtime::effects_json(*calls) << '\n';
    return exit_code::ok;
  }
  for (auto const& call : *calls) {
    auto const took = call.finished_at_ ? std::format(" {}ms", (*call.finished_at_ - call.started_at_).count()) : std::string{};
    invocation.out_ << std::format("{:>5}  {}  {}#{}  {}@{} ({})  {} {}{}{}\n", call.id_, timestamp_text(call.started_at_),
                                   call.activity_id_, call.position_, call.capability_, call.capability_version_,
                                   call.implementation_, store::to_string(call.state_), store::to_string(call.rule_), took,
                                   call.reuses_ ? std::format(" reuses {}", *call.reuses_) : std::string{});
    if (call.input_json_) {
      invocation.out_ << "       input:  " << *call.input_json_ << '\n';
    }
    if (call.output_json_) {
      invocation.out_ << "       output: " << *call.output_json_ << '\n';
    }
    if (call.failure_json_) {
      invocation.out_ << "       failure: " << *call.failure_json_ << '\n';
    }
    if (call.capture_ != store::payload_capture::full) {
      invocation.out_ << "       payloads: " << store::to_string(call.capture_) << '\n';
    }
  }
  return exit_code::ok;
}

auto run_effects_prune(context& invocation) -> exit_code {
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto pruned = host->effects().prune(std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()));
  if (!pruned) {
    return fail(invocation, pruned.error().message());
  }
  invocation.out_ << std::format("pruned the payloads of {} call(s)\n", *pruned);
  return exit_code::ok;
}

namespace {

// `run.pause`, `run.resume` or `run.cancel` through the daemon: none when it goes ahead in-process. The daemon fences
// the control on the sequence it reads on its scheduler's thread, between passes, so it needs no retry here.
auto control_through_daemon(run_control_arguments const& arguments, context& invocation, std::string_view name,
                            std::string const& reason) -> std::optional<exit_code> {
  if (!through_daemon(invocation)) {
    return std::nullopt;
  }
  auto const run_id  = arguments.run_;
  auto       request = json::writer{};
  request.begin_object()
      .key("run_id")
      .value(run_id)
      .key("reason")
      .value(reason)
      .key("request_key")
      .value(arguments.key_.value_or(crypto::random_hex_token()))
      .end_object();
  auto sent = mutate_through_daemon(invocation, std::format("run.{}", name), request.finish().value_or("{}"));
  if (!sent) {
    return sent.error();
  }
  if (!*sent) {
    return std::nullopt;
  }
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto run = host->workflows().run(run_id);
  if (!run || !*run) {
    return fail(invocation, std::format("workflow run {} cannot be read back", run_id));
  }
  print_run(invocation, **run);
  return exit_code::ok;
}

auto run_control(context& invocation, run_control_arguments const& arguments, store::run_control_operation operation)
    -> exit_code {
  if (auto refused = refuse_lineage(invocation, arguments.lineage_)) {
    return *refused;
  }
  {
    auto const name   = operation == store::run_control_operation::pause    ? "pause"
                        : operation == store::run_control_operation::resume ? "resume"
                                                                            : "cancel";
    auto const reason = arguments.reason_.value_or(std::format("{} requested from the command line", name));
    if (auto through = control_through_daemon(arguments, invocation, name, reason)) {
      return *through;
    }
  }
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto const run_id  = arguments.run_;
  auto const name    = operation == store::run_control_operation::pause    ? "pause"
                       : operation == store::run_control_operation::resume ? "resume"
                                                                           : "cancel";
  auto const reason  = arguments.reason_.value_or(std::format("{} requested from the command line", name));
  auto const caller  = arguments.key_;
  auto const lineage = arguments.lineage_;
  auto const digest  = crypto::sha256_hex(std::format("{}\n{}\n{}", name, run_id, lineage.value_or("")));

  // The control carries the sequence read here, so a run that moves in between (under a running scheduler, say) is
  // refused as a conflict, and the ledger records that as the key's outcome. When the CLI chose the key, it reads the
  // run again and retries under a new one. A caller's `--key` is tried once: its outcome is the caller's to act on.
  constexpr int attempts = 20;
  for (int attempt = 1;; ++attempt) {
    auto run = host->workflows().run(run_id);
    if (!run || !*run) {
      return fail(invocation, std::format("workflow run {} does not exist", run_id));
    }
    auto result = host->controls().control(store::run_control_request{
        .operation_               = operation,
        .lineage_ref_             = lineage,
        .run_id_                  = run_id,
        .expected_event_sequence_ = (**run).last_event_sequence_,
        .correlation_id_          = run_id,
        .reason_                  = reason,
        .requested_at_            = runtime::utc_now(),
        .request_                 = store::request_identity{.scope_            = invocation.principal_,
                                                            .key_              = caller.value_or(host->new_identifier()),
                                                            .operation_digest_ = digest},
        .event_factory_           = [&host](std::string_view, std::string_view event_type, std::optional<std::string_view>,
                                            std::uint64_t generation,
                                            std::uint64_t) -> std::expected<store::run_control_event_values, store::error> {
          return store::run_control_event_values{
              .id_           = host->new_identifier(),
              .payload_json_ = std::format(R"json({{"schema_version":1,"control_generation":{},"event_type":"{}"}})json",
                                           generation, event_type)};
        },
    });
    if (result) {
      print_run(invocation, result->run_);
      return exit_code::ok;
    }
    if (caller || result.error().code() != store::error_code::conflict || attempt == attempts) {
      return fail(invocation, result.error().message());
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{std::min(10 * attempt, 100)});
  }
}

} // namespace

auto run_pause(context& invocation, run_control_arguments const& arguments) -> exit_code {
  return run_control(invocation, arguments, store::run_control_operation::pause);
}

auto run_resume(context& invocation, run_control_arguments const& arguments) -> exit_code {
  return run_control(invocation, arguments, store::run_control_operation::resume);
}

auto run_cancel(context& invocation, run_control_arguments const& arguments) -> exit_code {
  return run_control(invocation, arguments, store::run_control_operation::cancel);
}

namespace {

// Sends a signal to a run's inbox. A run waiting on its name takes it at once; otherwise it waits there.
// Prints a send as `run signal` does, in-process or through a daemon.
auto print_signal(context& invocation, std::string_view signal_id, std::uint64_t ordinal, bool delivered, bool replayed)
    -> exit_code {
  auto const outcome = delivered ? "delivered" : "queued";
  if (invocation.json_) {
    json::writer out;
    out.begin_object()
        .key("signal_id")
        .value(signal_id)
        .key("ordinal")
        .value(ordinal)
        .key("outcome")
        .value(outcome)
        .key("replayed")
        .value(replayed)
        .end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return exit_code::ok;
  }
  invocation.out_ << std::format("{}  ordinal {}  {}{}\n", signal_id, ordinal, outcome, replayed ? "  (replayed)" : "");
  return exit_code::ok;
}

// `run.signal` through the daemon: none when it goes ahead in-process.
auto signal_through_daemon(run_signal_arguments const& arguments, context& invocation, std::string const& key)
    -> std::optional<exit_code> {
  if (!through_daemon(invocation)) {
    return std::nullopt;
  }
  auto const payload_text = arguments.payload_;
  auto       payload      = json::document::parse(payload_text);
  if (!payload) {
    return refuse(invocation, exit_code::usage, "error: --payload is not JSON");
  }
  auto request = json::writer{};
  request.begin_object()
      .key("run_id")
      .value(arguments.run_)
      .key("name")
      .value(arguments.name_)
      .key("payload")
      .value(payload->root())
      .key("request_key")
      .value(std::string_view{key})
      .end_object();
  auto sent = mutate_through_daemon(invocation, "run.signal", request.finish().value_or("{}"));
  if (!sent) {
    return sent.error();
  }
  if (!*sent) {
    return std::nullopt;
  }
  auto document = json::document::parse(**sent);
  if (!document) {
    return fail(invocation, "the daemon's run.signal result is not JSON");
  }
  auto const text = [&](std::string_view key) {
    return document->at_key(key).and_then([](json::value found) { return found.get<std::string>(); });
  };
  auto const flag = [&](std::string_view key) {
    return document->at_key(key).and_then([](json::value found) { return found.get<bool>(); });
  };
  auto const id      = text("signal_id");
  auto const ordinal = document->at_key("ordinal").and_then([](json::value found) { return found.get<std::uint64_t>(); });
  auto const outcome = text("outcome");
  if (!id || !ordinal || !outcome) {
    return fail(invocation, "the daemon's run.signal result names no signal");
  }
  return print_signal(invocation, *id, *ordinal, *outcome == "delivered", flag("replayed").value_or(false));
}

} // namespace

auto run_signal(context& invocation, run_signal_arguments const& arguments) -> exit_code {
  if (auto refused = refuse_lineage(invocation, arguments.lineage_)) {
    return *refused;
  }
  // Made once, as a start's is, so that a signal is delivered once.
  auto const key = arguments.key_.value_or(crypto::random_hex_token());
  if (auto through = signal_through_daemon(arguments, invocation, key)) {
    return *through;
  }
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto sent = host->signal(runtime::signal_send{.run_id_       = arguments.run_,
                                                .name_         = arguments.name_,
                                                .payload_json_ = arguments.payload_,
                                                .principal_    = invocation.principal_,
                                                .lineage_ref_  = arguments.lineage_,
                                                .request_key_  = key});
  if (!sent) {
    return fail(invocation, sent.error());
  }
  return print_signal(invocation, sent->signal_id_, sent->ordinal_, sent->delivered_, sent->replayed_);
}

auto run_replay(context& invocation, run_replay_arguments const& arguments) -> exit_code {
  std::optional<std::string> source;
  if (auto const file = arguments.source_) {
    auto text = read_text(*file);
    if (!text) {
      return fail(invocation, text.error());
    }
    source = std::move(*text);
  }
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto report = host->replay(arguments.run_, std::move(source));
  if (!report) {
    return fail(invocation, report.error());
  }
  auto const consistent = report->verdict_ == workflow::replay_verdict::consistent;
  if (invocation.json_) {
    json::writer out;
    out.begin_object()
        .key("verdict")
        .value(consistent ? "consistent" : "diverged")
        .key("evaluation")
        .value(evaluation_name(report->status_))
        .key("commands")
        .value(report->commands_)
        .key("detail")
        .value(report->detail_)
        .end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
  } else {
    invocation.out_ << (consistent ? "consistent: " : "nondeterministic: ") << report->detail_ << '\n';
  }
  return consistent ? exit_code::ok : exit_code::diverged;
}

// One JSON object per line: the run, its definition, every event, every activity with its attempts
// and effect records, and every interaction. Enough to grade or archive the run without the database.
auto run_export(context& invocation, run_id_arguments const& arguments) -> exit_code {
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto const run_id = arguments.run_;
  auto       run    = host->workflows().run(run_id);
  if (!run || !*run) {
    return fail(invocation, std::format("workflow run {} does not exist", run_id));
  }
  auto definition = host->workflows().definition((**run).definition_id_);
  auto events     = host->workflows().events(run_id);
  if (!definition || !*definition || !events) {
    return fail(invocation, "the run's definition or history cannot be read");
  }
  auto const line = [&invocation](std::string_view record, auto&& body) {
    json::writer out;
    out.begin_object().key("record").value(record);
    body(out);
    out.end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
  };
  line("run", [&](json::writer& out) {
    out.key("run");
    run_json(out, **run);
  });
  line("definition", [&](json::writer& out) {
    auto const& d = **definition;
    out.key("id")
        .value(d.id_)
        .key("name")
        .value(d.name_)
        .key("version")
        .value(d.version_)
        .key("engine_version")
        .value(d.engine_version_)
        .key("source_sha256")
        .value(d.source_sha256_)
        .key("source")
        .value(d.source_);
  });
  for (auto const& event : *events) {
    line("event", [&](json::writer& out) {
      out.key("event");
      event_json(out, event);
    });
  }
  for (auto const& event : *events) {
    if (event.event_type_ == "activity.scheduled" && event.activity_id_) {
      auto activity = host->activities().find(*event.activity_id_);
      if (!activity || !*activity) {
        continue;
      }
      auto attempts = host->activities().attempts((**activity).id_);
      auto records  = host->activities().effect_records((**activity).id_);
      line("activity", [&](json::writer& out) {
        auto const& a = **activity;
        out.key("id")
            .value(a.id_)
            .key("command_key")
            .value(a.command_key_)
            .key("activity_type")
            .value(a.activity_type_)
            .key("attempts")
            .value(attempts ? attempts->size() : 0U)
            .key("effect_records")
            .value(records ? records->size() : 0U);
        out.key("input");
        embed(out, a.input_json_);
        out.key("result");
        embed(out, a.result_json_);
        out.key("error");
        embed(out, a.error_json_);
      });
    }
    if (event.event_type_ == "interaction.requested" && event.interaction_id_) {
      auto interaction = host->interactions().get(*event.interaction_id_);
      if (!interaction || !*interaction) {
        continue;
      }
      line("interaction", [&](json::writer& out) {
        auto const& i = **interaction;
        out.key("id").value(i.id_).key("command_key").value(i.command_key_).key("prompt").value(i.prompt_);
        out.key("response");
        embed(out, i.response_json_);
      });
    }
  }
  return exit_code::ok;
}

} // namespace centurion::engine::commands::handlers
