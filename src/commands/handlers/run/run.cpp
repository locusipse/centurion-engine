/// @file
/// @brief Implements the `run` command family.
module centurion.engine.commands.handlers.run;

import std;
import centurion.engine.commands.context;
import centurion.engine.commands.handlers.shared;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.store;
import centurion.engine.workflow;

namespace centurion::engine::commands::handlers {

namespace {

auto run_start(cli::arguments const& args, context& invocation) -> exit_code {
  auto selector = parse_selector(*args.value("bundle"));
  if (!selector) {
    invocation.err_ << "error: " << selector.error() << '\n';
    return exit_code::usage;
  }
  auto const effects_text = args.value("effects").value_or("{}");
  auto       effects      = runtime::parse_effects_json(effects_text);
  if (!effects) {
    invocation.err_ << "error: --effects: " << effects.error().message() << '\n';
    return exit_code::usage;
  }
  if (auto refused = refuse_local(invocation, args.flag("local"))) {
    return *refused;
  }
  if (through_daemon(invocation, args.flag("local"))) {
    // Client mode (ADR-0014, ADR-0026): the daemon starts the run, and evaluates it.
    auto input = json::document::parse(args.value("input").value_or("{}"));
    if (!input) {
      invocation.err_ << "error: --input is not JSON\n";
      return exit_code::usage;
    }
    auto request = json::writer{};
    request.begin_object().key("bundle").value(selector->first);
    if (selector->second) {
      request.key("version").value(*selector->second);
    }
    if (args.value("effects")) {
      auto const parsed = json::document::parse(effects_text);
      request.key("effects").value(parsed->root());
    }
    request.key("input").value(input->root()).key("request_key").value(args.value("key").value_or(crypto::random_hex_token()));
    request.end_object();
    if (auto through = start_through_daemon(invocation, "run.start_bundle", request.finish().value_or("{}"), args.flag("wait"),
                                            wait_timeout(args))) {
      return *through;
    }
  }
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto run =
      runtime::start_bundle_run(*host, runtime::bundle_start{.name_        = selector->first,
                                                             .version_     = selector->second,
                                                             .input_json_  = args.value("input").value_or("{}"),
                                                             .principal_   = invocation.principal_,
                                                             .request_key_ = args.value("key").value_or(host->new_identifier()),
                                                             .effects_     = *effects});
  if (!run) {
    return fail(invocation, run.error());
  }
  if (args.flag("wait")) {
    return drive(*host, invocation, run->id_, wait_timeout(args));
  }
  print_run(invocation, *run);
  return exit_code::ok;
}

auto run_list(cli::arguments const& args, context& invocation) -> exit_code {
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto runs = host->workflows().owned_runs_page(
      invocation.principal_, store::run_filter{.live_only_ = !args.flag("all"), .status_ = std::nullopt}, std::nullopt, 1000);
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

auto run_show(cli::arguments const& args, context& invocation) -> exit_code {
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto run = host->workflows().run(*args.value("run"));
  if (!run) {
    return fail(invocation, run.error().message());
  }
  if (!*run) {
    return fail(invocation, std::format("workflow run {} does not exist", *args.value("run")));
  }
  print_run(invocation, **run);
  if (!invocation.json_) {
    // What the run may use (ADR-0030).
    auto grants = host->workflows().grants((**run).id_);
    if (!grants) {
      return fail(invocation, grants.error().message());
    }
    for (auto const& grant : *grants) {
      invocation.out_ << std::format("  grant: {}{}\n", grant.capability_,
                                     grant.limits_json_ == "{}" ? std::string{} : std::format(" {}", grant.limits_json_));
    }
    // Pending activities, and whether this binary would run them (ADR-0010).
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

auto run_history(cli::arguments const& args, context& invocation) -> exit_code {
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto events = host->workflows().events(*args.value("run"));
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

// ADR-0032: a run's capability calls, one line each, or as JSON.
auto run_effects(cli::arguments const& args, context& invocation) -> exit_code {
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto const activity = args.value("activity");
  auto calls = host->effects().calls(*args.value("run"), activity ? std::optional<std::string_view>{*activity} : std::nullopt);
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

auto run_effects_prune(cli::arguments const&, context& invocation) -> exit_code {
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

// `run.pause`, `run.resume` or `run.cancel` through the daemon: none when it goes ahead in-process. The daemon fences
// the control on the sequence it reads on its scheduler's thread, between passes, so it needs no retry here.
auto control_through_daemon(cli::arguments const& args, context& invocation, std::string_view name, std::string const& reason)
    -> std::optional<exit_code> {
  if (!through_daemon(invocation)) {
    return std::nullopt;
  }
  auto const run_id  = *args.value("run");
  auto       request = json::writer{};
  request.begin_object()
      .key("run_id")
      .value(run_id)
      .key("reason")
      .value(reason)
      .key("request_key")
      .value(args.value("key").value_or(crypto::random_hex_token()))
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

auto run_control(cli::arguments const& args, context& invocation, store::run_control_operation operation) -> exit_code {
  if (auto refused = refuse_lineage(invocation, args.value("lineage"))) {
    return *refused;
  }
  {
    auto const name   = operation == store::run_control_operation::pause    ? "pause"
                        : operation == store::run_control_operation::resume ? "resume"
                                                                            : "cancel";
    auto const reason = args.value("reason").value_or(std::format("{} requested from the command line", name));
    if (auto through = control_through_daemon(args, invocation, name, reason)) {
      return *through;
    }
  }
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto const run_id  = *args.value("run");
  auto const name    = operation == store::run_control_operation::pause    ? "pause"
                       : operation == store::run_control_operation::resume ? "resume"
                                                                           : "cancel";
  auto const reason  = args.value("reason").value_or(std::format("{} requested from the command line", name));
  auto const caller  = args.value("key");
  auto const lineage = args.value("lineage");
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

// ADR-0022: sends a signal to a run's inbox. A run waiting on its name takes it at once; otherwise it waits there.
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

// `run.signal` through the daemon (ADR-0097): none when it goes ahead in-process.
auto signal_through_daemon(cli::arguments const& args, context& invocation) -> std::optional<exit_code> {
  if (!through_daemon(invocation)) {
    return std::nullopt;
  }
  auto const payload_text = args.value("payload").value_or("{}");
  auto       payload      = json::document::parse(payload_text);
  if (!payload) {
    invocation.err_ << "error: --payload is not JSON\n";
    return exit_code::usage;
  }
  auto request = json::writer{};
  request.begin_object()
      .key("run_id")
      .value(*args.value("run"))
      .key("name")
      .value(*args.value("name"))
      .key("payload")
      .value(payload->root())
      .key("request_key")
      .value(args.value("key").value_or(crypto::random_hex_token()))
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

auto run_signal(cli::arguments const& args, context& invocation) -> exit_code {
  if (auto refused = refuse_lineage(invocation, args.value("lineage"))) {
    return *refused;
  }
  if (auto through = signal_through_daemon(args, invocation)) {
    return *through;
  }
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto sent = host->signal(runtime::signal_send{.run_id_       = *args.value("run"),
                                                .name_         = *args.value("name"),
                                                .payload_json_ = args.value("payload").value_or("{}"),
                                                .principal_    = invocation.principal_,
                                                .lineage_ref_  = args.value("lineage"),
                                                .request_key_  = args.value("key").value_or("")});
  if (!sent) {
    return fail(invocation, sent.error());
  }
  return print_signal(invocation, sent->signal_id_, sent->ordinal_, sent->delivered_, sent->replayed_);
}

auto run_replay(cli::arguments const& args, context& invocation) -> exit_code {
  std::optional<std::string> source;
  if (auto const file = args.value("source")) {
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
  auto report = host->replay(*args.value("run"), std::move(source));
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
auto run_export(cli::arguments const& args, context& invocation) -> exit_code {
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto const run_id = *args.value("run");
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

} // namespace

auto add_run_commands(cli::application& application, runtime::runtime_options const& base, global_defaults const& defaults)
    -> std::expected<void, std::string> {
  using enum store::run_control_operation;
  application.describe({"run"}, "start, inspect, control and replay workflow runs");
  auto const                run     = cli::positional_spec{.name_ = "run", .help_ = "workflow run identifier"};
  auto const                lineage = cli::option_spec{.name_ = "lineage", .help_ = "lineage reference the caller acts through"};
  auto const                key     = cli::option_spec{.name_ = "key", .help_ = "idempotency key (default: a new one)"};
  std::vector<cli::command> commands{
      {.path_        = {"run", "start"},
       .help_        = "start a run of an installed bundle",
       .positionals_ = {{.name_ = "bundle", .help_ = "name (published version) or name@version"}},
       .options_     = {{.name_ = "input", .help_ = "input JSON", .default_ = "{}"},
                        key,
                        {.name_ = "wait",
                         .help_ = "wait until the run settles (through the daemon when one serves the database)",
                         .flag_ = true},
                        {.name_ = "timeout", .help_ = "seconds to wait with --wait", .default_ = "600"},
                        {.name_ = "local",
                         .help_ = "start and evaluate in this process; refused while a daemon serves the database",
                         .flag_ = true},
                        effects_option},
       .handler_     = bind(base, defaults, run_start)},
      {.path_    = {"run", "list"},
       .help_    = "list runs that are not finished (or every run, newest first)",
       .options_ = {{.name_ = "all", .help_ = "include finished runs", .flag_ = true}},
       .handler_ = bind(base, defaults, run_list)},
      {.path_ = {"run", "show"}, .help_ = "show a run", .positionals_ = {run}, .handler_ = bind(base, defaults, run_show)},
      {.path_        = {"run", "effects"},
       .help_        = "list a run's capability calls in order, from its effect log",
       .positionals_ = {run},
       .options_     = {{.name_ = "activity", .help_ = "only this activity's calls"}},
       .handler_     = bind(base, defaults, run_effects)},
      {.path_    = {"run", "prune-effects"},
       .help_    = "drop the recorded payloads each run's retention allows",
       .handler_ = bind(base, defaults, run_effects_prune)},
      {.path_        = {"run", "history"},
       .help_        = "print a run's event history",
       .positionals_ = {run},
       .handler_     = bind(base, defaults, run_history)},
      {.path_        = {"run", "pause"},
       .help_        = "pause a run at its next safe point",
       .positionals_ = {run},
       .options_     = {lineage, key},
       .handler_ = bind(base, defaults,
                        [](cli::arguments const& args, context& invocation) { return run_control(args, invocation, pause); })},
      {.path_        = {"run", "resume"},
       .help_        = "resume a paused run",
       .positionals_ = {run},
       .options_     = {lineage, key},
       .handler_ = bind(base, defaults,
                        [](cli::arguments const& args, context& invocation) { return run_control(args, invocation, resume); })},
      {.path_        = {"run", "cancel"},
       .help_        = "cancel a run and the activities it owns",
       .positionals_ = {run},
       .options_     = {lineage, key, {.name_ = "reason", .help_ = "why"}},
       .handler_ = bind(base, defaults,
                        [](cli::arguments const& args, context& invocation) { return run_control(args, invocation, cancel); })},
      {.path_        = {"run", "signal"},
       .help_        = "send a signal to a run's inbox (lua-5.5-v9 workflow.receive takes it)",
       .positionals_ = {run, {.name_ = "name", .help_ = "signal name: letters, digits, '.', ':', '_' and '-'"}},
       .options_     = {{.name_ = "payload", .help_ = "payload JSON", .default_ = "{}"}, lineage, key},
       .handler_     = bind(base, defaults, run_signal)},
      {.path_        = {"run", "replay"},
       .help_        = "re-evaluate a run against its frozen source (or --source) and report any divergence",
       .positionals_ = {run},
       .options_     = {{.name_ = "source", .help_ = "replay this Lua file instead of the frozen source"}},
       .handler_     = bind(base, defaults, run_replay)},
      {.path_        = {"run", "export"},
       .help_        = "write a run's definition, history, activities and interactions as JSON lines",
       .positionals_ = {run},
       .handler_     = bind(base, defaults, run_export)},
  };
  for (auto& added : commands) {
    if (auto registered = application.add(std::move(added)); !registered) {
      return registered;
    }
  }
  return {};
}

} // namespace centurion::engine::commands::handlers
