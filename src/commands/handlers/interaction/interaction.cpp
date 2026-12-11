/// @file
/// @brief Implements the `interaction` command family.
module centurion.engine.commands.handlers.interaction;

import std;
import centurion.engine.commands.context;
import centurion.engine.commands.handlers.shared;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.store;

namespace centurion::engine::commands::handlers {

namespace {

auto type_name(store::interaction_type type) -> std::string_view {
  switch (type) {
  case store::interaction_type::question:
    return "question";
  case store::interaction_type::approval:
    return "approval";
  case store::interaction_type::choice:
    return "choice";
  }
  return "unknown";
}

auto status_of(std::string_view name) -> std::optional<store::interaction_status> {
  if (name == "pending")
    return store::interaction_status::pending;
  if (name == "answered")
    return store::interaction_status::answered;
  if (name == "expired")
    return store::interaction_status::expired;
  if (name == "cancelled")
    return store::interaction_status::cancelled;
  return std::nullopt;
}

// What an answer may be, for the human-readable listing.
auto answers(store::interaction_summary const& item) -> std::string {
  switch (item.type_) {
  case store::interaction_type::approval:
    return "approve | reject";
  case store::interaction_type::choice: {
    std::string joined;
    auto const  options = json::document::parse(item.options_json_.value_or("[]"));
    if (options) {
      if (auto const list = options->root().get_array()) {
        for (auto const option : *list) {
          if (auto const text = option.get<std::string_view>())
            joined += (joined.empty() ? "" : " | ") + std::string(*text);
        }
      }
    }
    return joined;
  }
  case store::interaction_type::question:
    return "any text";
  }
  return {};
}

// Lists the interactions of runs the principal owns, oldest first, reading every page.
auto interaction_list(cli::arguments const& args, context& invocation) -> exit_code {
  auto const status = status_of(args.value("status").value_or("pending"));
  if (!status) {
    invocation.err_ << "error: --status is pending, answered, expired or cancelled\n";
    return exit_code::usage;
  }
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  constexpr std::size_t                    page_size = 100;
  std::vector<store::interaction_summary>  found;
  std::optional<store::interaction_cursor> after;
  while (true) {
    auto page = host->interactions().page(store::interaction_page_request{.principal_   = invocation.principal_,
                                                                          .lineage_ref_ = args.value("lineage"),
                                                                          .status_      = *status,
                                                                          .after_       = after,
                                                                          .limit_       = page_size});
    if (!page) {
      return fail(invocation, page.error().message());
    }
    auto const full = page->size() == page_size;
    if (!page->empty()) {
      after = store::interaction_cursor{.requested_at_ = page->back().requested_at_, .id_ = page->back().id_};
    }
    std::ranges::move(*page, std::back_inserter(found));
    if (!full) {
      break;
    }
  }
  if (invocation.json_) {
    json::writer out;
    out.begin_array();
    for (auto const& item : found) {
      out.begin_object().key("id").value(item.id_).key("run_id").value(item.run_id_).key("type").value(type_name(item.type_));
      out.key("prompt").value(item.prompt_).key("options");
      embed(out, item.options_json_);
      out.key("response");
      embed(out, item.response_json_);
      out.key("requested_at").value(timestamp_text(item.requested_at_)).key("expires_at");
      if (item.expires_at_) {
        out.value(timestamp_text(*item.expires_at_));
      } else {
        out.null();
      }
      out.end_object();
    }
    out.end_array();
    invocation.out_ << out.finish().value_or("[]") << '\n';
    return exit_code::ok;
  }
  for (auto const& item : found) {
    invocation.out_ << std::format("{}  run {}  {}  asked {}{}\n", item.id_, item.run_id_, type_name(item.type_),
                                   timestamp_text(item.requested_at_),
                                   item.expires_at_ ? std::format("  expires {}", timestamp_text(*item.expires_at_)) : "");
    invocation.out_ << "  " << item.prompt_ << '\n';
    if (item.response_json_) {
      invocation.out_ << "  answer: " << *item.response_json_ << '\n';
    } else {
      invocation.out_ << "  answers: " << answers(item) << '\n';
    }
  }
  return exit_code::ok;
}

// Prints an answer as `interaction answer` does, in-process or through a daemon.
auto print_answer(context& invocation, std::string_view id, std::string_view run_id, std::string_view outcome, bool released)
    -> exit_code {
  if (invocation.json_) {
    json::writer out;
    out.begin_object()
        .key("id")
        .value(id)
        .key("run_id")
        .value(run_id)
        .key("outcome")
        .value(outcome)
        .key("released")
        .value(released)
        .end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return exit_code::ok;
  }
  invocation.out_ << std::format("{}  {}{}\n", id, outcome, released ? std::format("  run {} is runnable", run_id) : "");
  return exit_code::ok;
}

// `interaction.answer` through the daemon (ADR-0026): none when it goes ahead in-process.
auto answer_through_daemon(cli::arguments const& args, context& invocation, std::string_view response)
    -> std::optional<exit_code> {
  if (!through_daemon(invocation)) {
    return std::nullopt;
  }
  auto answer  = json::document::parse(response);
  auto request = json::writer{};
  request.begin_object()
      .key("interaction_id")
      .value(*args.value("interaction"))
      .key("answer")
      .value(answer->root())
      .key("request_key")
      .value(args.value("key").value_or(crypto::random_hex_token()))
      .end_object();
  auto sent = mutate_through_daemon(invocation, "interaction.answer", request.finish().value_or("{}"));
  if (!sent) {
    return sent.error();
  }
  if (!*sent) {
    return std::nullopt;
  }
  auto document = json::document::parse(**sent);
  if (!document) {
    return fail(invocation, "the daemon's interaction.answer result is not JSON");
  }
  auto const text = [&](std::string_view key) {
    return document->at_key(key).and_then([](json::value found) { return found.get<std::string>(); });
  };
  auto const flag = [&](std::string_view key) {
    return document->at_key(key).and_then([](json::value found) { return found.get<bool>(); }).value_or(false);
  };
  auto const id      = text("id");
  auto const run_id  = text("run_id");
  auto const outcome = text("outcome");
  if (!id || !run_id || !outcome) {
    return fail(invocation, "the daemon's interaction.answer result names no interaction");
  }
  return print_answer(invocation, *id, *run_id,
                      flag("replayed")         ? "replayed"
                      : *outcome == "achieved" ? "already answered"
                                               : "answered",
                      flag("released"));
}

// Answers one interaction: commits the answer and, when its run waits on it, makes the run runnable.
auto interaction_answer(cli::arguments const& args, context& invocation) -> exit_code {
  auto response = json::writer{}.value(std::string_view{*args.value("answer")}).finish();
  if (!response) {
    return fail(invocation, std::format("the answer cannot be encoded: {}", response.error().message()));
  }
  if (auto refused = refuse_lineage(invocation, args.value("lineage"))) {
    return *refused;
  }
  if (auto through = answer_through_daemon(args, invocation, *response)) {
    return *through;
  }
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto const id       = *args.value("interaction");
  auto const lineage  = args.value("lineage");
  auto const digest   = crypto::sha256_hex(*response);
  auto       answered = host->interactions().answer(store::interaction_answer_request{
      .lineage_ref_           = lineage,
      .interaction_id_        = id,
      .response_json_         = *response,
      .response_sha256_       = digest,
      .expected_run_sequence_ = std::nullopt,
      .event_id_              = host->new_identifier(),
      .correlation_id_        = id,
      .answered_at_           = runtime::utc_now(),
      .request_               = store::request_identity{.scope_            = invocation.principal_,
                                                        .key_              = args.value("key").value_or(host->new_identifier()),
                                                        .operation_digest_ = crypto::sha256_hex(
                                                            std::format("answer\n{}\n{}\n{}", id, lineage.value_or(""), digest))},
  });
  if (!answered) {
    auto const& failure = answered.error();
    invocation.err_ << "error: " << failure.message() << '\n';
    return failure.code() == store::error_code::invalid_data ? exit_code::usage : exit_code::failure;
  }
  auto const outcome = answered->replayed_ ? "replayed" : answered->achieved_state_ ? "already answered" : "answered";
  return print_answer(invocation, answered->value_.id_, answered->value_.run_id_, outcome, answered->released_);
}

} // namespace

auto add_interaction_commands(cli::application& application, runtime::runtime_options const& base,
                              global_defaults const& defaults) -> std::expected<void, std::string> {
  application.describe({"interaction"}, "list and answer the questions runs ask (workflow.interact)");
  auto const                lineage = cli::option_spec{.name_ = "lineage", .help_ = "lineage reference the caller acts through"};
  std::vector<cli::command> commands{
      {.path_    = {"interaction", "list"},
       .help_    = "list interactions of runs you own, oldest first",
       .options_ = {{.name_ = "status", .help_ = "pending, answered, expired or cancelled", .default_ = "pending"}, lineage},
       .handler_ = bind(base, defaults, interaction_list)},
      {.path_        = {"interaction", "answer"},
       .help_        = "answer an interaction; its run continues at the next scheduler pass",
       .positionals_ = {{.name_ = "interaction", .help_ = "interaction identifier"},
                        {.name_ = "answer", .help_ = "the answer: approve or reject, one of the choices, or any text"}},
       .options_     = {lineage, {.name_ = "key", .help_ = "idempotency key (default: a new one)"}},
       .handler_     = bind(base, defaults, interaction_answer)},
  };
  for (auto& added : commands) {
    if (auto registered = application.add(std::move(added)); !registered) {
      return registered;
    }
  }
  return {};
}

} // namespace centurion::engine::commands::handlers
