/// @file
/// @brief Implements the shared handler helpers.
module centurion.engine.cmd.centurion_workflow.handlers.shared;

import std;

namespace centurion::engine::cmd::centurion_workflow::handlers {

using runtime::error_code;

auto status_name(store::run_status status) -> std::string_view {
  switch (status) {
  case store::run_status::pending:
    return "pending";
  case store::run_status::runnable:
    return "runnable";
  case store::run_status::running:
    return "running";
  case store::run_status::waiting_activity:
    return "waiting_activity";
  case store::run_status::waiting_retry:
    return "waiting_retry";
  case store::run_status::waiting_user:
    return "waiting_user";
  case store::run_status::paused:
    return "paused";
  case store::run_status::suspended:
    return "suspended";
  case store::run_status::completed:
    return "completed";
  case store::run_status::failed:
    return "failed";
  case store::run_status::cancelled:
    return "cancelled";
  case store::run_status::nondeterministic:
    return "nondeterministic";
  case store::run_status::waiting_children:
    return "waiting_children";
  case store::run_status::waiting_timer:
    return "waiting_timer";
  case store::run_status::waiting_signal:
    return "waiting_signal";
  }
  return "unknown";
}

auto evaluation_name(workflow::evaluation_status status) -> std::string_view {
  switch (status) {
  case workflow::evaluation_status::completed:
    return "completed";
  case workflow::evaluation_status::failed:
    return "failed";
  case workflow::evaluation_status::schedule_activity:
    return "schedule_activity";
  case workflow::evaluation_status::request_interaction:
    return "request_interaction";
  case workflow::evaluation_status::waiting_interaction:
    return "waiting_interaction";
  case workflow::evaluation_status::start_children:
    return "start_children";
  case workflow::evaluation_status::start_detached:
    return "start_detached";
  case workflow::evaluation_status::sleep:
    return "sleep";
  case workflow::evaluation_status::receive_signal:
    return "receive_signal";
  }
  return "unknown";
}

auto timestamp_text(store::timestamp value) -> std::string {
  return std::format("{:%FT%T}Z", value);
}

// The exit code a run's status implies.
auto run_exit(store::run_status status) -> exit_code {
  switch (status) {
  case store::run_status::failed:
  case store::run_status::cancelled:
  case store::run_status::nondeterministic:
    return exit_code::run_failed;
  case store::run_status::waiting_user:
  case store::run_status::paused:
    return exit_code::run_waiting;
  default:
    return exit_code::ok;
  }
}

// Writes embedded JSON text as a value, or as a string when it does not parse.
auto embed(json::writer& out, std::optional<std::string> const& text) -> void {
  if (!text) {
    out.null();
    return;
  }
  auto document = json::document::parse(*text);
  if (document) {
    out.value(document->root());
  } else {
    out.value(std::string_view{*text});
  }
}

auto run_json(json::writer& out, store::workflow_run const& run) -> void {
  out.begin_object()
      .key("id")
      .value(run.id_)
      .key("definition_id")
      .value(run.definition_id_)
      .key("root_run_id")
      .value(run.root_run_id_)
      .key("status")
      .value(status_name(run.status_))
      .key("last_event_sequence")
      .value(run.last_event_sequence_);
  out.key("input");
  embed(out, run.input_json_);
  out.key("result");
  embed(out, run.result_json_);
  out.key("error");
  embed(out, run.error_json_);
  out.key("created_at").value(timestamp_text(run.created_at_)).key("updated_at").value(timestamp_text(run.updated_at_));
  out.end_object();
}

auto print_run(context& invocation, store::workflow_run const& run) -> void {
  if (invocation.json_) {
    json::writer out;
    run_json(out, run);
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return;
  }
  invocation.out_ << std::format("{}  {}  sequence {}  created {}\n", run.id_, status_name(run.status_), run.last_event_sequence_,
                                 timestamp_text(run.created_at_));
  if (run.result_json_) {
    invocation.out_ << "  result: " << *run.result_json_ << '\n';
  }
  if (run.error_json_) {
    invocation.out_ << "  error:  " << *run.error_json_ << '\n';
  }
}

auto fail(context& invocation, runtime::error const& failure) -> exit_code {
  // A durable refusal's message is "<code>\n<message>"; print it on one line.
  auto message = std::string(failure.message());
  if (auto const split = message.find('\n'); split != std::string::npos) {
    message.replace(split, 1, ": ");
  }
  invocation.err_ << "error: " << message << '\n';
  return failure.code() == error_code::invalid ? exit_code::usage : exit_code::failure;
}

auto fail(context& invocation, std::string_view message) -> exit_code {
  invocation.err_ << "error: " << message << '\n';
  return exit_code::failure;
}

auto read_text(std::filesystem::path const& path) -> std::expected<std::string, std::string> {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return std::unexpected(std::format("cannot read {}", path.string()));
  }
  return std::string{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

// `name@version` or `name`.
auto parse_selector(std::string_view selector)
    -> std::expected<std::pair<std::string, std::optional<std::uint64_t>>, std::string> {
  auto const at = selector.rfind('@');
  if (at == std::string_view::npos) {
    return std::pair{std::string{selector}, std::optional<std::uint64_t>{}};
  }
  std::uint64_t version    = 0;
  auto const    digits     = selector.substr(at + 1);
  auto const [end, status] = std::from_chars(digits.data(), digits.data() + digits.size(), version);
  if (status != std::errc{} || end != digits.data() + digits.size() || version == 0) {
    return std::unexpected(std::format("'{}' is not name@version", selector));
  }
  return std::pair{std::string{selector.substr(0, at)}, std::optional{version}};
}

// Runs the scheduler until @p run_id settles or is blocked, then stops it.
auto drive(runtime::runtime& host, context& invocation, std::string_view run_id, std::chrono::milliseconds timeout) -> exit_code {
  if (auto recovered = host.recover(); !recovered) {
    return fail(invocation, recovered.error());
  }
  auto waited = host.run_until_settled(run_id, timeout);
  if (!waited) {
    return fail(invocation, waited.error());
  }
  switch (waited->outcome_) {
  case scheduler::wait_outcome::settled:
    print_run(invocation, *waited->run_);
    return run_exit(waited->run_->status_);
  case scheduler::wait_outcome::blocked:
    print_run(invocation, *waited->run_);
    invocation.err_ << "blocked: " << waited->reason_ << '\n';
    return exit_code::run_waiting;
  default:
    return fail(invocation, std::format("workflow run {} did not settle in time", run_id));
  }
}

auto wait_timeout(cli::arguments const& args) -> std::chrono::milliseconds {
  auto const   text    = args.value("timeout").value_or("600");
  std::int64_t seconds = 600;
  std::from_chars(text.data(), text.data() + text.size(), seconds);
  return std::chrono::seconds{std::max<std::int64_t>(seconds, 1)};
}

auto event_json(json::writer& out, store::workflow_event const& event) -> void {
  out.begin_object().key("sequence").value(event.sequence_).key("type").value(event.event_type_).key("id").value(event.id_);
  out.key("command_key");
  if (event.command_key_) {
    out.value(*event.command_key_);
  } else {
    out.null();
  }
  out.key("activity_id");
  if (event.activity_id_) {
    out.value(*event.activity_id_);
  } else {
    out.null();
  }
  out.key("at").value(timestamp_text(event.created_at_));
  out.key("payload");
  embed(out, event.payload_json_);
  out.end_object();
}

auto open_runtime(context& invocation) -> std::expected<runtime::runtime, runtime::error> {
  return runtime::runtime::open(invocation.options_);
}

} // namespace centurion::engine::cmd::centurion_workflow::handlers
