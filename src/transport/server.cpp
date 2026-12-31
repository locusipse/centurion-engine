/// @file
/// @brief The transport's server: the listener, the I/O thread, sessions, the read pool, and the operations: reads on
/// the pool, mutations posted to the runtime's scheduler thread.
module;

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

module centurion.engine.transport;

import std;
import centurion.engine.activity;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.notify;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.telemetry;
import centurion.engine.version;
import centurion.engine.wire;
import :hub;

namespace centurion::engine::transport {

namespace {

constexpr std::array operation_names{
    std::string_view{"bundle.list"},        std::string_view{"bundle.get"},       std::string_view{"run.start_bundle"},
    std::string_view{"run.start_script"},   std::string_view{"run.get"},          std::string_view{"run.list"},
    std::string_view{"run.follow"},         std::string_view{"run.pause"},        std::string_view{"run.resume"},
    std::string_view{"run.cancel"},         std::string_view{"run.signal"},       std::string_view{"interaction.list"},
    std::string_view{"interaction.answer"}, std::string_view{"activity.pending"}, std::string_view{"run.effects"},
    std::string_view{"daemon.status"},      std::string_view{"daemon.stop"},      std::string_view{"daemon.hold"},
    std::string_view{"daemon.release"},     std::string_view{"pool.list"},        std::string_view{"pool.acquire"},
    std::string_view{"pool.status"},        std::string_view{"pool.release"},
};

constexpr std::array read_operation_names{
    std::string_view{"bundle.list"},      std::string_view{"bundle.get"},  std::string_view{"run.get"},
    std::string_view{"run.list"},         std::string_view{"run.follow"},  std::string_view{"interaction.list"},
    std::string_view{"activity.pending"}, std::string_view{"run.effects"}, std::string_view{"daemon.status"},
    std::string_view{"pool.list"},
};

// The operations on pools of slots that a connection makes for itself.
constexpr std::array pool_request_names{
    std::string_view{"pool.acquire"},
    std::string_view{"pool.status"},
    std::string_view{"pool.release"},
};

// The daemon's own operations, answered on the I/O thread from its state, never from the store.
constexpr std::array daemon_operation_names{
    std::string_view{"daemon.status"},
    std::string_view{"daemon.stop"},
    std::string_view{"daemon.hold"},
    std::string_view{"daemon.release"},
};

// The engine's direct actions on a run, which a daemon may withhold from socket callers.
constexpr std::array direct_action_names{std::string_view{"interaction.answer"}, std::string_view{"run.signal"}};

// The worker operations, served when the daemon has remote contracts.
constexpr std::array worker_operation_names{
    std::string_view{"worker.register"},   std::string_view{"activity.claim"},    std::string_view{"activity.heartbeat"},
    std::string_view{"activity.evidence"}, std::string_view{"activity.complete"}, std::string_view{"activity.fail"},
};

// The prefixes the engine's own operations use, which no consumer operation may take.
constexpr std::array engine_prefixes{
    std::string_view{"bundle"}, std::string_view{"run"},    std::string_view{"interaction"}, std::string_view{"activity"},
    std::string_view{"worker"}, std::string_view{"daemon"}, std::string_view{"pool"},
};

// The longest consumer prefix, in bytes.
constexpr std::size_t max_consumer_prefix_bytes = 32;

// The longest an `activity.claim` waits, and the most attempts it takes at once.
constexpr std::uint64_t max_claim_wait_ms  = 30'000;
constexpr std::uint64_t max_claim_attempts = 64;

// The most pools one `pool.acquire` names.
constexpr std::size_t max_pools_per_request = 16;

// The longest request key a mutation accepts, in bytes.
constexpr std::size_t max_request_key_bytes = 128;
// Interactions read per page.
constexpr std::size_t interaction_page = 100;

constexpr std::array<std::uint32_t, 1> supported_protocols{wire::protocol_version};

// Events a follow job reads at most before it hands the batch back to the I/O thread.
constexpr std::size_t follow_batch = 256;
// The largest page `run.list` returns.
constexpr std::uint64_t max_list_limit = 1000;

// ---------------------------------------------------------------------------
// JSON for store values

auto timestamp_text(store::timestamp value) -> std::string {
  return std::format("{:%FT%T}Z", value);
}

auto run_status_name(store::run_status status) -> std::string_view {
  using enum store::run_status;
  switch (status) {
  case pending:
    return "pending";
  case runnable:
    return "runnable";
  case running:
    return "running";
  case waiting_activity:
    return "waiting_activity";
  case waiting_retry:
    return "waiting_retry";
  case waiting_user:
    return "waiting_user";
  case paused:
    return "paused";
  case suspended:
    return "suspended";
  case completed:
    return "completed";
  case failed:
    return "failed";
  case cancelled:
    return "cancelled";
  case nondeterministic:
    return "nondeterministic";
  case waiting_children:
    return "waiting_children";
  case waiting_timer:
    return "waiting_timer";
  case waiting_signal:
    return "waiting_signal";
  }
  return "unknown";
}

auto parse_run_status(std::string_view name) -> std::optional<store::run_status> {
  for (auto status = 0; status <= static_cast<int>(store::run_status::waiting_signal); ++status) {
    if (run_status_name(static_cast<store::run_status>(status)) == name) {
      return static_cast<store::run_status>(status);
    }
  }
  return std::nullopt;
}

// Writes JSON text as a value; text that isn't JSON (never expected from the store) is written as a string.
auto embed(json::writer& out, std::optional<std::string> const& text) -> void {
  if (!text) {
    out.null();
    return;
  }
  if (auto document = json::document::parse(*text)) {
    out.value(document->root());
  } else {
    out.value(std::string_view{*text});
  }
}

auto optional_text(json::writer& out, std::optional<std::string> const& text) -> void {
  if (text) {
    out.value(std::string_view{*text});
  } else {
    out.null();
  }
}

auto write_run(json::writer& out, store::workflow_run const& run) -> void {
  out.begin_object();
  out.key("id").value(run.id_);
  out.key("definition_id").value(run.definition_id_);
  out.key("root_run_id").value(run.root_run_id_);
  out.key("parent_run_id");
  optional_text(out, run.parent_run_id_);
  out.key("status").value(run_status_name(run.status_));
  out.key("last_event_sequence").value(run.last_event_sequence_);
  out.key("input");
  embed(out, run.input_json_);
  out.key("result");
  embed(out, run.result_json_);
  out.key("error");
  embed(out, run.error_json_);
  out.key("created_at").value(timestamp_text(run.created_at_));
  out.key("updated_at").value(timestamp_text(run.updated_at_));
  out.end_object();
}

auto write_event(json::writer& out, store::workflow_event const& event) -> void {
  out.begin_object();
  out.key("sequence").value(event.sequence_);
  out.key("id").value(event.id_);
  out.key("type").value(event.event_type_);
  out.key("command_key");
  optional_text(out, event.command_key_);
  out.key("activity_id");
  optional_text(out, event.activity_id_);
  out.key("interaction_id");
  optional_text(out, event.interaction_id_);
  out.key("causation_event_id");
  optional_text(out, event.causation_event_id_);
  out.key("correlation_id").value(event.correlation_id_);
  out.key("payload");
  embed(out, event.payload_json_);
  out.key("created_at").value(timestamp_text(event.created_at_));
  out.end_object();
}

auto write_groups(json::writer& out, std::vector<store::pending_activity_group> const& groups, detail::hub const* workers)
    -> void {
  out.begin_array();
  for (auto const& group : groups) {
    out.begin_object();
    out.key("type").value(group.activity_type_);
    out.key("effect").value(store::activity_effect_name(group.effect_));
    out.key("contract_id");
    optional_text(out, group.contract_id_);
    out.key("served").value(group.served_);
    // A remote contract is served while a worker has asked for work.
    out.key("served_by");
    if (group.served_) {
      out.value(workers != nullptr && workers->knows(group.activity_type_) ? "worker" : "in_process");
    } else {
      out.null();
    }
    out.key("activities").value(static_cast<std::uint64_t>(group.activities_));
    out.key("runs").value(static_cast<std::uint64_t>(group.runs_));
    out.key("oldest_created_at").value(timestamp_text(group.oldest_created_at_));
    out.end_object();
  }
  out.end_array();
}

auto finished(json::writer& out) -> std::string {
  return out.finish().value_or("null");
}

// ---------------------------------------------------------------------------
// operation arguments

using failure = wire::failure;

auto invalid(std::string message) -> failure {
  return failure{.code_ = wire::status::invalid, .message_ = std::move(message), .details_json_ = "{}"};
}

auto not_found_message(std::string message) -> failure {
  return failure{.code_ = wire::status::not_found, .message_ = std::move(message), .details_json_ = "{}"};
}

auto not_found(std::string_view what) -> failure {
  return failure{.code_ = wire::status::not_found, .message_ = std::format("{} does not exist", what), .details_json_ = "{}"};
}

auto internal(std::string_view message) -> failure {
  return failure{.code_ = wire::status::internal, .message_ = std::string{message}, .details_json_ = "{}"};
}

// A request's args, parsed, with the names an operation accepts. Unknown names are refused (protocol.md, "Evolution").
class arguments {
  json::document _document;

  explicit arguments(json::document document) : _document(std::move(document)) {
  }

public:
  static auto parse(std::string_view text, std::initializer_list<std::string_view> accepted)
      -> std::expected<arguments, failure> {
    auto document = json::document::parse(text);
    if (!document) {
      return std::unexpected(invalid("args are not JSON"));
    }
    auto members = document->root().get_object();
    if (!members) {
      return std::unexpected(invalid("args are not an object"));
    }
    for (auto const& member : *members) {
      if (!std::ranges::contains(accepted, member.key_)) {
        return std::unexpected(invalid(std::format("unknown arg \"{}\"", member.key_)));
      }
    }
    return arguments{std::move(*document)};
  }

  [[nodiscard]] auto text(std::string_view name, bool required) const -> std::expected<std::optional<std::string>, failure> {
    auto found = _document.at_key(name);
    if (!found || found->type() == json::value_type::null) {
      if (required) {
        return std::unexpected(invalid(std::format("missing arg \"{}\"", name)));
      }
      return std::optional<std::string>{};
    }
    auto value = found->get<std::string>();
    if (!value || value->empty()) {
      return std::unexpected(invalid(std::format("arg \"{}\" is not a non-empty string", name)));
    }
    return std::optional{std::move(*value)};
  }

  [[nodiscard]] auto number(std::string_view name, std::uint64_t fallback) const -> std::expected<std::uint64_t, failure> {
    auto found = _document.at_key(name);
    if (!found) {
      return fallback;
    }
    auto value = found->get<std::uint64_t>();
    if (!value) {
      return std::unexpected(invalid(std::format("arg \"{}\" is not an unsigned integer", name)));
    }
    return *value;
  }

  // A JSON value, as compact text; @p fallback when absent.
  [[nodiscard]] auto value(std::string_view name, std::string_view fallback) const -> std::expected<std::string, failure> {
    auto found = _document.at_key(name);
    if (!found) {
      return std::string{fallback};
    }
    auto text = json::minify(*found);
    if (!text) {
      return std::unexpected(invalid(std::format("arg \"{}\" cannot be encoded", name)));
    }
    return std::move(*text);
  }

  // The mutation's `request_key`: required, 1 to 128 bytes.
  [[nodiscard]] auto request_key() const -> std::expected<std::string, failure> {
    auto key = text("request_key", true);
    if (!key) {
      return std::unexpected(key.error());
    }
    if ((*key)->size() > max_request_key_bytes) {
      return std::unexpected(invalid(std::format("arg \"request_key\" is longer than {} bytes", max_request_key_bytes)));
    }
    return std::move(**key);
  }

  [[nodiscard]] auto has(std::string_view name) const -> bool {
    auto found = _document.at_key(name);
    return found && found->type() != json::value_type::null;
  }

  [[nodiscard]] auto flag(std::string_view name, bool fallback) const -> std::expected<bool, failure> {
    auto found = _document.at_key(name);
    if (!found) {
      return fallback;
    }
    auto value = found->get<bool>();
    if (!value) {
      return std::unexpected(invalid(std::format("arg \"{}\" is not a boolean", name)));
    }
    return *value;
  }
};

// ---------------------------------------------------------------------------
// the read side: one connection per pool thread

struct reader {
  store::database               database_;
  store::workflow_repository    workflows_;
  store::activity_repository    activities_;
  store::interaction_repository interactions_;
  store::bundle_repository      bundles_;
  store::effect_repository      effects_;
  store::pool_repository        pools_;
  runtime::runtime*             host_;
  detail::hub const*            workers_;

  reader(store::database opened, runtime::runtime* host, detail::hub const* workers)
      : database_(std::move(opened)), workflows_(database_), activities_(database_), interactions_(database_),
        bundles_(database_), effects_(database_), pools_(database_), host_(host), workers_(workers) {
  }
  reader(reader const&)                    = delete;
  auto operator=(reader const&) -> reader& = delete;
};

// The store's refusals of a request for slots.
auto pool_failure(store::error const& failed) -> failure {
  if (failed.code() == store::error_code::not_found) {
    return not_found_message(std::string{failed.message()});
  }
  if (failed.code() == store::error_code::invalid_data) {
    return invalid(std::string{failed.message()});
  }
  return internal(failed.message());
}

auto pool_request_answer(std::string_view request_id, store::pool_request_state state) -> std::expected<std::string, failure> {
  auto out = json::writer{};
  out.begin_object().key("request_id").value(request_id);
  out.key("state").value(state == store::pool_request_state::held ? "held" : "waiting").end_object();
  return finished(out);
}

auto pool_list(reader& from, std::string_view, std::string_view args_json) -> std::expected<std::string, failure> {
  if (auto args = arguments::parse(args_json, {}); !args) {
    return std::unexpected(args.error());
  }
  auto pools = from.pools_.list(runtime::utc_now());
  if (!pools) {
    return std::unexpected(internal(pools.error().message()));
  }
  auto       out   = json::writer{};
  auto const entry = [&out](store::pool_entry const& held) {
    out.begin_object();
    for (auto const& [name, value] :
         {std::pair{"run_id", &held.run_id_}, std::pair{"activity_id", &held.activity_id_}, std::pair{"label", &held.label_}}) {
      if (*value) {
        out.key(name).value(**value);
      }
    }
    out.key("slots").value(std::uint64_t{held.slots_}).key("since").value(timestamp_text(held.since_));
    out.key("waited_ms").value(static_cast<std::uint64_t>(held.waited_.count()));
    out.key("waits_for_slot").value(held.waits_for_slot_).end_object();
  };
  out.begin_object().key("pools").begin_array();
  for (auto const& pool : *pools) {
    out.begin_object().key("name").value(pool.name_);
    out.key("capacity").value(std::uint64_t{pool.capacity_}).key("held").value(std::uint64_t{pool.held_});
    out.key("holders").begin_array();
    std::ranges::for_each(pool.holders_, entry);
    out.end_array().key("waiters").begin_array();
    std::ranges::for_each(pool.waiters_, entry);
    out.end_array().end_object();
  }
  out.end_array().end_object();
  return finished(out);
}

// The run, when @p principal owns it; otherwise `not_found`, the same answer as for a run that doesn't exist.
auto owned_run_in(store::workflow_repository& workflows, std::string_view principal, std::string_view run_id)
    -> std::expected<store::workflow_run, failure> {
  auto run = workflows.run(run_id);
  if (!run) {
    return std::unexpected(internal(run.error().message()));
  }
  if (!*run) {
    return std::unexpected(not_found("workflow run"));
  }
  auto owners = workflows.run_principals(run_id);
  if (!owners) {
    return std::unexpected(internal(owners.error().message()));
  }
  if (!std::ranges::contains(*owners, principal)) {
    return std::unexpected(not_found("workflow run"));
  }
  return std::move(**run);
}

auto owned_run(reader& from, std::string_view principal, std::string_view run_id) -> std::expected<store::workflow_run, failure> {
  return owned_run_in(from.workflows_, principal, run_id);
}

auto interaction_type_name(store::interaction_type type) -> std::string_view {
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

auto write_interaction(json::writer& out, store::interaction_summary const& item) -> void {
  out.begin_object().key("id").value(item.id_).key("run_id").value(item.run_id_);
  out.key("type").value(interaction_type_name(item.type_)).key("prompt").value(item.prompt_).key("options");
  embed(out, item.options_json_);
  out.key("requested_at").value(timestamp_text(item.requested_at_)).key("expires_at");
  if (item.expires_at_) {
    out.value(timestamp_text(*item.expires_at_));
  } else {
    out.null();
  }
  out.key("held_start").value(item.held_start_);
  out.end_object();
}

// The pending interactions of the runs @p principal owns, oldest first; with @p run_id, only that run's.
auto pending_interactions(reader& from, std::string_view principal, std::optional<std::string_view> run_id)
    -> std::expected<std::vector<store::interaction_summary>, failure> {
  auto found = std::vector<store::interaction_summary>{};
  auto after = std::optional<store::interaction_cursor>{};
  while (true) {
    auto page = from.interactions_.page(store::interaction_page_request{.principal_   = std::string{principal},
                                                                        .lineage_ref_ = std::nullopt,
                                                                        .status_      = store::interaction_status::pending,
                                                                        .after_       = after,
                                                                        .limit_       = interaction_page});
    if (!page) {
      return std::unexpected(internal(page.error().message()));
    }
    auto const full = page->size() == interaction_page;
    if (!page->empty()) {
      after = store::interaction_cursor{.requested_at_ = page->back().requested_at_, .id_ = page->back().id_};
    }
    for (auto& item : *page) {
      if (!run_id || item.run_id_ == *run_id) {
        found.push_back(std::move(item));
      }
    }
    if (!full) {
      return found;
    }
  }
}

auto run_get(reader& from, std::string_view principal, std::string_view args_json) -> std::expected<std::string, failure> {
  auto args = arguments::parse(args_json, {"run_id"});
  if (!args) {
    return std::unexpected(args.error());
  }
  auto run_id = args->text("run_id", true);
  if (!run_id) {
    return std::unexpected(run_id.error());
  }
  auto run = owned_run(from, principal, **run_id);
  if (!run) {
    return std::unexpected(run.error());
  }
  // What is served changes as workers ask for work, so it is read now.
  auto const served = from.host_->served();
  auto       groups = from.activities_.pending_activities(served.activities_, served.contracts_, run->id_);
  if (!groups) {
    return std::unexpected(internal(groups.error().message()));
  }
  auto interactions = pending_interactions(from, principal, run->id_);
  if (!interactions) {
    return std::unexpected(interactions.error());
  }
  auto out = json::writer{};
  out.begin_object().key("run");
  write_run(out, *run);
  out.key("activities");
  write_groups(out, *groups, from.workers_);
  out.key("interactions").begin_array();
  for (auto const& item : *interactions) {
    write_interaction(out, item);
  }
  out.end_array().end_object();
  return finished(out);
}

// A run's capability calls, under the same authorization as `run.get`.
auto run_effects(reader& from, std::string_view principal, std::string_view args_json) -> std::expected<std::string, failure> {
  auto args = arguments::parse(args_json, {"run_id", "activity_id"});
  if (!args) {
    return std::unexpected(args.error());
  }
  auto run_id   = args->text("run_id", true);
  auto activity = args->text("activity_id", false);
  if (!run_id) {
    return std::unexpected(run_id.error());
  }
  if (!activity) {
    return std::unexpected(activity.error());
  }
  auto run = owned_run(from, principal, **run_id);
  if (!run) {
    return std::unexpected(run.error());
  }
  auto calls = from.effects_.calls(run->id_, *activity ? std::optional<std::string_view>{**activity} : std::nullopt);
  if (!calls) {
    return std::unexpected(internal(calls.error().message()));
  }
  return std::format(R"({{"calls":{}}})", runtime::effects_json(*calls));
}

auto interaction_list(reader& from, std::string_view principal, std::string_view args_json)
    -> std::expected<std::string, failure> {
  auto args = arguments::parse(args_json, {"run_id"});
  if (!args) {
    return std::unexpected(args.error());
  }
  auto run_id = args->text("run_id", false);
  if (!run_id) {
    return std::unexpected(run_id.error());
  }
  if (*run_id) {
    if (auto owned = owned_run(from, principal, **run_id); !owned) {
      return std::unexpected(owned.error());
    }
  }
  auto found = pending_interactions(from, principal, *run_id ? std::optional<std::string_view>{**run_id} : std::nullopt);
  if (!found) {
    return std::unexpected(found.error());
  }
  auto out = json::writer{};
  out.begin_object().key("interactions").begin_array();
  for (auto const& item : *found) {
    write_interaction(out, item);
  }
  out.end_array().end_object();
  return finished(out);
}

// A bundle's content digest, or null when it cannot be known.
auto write_content_sha256(json::writer& out, store::workflow_definition const& definition, std::string_view manifest_json)
    -> void {
  auto const digest = runtime::installed_content_sha256(definition, manifest_json);
  out.key("content_sha256");
  if (digest.empty()) {
    out.null();
  } else {
    out.value(std::string_view{digest});
  }
}

auto bundle_list(reader& from, std::string_view principal, std::string_view args_json) -> std::expected<std::string, failure> {
  if (auto args = arguments::parse(args_json, {}); !args) {
    return std::unexpected(args.error());
  }
  constexpr std::size_t page_size = 101;
  auto                  out       = json::writer{};
  auto                  cursor    = std::optional<std::string>{};
  out.begin_object().key("bundles").begin_array();
  while (true) {
    auto page = from.bundles_.authorized_bundles(principal, cursor, page_size);
    if (!page) {
      return std::unexpected(internal(page.error().message()));
    }
    for (auto const& entry : *page) {
      out.begin_object().key("name").value(entry.bundle_.identity_.name_).key("version").value(entry.bundle_.identity_.version_);
      out.key("definition_id").value(entry.bundle_.definition_id_);
      out.key("published").value(entry.state_ == store::bundle_admission_state::published).key("input_contract");
      embed(out, entry.bundle_.identity_.input_contract_json_);
      auto definition = from.workflows_.definition(entry.bundle_.definition_id_);
      if (!definition || !*definition) {
        return std::unexpected(internal("missing bundle definition"));
      }
      write_content_sha256(out, **definition, entry.bundle_.identity_.manifest_json_);
      auto purpose = std::optional<std::string>{};
      if (auto const manifest = json::document::parse(entry.bundle_.identity_.manifest_json_)) {
        if (auto const text = manifest->at_key("purpose").and_then([](json::value v) { return v.get<std::string_view>(); })) {
          purpose = std::string{*text};
        }
      }
      out.key("purpose");
      if (purpose) {
        out.value(std::string_view{*purpose});
      } else {
        out.null();
      }
      out.end_object();
    }
    if (page->size() < page_size) {
      break;
    }
    cursor = page->back().bundle_.id_;
  }
  out.end_array().end_object();
  return finished(out);
}

auto bundle_get(reader& from, std::string_view principal, std::string_view args_json) -> std::expected<std::string, failure> {
  auto args = arguments::parse(args_json, {"name", "version", "module"});
  if (!args)
    return std::unexpected(args.error());
  auto name    = args->text("name", true);
  auto version = args->number("version", 0);
  auto module  = args->text("module", false);
  if (!name || !version || !module)
    return std::unexpected(!name ? name.error() : !version ? version.error() : module.error());
  if (*version == 0)
    return std::unexpected(invalid("version must be positive"));
  auto bundle = from.bundles_.find(**name, *version);
  if (!bundle)
    return std::unexpected(internal(bundle.error().message()));
  if (!*bundle || !std::ranges::contains((**bundle).identity_.authorized_principals_, principal))
    return std::unexpected(not_found("bundle"));
  auto state = from.bundles_.admission_state((**bundle).id_);
  if (!state)
    return std::unexpected(internal(state.error().message()));
  if (!*state || **state == store::bundle_admission_state::retired)
    return std::unexpected(not_found("bundle"));
  auto result = from.workflows_.definition((**bundle).definition_id_);
  if (!result)
    return std::unexpected(internal(result.error().message()));
  if (!*result)
    return std::unexpected(internal("missing bundle definition"));
  auto const& def    = **result;
  auto        source = std::string_view{def.source_};
  auto        digest = std::string_view{def.source_sha256_};
  if (*module) {
    auto it = std::ranges::find(def.modules_, **module, &store::definition_module::name_);
    if (it == def.modules_.end())
      return std::unexpected(not_found("module"));
    source = it->source_;
    digest = it->source_sha256_;
  }
  auto out = json::writer{};
  out.begin_object().key("name").value(**name).key("version").value(*version);
  out.key("published").value(**state == store::bundle_admission_state::published);
  out.key("definition_id")
      .value(def.id_)
      .key("engine_version")
      .value(def.engine_version_)
      .key("lua_version")
      .value(def.lua_version_);
  write_content_sha256(out, def, (**bundle).identity_.manifest_json_);
  out.key("input_contract");
  embed(out, (**bundle).identity_.input_contract_json_);
  out.key("manifest");
  if ((**bundle).identity_.manifest_json_.empty()) {
    out.null();
  } else {
    embed(out, (**bundle).identity_.manifest_json_);
  }
  out.key("source").value(source).key("sha256").value(digest).key("modules").begin_array();
  for (auto const& item : def.modules_)
    out.value(item.name_);
  out.end_array().end_object();
  return finished(out);
}

auto run_list(reader& from, std::string_view principal, std::string_view args_json) -> std::expected<std::string, failure> {
  auto args = arguments::parse(args_json, {"status", "after", "limit"});
  if (!args) {
    return std::unexpected(args.error());
  }
  auto status = args->text("status", false);
  auto after  = args->text("after", false);
  auto limit  = args->number("limit", 100);
  if (!status || !after || !limit) {
    return std::unexpected(!status ? status.error() : !after ? after.error() : limit.error());
  }
  if (*limit == 0 || *limit > max_list_limit) {
    return std::unexpected(invalid(std::format("arg \"limit\" must be from 1 through {}", max_list_limit)));
  }
  auto filter = store::run_filter{};
  if (*status && **status == "live") {
    filter.live_only_ = true;
  } else if (*status && **status != "all") {
    filter.status_ = parse_run_status(**status);
    if (!filter.status_) {
      return std::unexpected(invalid(std::format("arg \"status\" is not live, all or a run status: \"{}\"", **status)));
    }
  }
  if (*after) {
    // A cursor names a run the principal owns; anything else is as unknown as a run that doesn't exist.
    if (auto owned = owned_run(from, principal, **after); !owned) {
      return std::unexpected(owned.error().code_ == wire::status::not_found ? invalid("arg \"after\" is not a run in this list")
                                                                            : owned.error());
    }
  }
  auto runs = from.workflows_.owned_runs_page(principal, filter, *after, static_cast<std::size_t>(*limit));
  if (!runs) {
    return std::unexpected(internal(runs.error().message()));
  }
  auto out = json::writer{};
  out.begin_object().key("runs").begin_array();
  for (auto const& run : *runs) {
    write_run(out, run);
  }
  out.end_array().key("next");
  if (runs->size() == *limit) {
    out.value(runs->back().id_);
  } else {
    out.null();
  }
  out.end_object();
  return finished(out);
}

auto activity_pending(reader& from, std::string_view principal, std::string_view args_json)
    -> std::expected<std::string, failure> {
  auto args = arguments::parse(args_json, {"run_id"});
  if (!args) {
    return std::unexpected(args.error());
  }
  auto run_id = args->text("run_id", false);
  if (!run_id) {
    return std::unexpected(run_id.error());
  }
  if (*run_id) {
    if (auto owned = owned_run(from, principal, **run_id); !owned) {
      return std::unexpected(owned.error());
    }
  }
  auto const served = from.host_->served();
  auto       groups = from.activities_.pending_activities(served.activities_, served.contracts_, *run_id);
  if (!groups) {
    return std::unexpected(internal(groups.error().message()));
  }
  auto out = json::writer{};
  out.begin_object().key("groups");
  write_groups(out, *groups, from.workers_);
  out.end_object();
  return finished(out);
}

// ---------------------------------------------------------------------------
// following

// ---------------------------------------------------------------------------
// mutations: run on the scheduler's thread, on the runtime's connection (`runtime::post`)

auto from_runtime(runtime::error const& failed) -> failure {
  auto const message = std::string{failed.message()};
  switch (failed.code()) {
  case runtime::error_code::not_found:
    return not_found_message(message);
  case runtime::error_code::invalid:
    return invalid(message);
  case runtime::error_code::conflict:
    return failure{.code_ = wire::status::conflict, .message_ = message, .details_json_ = "{}"};
  case runtime::error_code::refused: {
    // A durable refusal: "<code>\n<message>", replayed the same on a retry.
    auto const split  = message.find('\n');
    auto const code   = message.substr(0, split);
    auto const reason = split == std::string::npos ? message : message.substr(split + 1);
    if (code == "not_found") {
      return not_found_message(reason);
    }
    if (code == "resource_exhausted") {
      return failure{.code_ = wire::status::resource_exhausted, .message_ = reason, .details_json_ = "{}"};
    }
    auto refusal = invalid(reason);
    if (code == "manifest_form" || code == "slot_not_accepted" || code == "bundle_activities_refused") {
      refusal.details_json_ = std::format(R"({{"reason":"{}"}})", code);
    }
    return refusal;
  }
  default:
    return internal(message);
  }
}

auto from_store(store::error const& failed) -> failure {
  auto const message = std::string{failed.message()};
  switch (failed.code()) {
  case store::error_code::not_found:
    return not_found_message(message);
  case store::error_code::conflict:
  case store::error_code::invalid_state:
  case store::error_code::already_exists:
    // The question of a held start takes no ordinary answer: the client is told which refusal this is.
    if (auto const prefix = std::string_view{"held_start\n"}; message.starts_with(prefix)) {
      return failure{.code_         = wire::status::conflict,
                     .message_      = message.substr(prefix.size()),
                     .details_json_ = R"({"reason":"held_start"})"};
    }
    return failure{.code_ = wire::status::conflict, .message_ = message, .details_json_ = "{}"};
  case store::error_code::invalid_data:
    return invalid(message);
  default:
    return internal(message);
  }
}

// A start's optional `budget`: an object of `input_bytes`, `result_bytes`, `evidence_bytes`, `activity_concurrency`,
// `attempt_ceiling`, `run_deadline_ms` and `effect_log_bytes`, each an unsigned integer.
auto parse_budget(std::string_view text) -> std::expected<runtime::run_budget, failure> {
  auto budget = runtime::run_budget{};
  if (text == "null") {
    return budget;
  }
  auto document = json::document::parse(text);
  if (!document) {
    return std::unexpected(invalid("arg \"budget\" is not an object"));
  }
  auto members = document->root().get_object();
  if (!members) {
    return std::unexpected(invalid("arg \"budget\" is not an object"));
  }
  for (auto const& member : *members) {
    auto number = member.value_.get<std::uint64_t>();
    if (!number) {
      return std::unexpected(invalid(std::format("budget \"{}\" is not an unsigned integer", member.key_)));
    }
    if (member.key_ == "input_bytes") {
      budget.input_bytes_ = *number;
    } else if (member.key_ == "result_bytes") {
      budget.result_bytes_ = *number;
    } else if (member.key_ == "evidence_bytes") {
      budget.evidence_bytes_ = *number;
    } else if (member.key_ == "activity_concurrency") {
      budget.activity_concurrency_ = *number;
    } else if (member.key_ == "attempt_ceiling") {
      budget.attempt_ceiling_ = *number;
    } else if (member.key_ == "run_deadline_ms") {
      budget.run_deadline_ = std::chrono::milliseconds{*number};
    } else if (member.key_ == "effect_log_bytes") {
      budget.effect_log_bytes_ = *number;
    } else {
      return std::unexpected(invalid(std::format("unknown budget \"{}\"", member.key_)));
    }
  }
  return budget;
}

// A start's optional `effects`: what the run records of its capability calls.
auto start_effects(arguments const& args) -> std::expected<runtime::run_effects, failure> {
  auto text = args.value("effects", "{}");
  if (!text) {
    return std::unexpected(text.error());
  }
  auto effects = runtime::parse_effects_json(*text);
  if (!effects) {
    return std::unexpected(invalid(std::string{effects.error().message()}));
  }
  return *effects;
}

auto run_result(store::workflow_run const& run) -> std::expected<std::string, failure> {
  auto out = json::writer{};
  out.begin_object().key("run");
  write_run(out, run);
  out.end_object();
  return finished(out);
}

// The code a start gives for its bundle's slots: an object from slot name to `{"source": …}`.
auto start_slots(arguments const& args) -> std::expected<std::vector<runtime::slot_code>, failure> {
  auto const refused = [] { return std::unexpected(invalid("slots is an object from slot name to {\"source\": string}")); };
  auto       text    = args.value("slots", "{}");
  if (!text) {
    return std::unexpected(text.error());
  }
  auto const document = json::document::parse(*text);
  if (!document) {
    return refused();
  }
  auto const members = document->root().get_object();
  if (!members) {
    return refused();
  }
  auto slots = std::vector<runtime::slot_code>{};
  for (auto const [name, value] : *members) {
    auto const fields = value.get_object();
    auto const source = value.at_key("source").and_then([](json::value v) { return v.get<std::string_view>(); });
    if (!fields || !source) {
      return refused();
    }
    for (auto const [key, ignored] : *fields) {
      static_cast<void>(ignored);
      if (key != "source") {
        return refused();
      }
    }
    slots.push_back({.name_ = std::string{name}, .source_ = std::string{*source}});
  }
  return slots;
}

auto start_bundle(runtime::runtime& host, std::string_view principal, std::string_view args_json)
    -> std::expected<std::string, failure> {
  auto args =
      arguments::parse(args_json, {"bundle", "version", "input", "request_key", "budget", "auto_resume", "effects", "slots"});
  if (!args) {
    return std::unexpected(args.error());
  }
  auto name        = args->text("bundle", true);
  auto key         = args->request_key();
  auto input       = args->value("input", "{}");
  auto budget_text = args->value("budget", "null");
  auto resume      = args->flag("auto_resume", true);
  auto version     = args->number("version", 0);
  for (auto const* failed :
       {name ? nullptr : &name.error(), key ? nullptr : &key.error(), input ? nullptr : &input.error(),
        budget_text ? nullptr : &budget_text.error(), resume ? nullptr : &resume.error(), version ? nullptr : &version.error()}) {
    if (failed != nullptr) {
      return std::unexpected(*failed);
    }
  }
  auto budget = parse_budget(*budget_text);
  if (!budget) {
    return std::unexpected(budget.error());
  }
  auto effects = start_effects(*args);
  if (!effects) {
    return std::unexpected(effects.error());
  }
  auto slots = start_slots(*args);
  if (!slots) {
    return std::unexpected(slots.error());
  }
  auto run =
      runtime::start_bundle_run(host, runtime::bundle_start{.name_       = **name,
                                                            .version_    = *version == 0 ? std::nullopt : std::optional{*version},
                                                            .input_json_ = *input,
                                                            .principal_  = std::string{principal},
                                                            .request_key_ = *key,
                                                            .auto_resume_ = *resume,
                                                            .budget_      = *budget,
                                                            .effects_     = *effects,
                                                            .slots_       = std::move(*slots)});
  if (!run) {
    return std::unexpected(from_runtime(run.error()));
  }
  return run_result(*run);
}

auto start_script(runtime::runtime& host, std::string_view principal, std::string_view args_json)
    -> std::expected<std::string, failure> {
  auto args = arguments::parse(args_json, {"name", "source", "engine_version", "input", "request_key", "budget", "auto_resume",
                                           "modules", "grants", "effects"});
  if (!args) {
    return std::unexpected(args.error());
  }
  auto name        = args->text("name", true);
  auto source      = args->text("source", true);
  auto version     = args->text("engine_version", false);
  auto key         = args->request_key();
  auto input       = args->value("input", "{}");
  auto budget_text = args->value("budget", "null");
  auto resume      = args->flag("auto_resume", true);
  for (auto const* failed : {name ? nullptr : &name.error(), source ? nullptr : &source.error(),
                             version ? nullptr : &version.error(), key ? nullptr : &key.error(), input ? nullptr : &input.error(),
                             budget_text ? nullptr : &budget_text.error(), resume ? nullptr : &resume.error()}) {
    if (failed != nullptr) {
      return std::unexpected(*failed);
    }
  }
  auto budget = parse_budget(*budget_text);
  if (!budget) {
    return std::unexpected(budget.error());
  }
  // `modules` maps each module's name to its source.
  auto modules      = std::vector<store::definition_module>{};
  auto modules_text = args->value("modules", "{}");
  if (!modules_text) {
    return std::unexpected(modules_text.error());
  }
  auto modules_document = json::document::parse(*modules_text);
  if (!modules_document) {
    return std::unexpected(invalid("modules is an object of module names to Lua sources"));
  }
  auto members = modules_document->root().get_object();
  if (!members) {
    return std::unexpected(invalid("modules is an object of module names to Lua sources"));
  }
  for (auto const& member : *members) {
    auto text = member.value_.get<std::string>();
    if (!text) {
      return std::unexpected(invalid("modules is an object of module names to Lua sources"));
    }
    modules.push_back(store::definition_module{
        .name_ = std::string{member.key_}, .source_sha256_ = crypto::sha256_hex(*text), .source_ = std::move(*text)});
  }
  // The run's grants, in the manifest's shape.
  auto grants_text = args->value("grants", "[]");
  if (!grants_text) {
    return std::unexpected(grants_text.error());
  }
  auto grants = runtime::parse_grants_json(*grants_text);
  if (!grants) {
    return std::unexpected(invalid(std::string{grants.error().message()}));
  }
  auto effects = start_effects(*args);
  if (!effects) {
    return std::unexpected(effects.error());
  }
  auto run = runtime::start_script_run(host, runtime::script_start{.source_         = **source,
                                                                   .name_           = **name,
                                                                   .engine_version_ = version->value_or(""),
                                                                   .input_json_     = *input,
                                                                   .principal_      = std::string{principal},
                                                                   .auto_resume_    = *resume,
                                                                   .budget_         = *budget,
                                                                   .request_key_    = *key,
                                                                   .modules_        = std::move(modules),
                                                                   .grants_         = std::move(*grants),
                                                                   .effects_        = *effects});
  if (!run) {
    return std::unexpected(from_runtime(run.error()));
  }
  return run_result(*run);
}

auto control_name(store::run_control_operation operation) -> std::string_view {
  switch (operation) {
  case store::run_control_operation::pause:
    return "pause";
  case store::run_control_operation::resume:
    return "resume";
  default:
    return "cancel";
  }
}

// Pause, resume or cancel. Without `expected_sequence` the control is fenced on the sequence read here: on the
// scheduler's thread, between passes, only another process can move the run in between.
auto control(runtime::runtime& host, std::string_view principal, std::string_view args_json,
             store::run_control_operation operation) -> std::expected<std::string, failure> {
  auto args = arguments::parse(args_json, {"run_id", "request_key", "expected_sequence", "reason"});
  if (!args) {
    return std::unexpected(args.error());
  }
  auto run_id   = args->text("run_id", true);
  auto key      = args->request_key();
  auto reason   = args->text("reason", false);
  auto expected = args->number("expected_sequence", 0);
  for (auto const* failed : {run_id ? nullptr : &run_id.error(), key ? nullptr : &key.error(), reason ? nullptr : &reason.error(),
                             expected ? nullptr : &expected.error()}) {
    if (failed != nullptr) {
      return std::unexpected(*failed);
    }
  }
  auto const name     = control_name(operation);
  auto const fenced   = args->has("expected_sequence");
  auto       sequence = *expected;
  if (!fenced) {
    auto run = host.workflows().run(**run_id);
    if (!run) {
      return std::unexpected(internal(run.error().message()));
    }
    // A missing run goes on to the control, which refuses it as it refuses one the principal doesn't own.
    sequence = *run ? (**run).last_event_sequence_ : 0;
  }
  auto result = host.controls().control(store::run_control_request{
      .operation_               = operation,
      .lineage_ref_             = std::nullopt,
      .run_id_                  = **run_id,
      .expected_event_sequence_ = sequence,
      .correlation_id_          = **run_id,
      .reason_                  = reason->value_or(std::format("{} requested over the daemon socket", name)),
      .requested_at_            = runtime::utc_now(),
      .request_                 = store::request_identity{.scope_            = std::string{principal},
                                                          .key_              = *key,
                                                          .operation_digest_ = crypto::sha256_hex(
                                                              std::format("{}\n{}\n{}", name, **run_id, fenced ? sequence : 0))},
      .event_factory_           = [&host](std::string_view, std::string_view event_type, std::optional<std::string_view>,
                                          std::uint64_t generation,
                                          std::uint64_t) -> std::expected<store::run_control_event_values, store::error> {
        return store::run_control_event_values{
            .id_           = host.new_identifier(),
            .payload_json_ = std::format(R"json({{"schema_version":1,"control_generation":{},"event_type":"{}"}})json",
                                         generation, event_type)};
      },
  });
  if (!result) {
    auto failed = from_store(result.error());
    if (failed.code_ == wire::status::conflict) {
      // Name the run's current sequence, so the caller can decide again on what it now sees.
      if (auto run = host.workflows().run(**run_id); run && *run) {
        failed.details_json_ = std::format(R"({{"sequence":{}}})", (**run).last_event_sequence_);
      }
    }
    return std::unexpected(std::move(failed));
  }
  auto out = json::writer{};
  out.begin_object().key("run");
  write_run(out, result->run_);
  out.key("replayed").value(result->replayed_).key("achieved").value(result->achieved_state_);
  out.end_object();
  return finished(out);
}

// The store's refusal of a fenced answer or send whose run has moved. The store checks the fence only after the
// principal's ownership, so the run's sequence is never named to a caller that can't see the run.
constexpr std::string_view sequence_changed = "workflow run event sequence changed";

// A fenced mutation's conflict names the run's current sequence, so the caller can decide again on what it now sees.
auto with_current_sequence(runtime::runtime& host, std::string_view run_id, failure failed) -> failure {
  if (failed.code_ == wire::status::conflict && failed.message_ == sequence_changed) {
    if (auto run = host.workflows().run(run_id); run && *run) {
      failed.details_json_ = std::format(R"({{"sequence":{}}})", (**run).last_event_sequence_);
    }
  }
  return failed;
}

// The store's refusals of a send, which `runtime::signal` reports as `refused` with the store's message.
// The message is the one the request ledger keeps, so a retried refusal maps the same way.
constexpr std::string_view signal_inbox_full = "the run's inbox holds 1,000 unconsumed signals";

auto signal_failure(runtime::error const& failed) -> failure {
  if (failed.code() != runtime::error_code::refused) {
    return from_runtime(failed);
  }
  auto message = std::string{failed.message()};
  if (message == signal_inbox_full) {
    return failure{.code_ = wire::status::resource_exhausted, .message_ = std::move(message), .details_json_ = "{}"};
  }
  // An ended run is a conflict with a reason, so a client can tell it from a reused key.
  return failure{.code_ = wire::status::conflict, .message_ = std::move(message), .details_json_ = R"({"reason":"ended"})"};
}

// One send or answer, as typed by a socket request or a consumer operation's context.
struct signal_request {
  std::string_view             run_id_;
  std::string_view             name_;
  std::string_view             payload_json_;
  std::string_view             request_key_;
  std::optional<std::uint64_t> expected_sequence_;
};

struct answer_request {
  std::string_view             interaction_id_;
  std::string_view             answer_json_;
  std::string_view             request_key_;
  std::optional<std::uint64_t> expected_sequence_;
};

// The existing send, as the caller's principal under its request key. `runtime::signal` computes the
// request's digest, so a send retried over the socket replays one first made in-process, and the other way round.
auto signal_as(runtime::runtime& host, std::string_view principal, signal_request const& request)
    -> std::expected<std::string, failure> {
  auto sent = host.signal(runtime::signal_send{
      .run_id_            = std::string{request.run_id_},
      .name_              = std::string{request.name_},
      .payload_json_      = std::string{request.payload_json_},
      .principal_         = std::string{principal},
      .lineage_ref_       = std::nullopt,
      .request_key_       = std::string{request.request_key_},
      .expected_sequence_ = request.expected_sequence_,
  });
  if (!sent) {
    auto failed = signal_failure(sent.error());
    return std::unexpected(with_current_sequence(host, request.run_id_, std::move(failed)));
  }
  auto out = json::writer{};
  out.begin_object().key("signal_id").value(sent->signal_id_).key("ordinal").value(sent->ordinal_);
  out.key("outcome").value(sent->delivered_ ? "delivered" : "queued").key("replayed").value(sent->replayed_).end_object();
  return finished(out);
}

auto answer_as(runtime::runtime& host, std::string_view principal, answer_request const& request)
    -> std::expected<std::string, failure> {
  // The optional fence is not part of the digest, as for an in-process answer.
  auto const id       = std::string{request.interaction_id_};
  auto const digest   = crypto::sha256_hex(request.answer_json_);
  auto       answered = host.interactions().answer(store::interaction_answer_request{
      .lineage_ref_           = std::nullopt,
      .interaction_id_        = id,
      .response_json_         = std::string{request.answer_json_},
      .response_sha256_       = digest,
      .expected_run_sequence_ = request.expected_sequence_,
      .event_id_              = host.new_identifier(),
      .correlation_id_        = id,
      .answered_at_           = runtime::utc_now(),
      .request_ = store::request_identity{.scope_            = std::string{principal},
                                          .key_              = std::string{request.request_key_},
                                          .operation_digest_ = crypto::sha256_hex(std::format("answer\n{}\n\n{}", id, digest))},
  });
  if (!answered) {
    auto failed = from_store(answered.error());
    if (auto asked = host.interactions().get(id); asked && *asked) {
      failed = with_current_sequence(host, (**asked).run_id_, std::move(failed));
    }
    return std::unexpected(std::move(failed));
  }
  auto out = json::writer{};
  out.begin_object().key("id").value(answered->value_.id_).key("run_id").value(answered->value_.run_id_);
  out.key("outcome").value(answered->achieved_state_ ? "achieved" : "answered");
  out.key("replayed").value(answered->replayed_).key("released").value(answered->released_).end_object();
  return finished(out);
}

auto run_signal(runtime::runtime& host, std::string_view principal, std::string_view args_json)
    -> std::expected<std::string, failure> {
  auto args = arguments::parse(args_json, {"run_id", "name", "payload", "request_key", "expected_sequence"});
  if (!args) {
    return std::unexpected(args.error());
  }
  auto run_id   = args->text("run_id", true);
  auto name     = args->text("name", true);
  auto payload  = args->value("payload", "{}");
  auto key      = args->request_key();
  auto expected = args->number("expected_sequence", 0);
  for (auto const* failed :
       {run_id ? nullptr : &run_id.error(), name ? nullptr : &name.error(), payload ? nullptr : &payload.error(),
        key ? nullptr : &key.error(), expected ? nullptr : &expected.error()}) {
    if (failed != nullptr) {
      return std::unexpected(*failed);
    }
  }
  return signal_as(
      host, principal,
      signal_request{.run_id_            = **run_id,
                     .name_              = **name,
                     .payload_json_      = *payload,
                     .request_key_       = *key,
                     .expected_sequence_ = args->has("expected_sequence") ? std::optional{*expected} : std::nullopt});
}

auto interaction_answer(runtime::runtime& host, std::string_view principal, std::string_view args_json)
    -> std::expected<std::string, failure> {
  auto args = arguments::parse(args_json, {"interaction_id", "answer", "request_key", "expected_sequence"});
  if (!args) {
    return std::unexpected(args.error());
  }
  auto id       = args->text("interaction_id", true);
  auto key      = args->request_key();
  auto answer   = args->value("answer", "");
  auto expected = args->number("expected_sequence", 0);
  for (auto const* failed : {id ? nullptr : &id.error(), key ? nullptr : &key.error(), answer ? nullptr : &answer.error(),
                             expected ? nullptr : &expected.error()}) {
    if (failed != nullptr) {
      return std::unexpected(*failed);
    }
  }
  if (answer->empty()) {
    return std::unexpected(invalid("missing arg \"answer\""));
  }
  return answer_as(
      host, principal,
      answer_request{.interaction_id_    = **id,
                     .answer_json_       = *answer,
                     .request_key_       = *key,
                     .expected_sequence_ = args->has("expected_sequence") ? std::optional{*expected} : std::nullopt});
}

// ---------------------------------------------------------------------------
// remote workers

// A fence from @p args_json: the members `activity_id`, `attempt_id` and `lease_generation` of the object itself, or of
// its `fence` member.
auto parse_fence(json::value const& object) -> std::expected<detail::fence, failure> {
  auto activity   = object.at_key("activity_id").and_then([](json::value found) { return found.get<std::string>(); });
  auto attempt    = object.at_key("attempt_id").and_then([](json::value found) { return found.get<std::string>(); });
  auto generation = object.at_key("lease_generation").and_then([](json::value found) { return found.get<std::uint64_t>(); });
  if (!activity || !attempt || !generation || activity->empty() || attempt->empty()) {
    return std::unexpected(invalid("a fence is activity_id, attempt_id and lease_generation"));
  }
  return detail::fence{
      .activity_id_ = std::move(*activity), .attempt_id_ = std::move(*attempt), .lease_generation_ = *generation};
}

auto fenced(std::string_view what) -> failure {
  return failure{.code_         = wire::status::fenced,
                 .message_      = std::format("{}: the attempt isn't this worker's current one; abandon it", what),
                 .details_json_ = "{}"};
}

auto effect_kind_name(store::effect_record_kind kind) -> std::string_view {
  switch (kind) {
  case store::effect_record_kind::intent:
    return "intent";
  case store::effect_record_kind::checkpoint:
    return "checkpoint";
  case store::effect_record_kind::evidence:
    return "evidence";
  }
  return "evidence";
}

// The answer to an `activity.claim`: each attempt with its input and the evidence earlier attempts recorded (S5).
auto claim_result(reader& from, std::vector<std::shared_ptr<detail::attempt>> const& attempts, std::chrono::milliseconds lease)
    -> std::expected<std::string, failure> {
  auto out = json::writer{};
  out.begin_object().key("attempts").begin_array();
  for (auto const& given : attempts) {
    auto const& activity = given->context_.claim_.activity_;
    out.begin_object();
    out.key("activity_id").value(given->fence_.activity_id_).key("attempt_id").value(given->fence_.attempt_id_);
    out.key("lease_generation").value(given->fence_.lease_generation_);
    out.key("lease_expires_at").value(timestamp_text(runtime::utc_now() + lease));
    out.key("contract").value(given->contract_).key("run_id").value(activity.run_id_);
    out.key("attempt").value(activity.attempt_count_).key("input");
    embed(out, std::optional<std::string>{activity.input_json_});
    out.key("evidence").begin_array();
    if (auto evidence = extension::load_evidence(from.activities_, activity.id_)) {
      for (auto const& record : evidence->records()) {
        out.begin_object().key("attempt_id").value(record.attempt_id_).key("kind").value(effect_kind_name(record.kind_));
        out.key("operation_key").value(record.operation_key_).key("content");
        embed(out, std::optional<std::string>{record.content_json_});
        out.key("terminal").value(record.terminal_).end_object();
      }
    } else {
      return std::unexpected(internal(evidence.error().message()));
    }
    out.end_array().end_object();
  }
  out.end_array().end_object();
  return finished(out);
}

struct follow_args {
  std::string   run_id_;
  std::uint64_t after_sequence_{};
  bool          until_settled_{true};
};

auto parse_follow(std::string_view args_json) -> std::expected<follow_args, failure> {
  auto args = arguments::parse(args_json, {"run_id", "after_sequence", "until_settled"});
  if (!args) {
    return std::unexpected(args.error());
  }
  auto run_id = args->text("run_id", true);
  auto after  = args->number("after_sequence", 0);
  auto until  = args->flag("until_settled", true);
  if (!run_id || !after || !until) {
    return std::unexpected(!run_id ? run_id.error() : !after ? after.error() : until.error());
  }
  return follow_args{.run_id_ = std::move(**run_id), .after_sequence_ = *after, .until_settled_ = *until};
}

// What one follow step read: the events after the cursor (at most a batch), and whether the stream is done.
struct follow_step {
  std::vector<std::string> events_;    // each event's data JSON
  std::uint64_t            cursor_{};  // the last sequence read, or the cursor given
  bool                     more_{};    // a full batch: read again at once
  bool                     settled_{}; // the run is settled and every event was read
};

auto follow_once(reader& from, std::string_view run_id, std::uint64_t cursor, bool until_settled)
    -> std::expected<follow_step, failure> {
  auto run = from.workflows_.run(run_id);
  if (!run || !*run) {
    return std::unexpected(!run ? internal(run.error().message()) : not_found("workflow run"));
  }
  auto events = from.workflows_.events(run_id, cursor);
  if (!events) {
    return std::unexpected(internal(events.error().message()));
  }
  auto step = follow_step{.events_ = {}, .cursor_ = cursor, .more_ = false, .settled_ = false};
  for (auto const& event : *events) {
    if (step.events_.size() == follow_batch) {
      step.more_ = true;
      break;
    }
    auto out = json::writer{};
    write_event(out, event);
    step.events_.push_back(finished(out));
    step.cursor_ = event.sequence_;
  }
  // The run was read before its events, so a run read as settled has nothing after the events read here.
  step.settled_ = until_settled && !step.more_ && runtime::settled((*run)->status_);
  // How far this step's reader is behind the run, in events, when it was read.
  if (telemetry::installed()) {
    auto const behind = (*run)->last_event_sequence_ > step.cursor_ ? (*run)->last_event_sequence_ - step.cursor_ : 0U;
    telemetry::emit(telemetry::metric_point{.name_       = "engine.follow.lag",
                                            .unit_       = "{event}",
                                            .instrument_ = telemetry::instrument::histogram,
                                            .value_      = static_cast<double>(behind),
                                            .attributes_ = {},
                                            .time_       = std::chrono::system_clock::now()});
  }
  return step;
}

// ---------------------------------------------------------------------------
// sockets

auto system_error(std::string_view what) -> error {
  return error{error_code::system, std::format("{}: {}", what, std::strerror(errno))};
}

auto set_nonblocking(int descriptor) -> bool {
  auto const flags = ::fcntl(descriptor, F_GETFL, 0);
  return flags >= 0 && ::fcntl(descriptor, F_SETFL, flags | O_NONBLOCK) == 0;
}

auto peer_uid(int descriptor) -> std::optional<::uid_t> {
#if defined(__APPLE__)
  auto uid = ::uid_t{};
  auto gid = ::gid_t{};
  if (::getpeereid(descriptor, &uid, &gid) != 0) {
    return std::nullopt;
  }
  return uid;
#else
  auto credentials = ::ucred{};
  auto length      = static_cast<::socklen_t>(sizeof credentials);
  if (::getsockopt(descriptor, SOL_SOCKET, SO_PEERCRED, &credentials, &length) != 0) {
    return std::nullopt;
  }
  return credentials.uid;
#endif
}

// Binds a listening socket at @p path, removing a stale socket file first (the caller holds the daemon lock).
auto listen_at(std::filesystem::path const& path) -> std::expected<int, error> {
  auto const text = path.string();
  if (text.size() > max_socket_path_bytes) {
    return std::unexpected(
        error{error_code::invalid, std::format("socket path {} is longer than {} bytes; choose a shorter one with --socket", text,
                                               max_socket_path_bytes)});
  }
  auto status = std::error_code{};
  if (std::filesystem::is_socket(path, status)) {
    std::filesystem::remove(path, status);
  } else if (std::filesystem::exists(path, status)) {
    return std::unexpected(error{error_code::invalid, std::format("{} exists and is not a socket", text)});
  }
  auto const descriptor = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (descriptor < 0) {
    return std::unexpected(system_error("cannot create a socket"));
  }
  ::fcntl(descriptor, F_SETFD, FD_CLOEXEC);
  auto address       = ::sockaddr_un{};
  address.sun_family = AF_UNIX;
  std::ranges::copy(text, address.sun_path);
  // Owner-only from the moment it exists; the peer check on accept is the second gate.
  auto const previous = ::umask(0177);
  auto const bound    = ::bind(descriptor, reinterpret_cast<::sockaddr const*>(&address), sizeof address);
  ::umask(previous);
  if (bound != 0 || ::chmod(text.c_str(), 0600) != 0 || ::listen(descriptor, 64) != 0 || !set_nonblocking(descriptor)) {
    auto failure = system_error(std::format("cannot listen on {}", text));
    ::close(descriptor);
    return std::unexpected(std::move(failure));
  }
  return descriptor;
}

// Checks a consumer's operations at `server::start`: `<consumer>.<rest>`, with `<consumer>` 1 to 32 of
// `a-z`, `0-9`, `_` and `-` and not an engine prefix, `<rest>` a valid scope, no name twice, and the kind's handler.
auto check_operations(std::span<consumer_operation const> operations) -> std::expected<void, error> {
  auto seen = std::set<std::string_view>{};
  for (auto const& operation : operations) {
    auto const& name = operation.name_;
    auto const  dot  = name.find('.');
    auto const  bad  = [&](std::string_view why) {
      return std::unexpected(error{error_code::invalid, std::format("consumer operation \"{}\" {}", name, why)});
    };
    if (dot == std::string::npos) {
      return bad("has no consumer prefix: it must be <consumer>.<name>");
    }
    auto const prefix      = std::string_view{name}.substr(0, dot);
    auto const rest        = std::string_view{name}.substr(dot + 1);
    auto const prefix_char = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'; };
    if (prefix.empty() || prefix.size() > max_consumer_prefix_bytes || !std::ranges::all_of(prefix, prefix_char)) {
      return bad("has no consumer prefix: it must be 1 to 32 of a-z, 0-9, _ and -, then a dot");
    }
    if (!wire::valid_scope(rest)) {
      return bad("has a bad name after its prefix: it must be 1 to 64 of a-z, 0-9, ., _ and -");
    }
    if (std::ranges::contains(engine_prefixes, prefix)) {
      return bad(std::format("uses the engine's prefix \"{}\"", prefix));
    }
    if (!seen.insert(name).second) {
      return bad("is registered twice");
    }
    auto const streams = operation.kind_ == operation_kind::stream;
    if (streams ? !operation.stream_ || operation.handler_ : !operation.handler_ || operation.stream_) {
      return bad(streams ? "is a stream: it needs a stream handler and no other" : "needs a handler and no stream handler");
    }
  }
  return {};
}

// A consumer's failure, with details that are an object, as the protocol requires.
auto checked_failure(failure value) -> failure {
  if (auto details = json::document::parse(value.details_json_); !details || details->root().type() != json::value_type::object) {
    value.details_json_ = "{}";
  }
  return value;
}

// A consumer handler's result must be JSON, or the response could not be encoded.
auto checked_result(std::expected<std::string, failure> outcome) -> std::expected<std::string, failure> {
  if (!outcome) {
    return std::unexpected(checked_failure(std::move(outcome.error())));
  }
  if (!json::document::parse(*outcome)) {
    return std::unexpected(internal("the operation's result is not JSON"));
  }
  return outcome;
}

// A consumer mutation's `request_key`, from args that are otherwise the handler's to read: required, 1 to 128 bytes.
auto consumer_request_key(std::string_view args_json) -> std::expected<std::string, failure> {
  auto document = json::document::parse(args_json);
  if (!document || document->root().type() != json::value_type::object) {
    return std::unexpected(invalid("args are not an object"));
  }
  auto key = document->at_key("request_key").and_then([](json::value found) { return found.get<std::string>(); });
  if (!key || key->empty()) {
    return std::unexpected(invalid("a mutation needs arg \"request_key\", a non-empty string"));
  }
  if (key->size() > max_request_key_bytes) {
    return std::unexpected(invalid(std::format("arg \"request_key\" is longer than {} bytes", max_request_key_bytes)));
  }
  return std::move(*key);
}

} // namespace

auto served_operations() -> std::span<std::string_view const> {
  return operation_names;
}

auto contracts_digest(std::span<std::string const> qualified_names) -> std::string {
  auto names = std::vector<std::string_view>{qualified_names.begin(), qualified_names.end()};
  std::ranges::sort(names);
  auto const repeated = std::ranges::unique(names);
  names.erase(repeated.begin(), repeated.end());
  auto lines = std::string{};
  for (auto const name : names) {
    lines += name;
    lines += '\n';
  }
  return crypto::sha256_hex(lines);
}

// ---------------------------------------------------------------------------
// the consumer operation context

/// @cond internal
namespace detail {

// Builds contexts; the only way to name a principal into one is the session's own.
struct context_access {
  static auto make(std::string principal, std::optional<std::string> request_key, runtime::runtime* host,
                   store::workflow_repository& workflows) -> operation_context {
    return operation_context{std::move(principal), std::move(request_key), host, workflows};
  }
};

} // namespace detail
/// @endcond

operation_context::operation_context(std::string principal, std::optional<std::string> request_key, runtime::runtime* host,
                                     store::workflow_repository& workflows)
    : _principal(std::move(principal)), _request_key(std::move(request_key)), _host(host), _workflows(&workflows) {
}

auto operation_context::principal() const noexcept -> std::string_view {
  return _principal;
}

auto operation_context::request_key() const noexcept -> std::optional<std::string_view> {
  if (!_request_key) {
    return std::nullopt;
  }
  return std::string_view{*_request_key};
}

auto operation_context::owned_run(std::string_view run_id) const -> std::expected<store::workflow_run, wire::failure> {
  return owned_run_in(*_workflows, _principal, run_id);
}

namespace {

auto only_mutations() -> failure {
  return failure{.code_         = wire::status::unsupported,
                 .message_      = "only a mutation may answer an interaction or send a signal",
                 .details_json_ = "{}"};
}

auto checked_key(std::string_view key) -> std::optional<failure> {
  if (key.empty() || key.size() > max_request_key_bytes) {
    return invalid(std::format("a request key must be 1 to {} bytes", max_request_key_bytes));
  }
  return std::nullopt;
}

} // namespace

auto operation_context::answer_interaction(std::string_view interaction_id, std::string_view answer_json,
                                           std::string_view request_key, std::optional<std::uint64_t> expected_sequence) const
    -> std::expected<std::string, wire::failure> {
  if (_host == nullptr) {
    return std::unexpected(only_mutations());
  }
  if (auto bad = checked_key(request_key)) {
    return std::unexpected(std::move(*bad));
  }
  if (interaction_id.empty()) {
    return std::unexpected(invalid("an interaction id is required"));
  }
  auto answer = json::document::parse(answer_json);
  if (!answer) {
    return std::unexpected(invalid("the answer is not JSON"));
  }
  auto minified = json::minify(answer->root());
  if (!minified) {
    return std::unexpected(invalid("the answer cannot be encoded"));
  }
  return answer_as(*_host, _principal,
                   answer_request{.interaction_id_    = interaction_id,
                                  .answer_json_       = *minified,
                                  .request_key_       = request_key,
                                  .expected_sequence_ = expected_sequence});
}

auto operation_context::send_signal(std::string_view run_id, std::string_view name, std::string_view payload_json,
                                    std::string_view request_key, std::optional<std::uint64_t> expected_sequence) const
    -> std::expected<std::string, wire::failure> {
  if (_host == nullptr) {
    return std::unexpected(only_mutations());
  }
  if (auto bad = checked_key(request_key)) {
    return std::unexpected(std::move(*bad));
  }
  if (run_id.empty() || name.empty()) {
    return std::unexpected(invalid("a run id and a signal name are required"));
  }
  auto payload = json::document::parse(payload_json);
  if (!payload) {
    return std::unexpected(invalid("the payload is not JSON"));
  }
  auto minified = json::minify(payload->root());
  if (!minified) {
    return std::unexpected(invalid("the payload cannot be encoded"));
  }
  return signal_as(*_host, _principal,
                   signal_request{.run_id_            = run_id,
                                  .name_              = name,
                                  .payload_json_      = *minified,
                                  .request_key_       = request_key,
                                  .expected_sequence_ = expected_sequence});
}

// ---------------------------------------------------------------------------
// the server's state

/// @cond internal
struct server::state {
  using job = std::function<void(reader&)>;

  // A stream opened by `run.follow`. Lives on the I/O thread.
  struct follower {
    std::string          run_id_;
    std::uint64_t        cursor_{};
    bool                 until_settled_{true};
    bool                 busy_{};       // a follow job is out
    bool                 dirty_{};      // something may have committed since the last job
    std::size_t          backlog_{};    // events queued while the session's output hasn't drained
    std::uint64_t        generation_{}; // tells this stream's jobs from an earlier stream's under a reused id
    notify::registration wake_;         // the run notifier's subscription; destroyed on the I/O thread
  };

  // A stream opened by a consumer's stream operation. Lives on the I/O thread.
  struct consumer_stream {
    std::shared_ptr<stream_poll> poll_;         // none until the open job answers
    bool                         busy_{};       // an open or poll job is out
    bool                         dirty_{};      // the fallback interval passed: poll again
    std::size_t                  backlog_{};    // events queued while the session's output hasn't drained
    std::uint64_t                sent_{};       // events sent: the cursor its `end` names
    std::uint64_t                generation_{}; // tells this stream's jobs from an earlier stream's under a reused id
  };

  // A hold a connection took: the daemon stays up while it lasts.
  struct hold {
    std::string      reason_;
    store::timestamp since_{};
  };

  // When a request arrived and what it asked for, for its `daemon.request` span.
  struct request_timing {
    std::string                           op_;
    std::chrono::system_clock::time_point start_;
    std::chrono::steady_clock::time_point started_;
    std::string                           run_id_; // the run a `run.*` request names, for its span's trace; else empty
  };

  struct session {
    int                                      descriptor_{-1};
    wire::frame_reader                       reader_;
    std::string                              output_;
    bool                                     greeted_{};
    bool                                     closing_{}; // flush, then close
    std::string                              principal_;
    std::unordered_set<std::uint64_t>        open_;      // unary requests in flight
    std::map<std::uint64_t, follower>        followers_; // by request id
    std::uint64_t                            streams_{}; // streams opened, followers and a consumer's, for their generations
    std::map<std::uint64_t, consumer_stream> consumer_streams_; // by request id
    ::uid_t                                  uid_{};            // the peer's, from its credentials at accept
    std::map<std::string, hold>              holds_;            // by hold id; released when the session closes
    std::map<std::string, hold>              slots_;            // its requests for pool slots, by id; likewise
    std::map<std::uint64_t, request_timing>  timings_;          // by request id, while telemetry is installed
  };

  // What a pool job hands back to the I/O thread.
  struct delivery {
    std::uint64_t                       session_{};
    std::uint64_t                       request_{};
    std::optional<wire::response>       response_{}; // a unary answer
    bool                                follow_{};   // a follow step's outcome
    std::expected<follow_step, failure> step_{};
    bool                                first_step_{}; // the step that checked ownership
    std::uint64_t                       generation_{}; // the follower a step was for
    // A consumer stream's open (its poll, or the refusal that answers the request), or one of its polls.
    std::optional<std::expected<std::shared_ptr<stream_poll>, failure>> opened_{};
    std::optional<std::expected<stream_step, failure>>                  polled_{};
    std::optional<std::string>                                          gone_{}; // a request for slots that no longer exists
  };

  // A unary answer for the I/O thread.
  static auto answered(std::uint64_t session_id, std::uint64_t request, std::expected<std::string, failure> outcome) -> delivery {
    return delivery{.session_    = session_id,
                    .request_    = request,
                    .response_   = wire::response{.id_ = request, .outcome_ = std::move(outcome)},
                    .follow_     = false,
                    .step_       = {},
                    .first_step_ = false,
                    .generation_ = 0,
                    .opened_     = std::nullopt,
                    .polled_     = std::nullopt,
                    .gone_       = std::nullopt};
  }

  runtime::runtime*                                             host_;
  bool                                                          watches_scheduler_{false}; // it was seen running
  std::filesystem::path                                         database_;
  std::filesystem::path                                         socket_;
  serve_options                                                 options_;
  std::shared_ptr<detail::hub>                                  hub_;       // remote workers, or none
  std::map<std::string, consumer_operation const*, std::less<>> consumers_; // into `options_.operations_`, by name
  std::string                                                   engine_version_;
  std::string                                                   server_name_; // `welcome.server`
  std::string                                                   contracts_;   // `welcome.contracts`
  std::chrono::steady_clock::time_point                         started_{std::chrono::steady_clock::now()};
  int                                                           listener_{-1};
  std::array<int, 2>                                            wake_{-1, -1};
  std::atomic_bool                                              stopping_{false};
  // Retiring: asked for from any thread, done on the I/O thread, which alone sets `retiring_`.
  std::atomic_bool        retire_requested_{false};
  std::atomic_bool        retiring_{false};
  mutable std::mutex      retire_mutex_;
  std::condition_variable retired_;
  bool                    listener_closed_{};     // I/O thread; read by `stop` after joining it
  std::atomic_bool        stop_requested_{false}; // a client sent `daemon.stop`
  // Since when no request has been in flight, for the idle check; I/O thread only.
  std::optional<std::chrono::steady_clock::time_point> quiet_since_;
  // When the last hold was released, from which the cooldown runs again; I/O thread only.
  std::optional<std::chrono::steady_clock::time_point> unheld_since_;
  std::uint64_t                                        next_hold_{1};
  std::optional<std::chrono::steady_clock::time_point> next_renewal_; // of the pool requests' leases; I/O thread only
  std::thread                                          io_;
  std::vector<std::thread>                             pool_;

  std::mutex              jobs_mutex_;
  std::condition_variable jobs_ready_;
  std::deque<job>         jobs_;
  bool                    jobs_closed_{};

  std::mutex                                        inbox_mutex_;
  std::deque<delivery>                              deliveries_;
  std::mutex                                        roots_mutex_; // guards `trace_roots_`
  std::map<std::string, std::string, std::less<>>   trace_roots_; // run id to root run id, for request spans
  std::set<std::pair<std::uint64_t, std::uint64_t>> hints_;       // (session, request) whose run committed

  // Mutations posted to the runtime and not yet delivered: `stop` waits for them, since they deliver into this state.
  std::mutex              writes_mutex_;
  std::condition_variable writes_done_;
  std::size_t             writes_{};

  std::map<std::uint64_t, session> sessions_; // I/O thread only
  std::uint64_t                    next_session_{1};

  auto wake() -> void {
    auto const byte = char{1};
    static_cast<void>(::write(wake_[1], &byte, 1));
  }

  auto post(job work) -> void {
    {
      auto const guard = std::lock_guard{jobs_mutex_};
      jobs_.push_back(std::move(work));
    }
    jobs_ready_.notify_one();
  }

  auto deliver(delivery item) -> void {
    {
      auto const guard = std::lock_guard{inbox_mutex_};
      deliveries_.push_back(std::move(item));
    }
    wake();
  }

  // -------------------------------------------------------------------------
  // pool threads

  auto pool_thread() -> void {
    auto opened = store::database::open(store::options{.path_         = database_,
                                                       .busy_timeout_ = std::chrono::seconds{5},
                                                       .durability_   = store::durability::normal,
                                                       .create_       = false});
    auto from   = opened ? std::optional<reader>{std::in_place, std::move(*opened), host_, hub_.get()} : std::nullopt;
    while (true) {
      auto work = job{};
      {
        auto lock = std::unique_lock{jobs_mutex_};
        jobs_ready_.wait(lock, [&] { return jobs_closed_ || !jobs_.empty(); });
        if (jobs_.empty()) {
          return;
        }
        work = std::move(jobs_.front());
        jobs_.pop_front();
      }
      if (from) {
        work(*from);
      }
    }
  }

  // -------------------------------------------------------------------------
  // the I/O thread

  // The `run_id` a request's arguments name, or empty.
  static auto run_id_in(std::string_view args_json) -> std::string {
    auto const parsed = json::document::parse(args_json);
    if (!parsed) {
      return {};
    }
    auto const found = parsed->at_pointer("/run_id");
    if (!found) {
      return {};
    }
    auto const text = found->get<std::string>();
    return text ? *text : std::string{};
  }

  // Remembers the root of the run a request names, read on a thread that may use a connection, so the I/O thread can
  // put the request's span in the run's trace without reading the store. Only a `run.*` request joins a run's trace, so
  // any other operation reads nothing, and a run already remembered is not read again: a run's root never changes. A run
  // that does not exist, or one not remembered, leaves the request in a trace of its own. The memory is bounded: it
  // starts over past 4,096 runs.
  auto note_root(std::string_view operation, std::string_view args_json, store::workflow_repository& workflows) -> void {
    if (!operation.starts_with("run.") || !telemetry::installed()) {
      return;
    }
    auto const run_id = run_id_in(args_json);
    if (run_id.empty() || has_root(run_id)) {
      return;
    }
    if (auto const run = workflows.run(run_id); run && *run) {
      auto const guard = std::lock_guard{roots_mutex_};
      if (trace_roots_.size() >= 4096U) {
        trace_roots_.clear();
      }
      trace_roots_.insert_or_assign(run_id, (**run).root_run_id_);
    }
  }

  auto has_root(std::string const& run_id) -> bool {
    auto const guard = std::lock_guard{roots_mutex_};
    return trace_roots_.contains(run_id);
  }

  auto root_of(std::string const& run_id) -> std::string {
    auto const guard = std::lock_guard{roots_mutex_};
    auto const found = trace_roots_.find(run_id);
    return found == trace_roots_.end() ? std::string{} : found->second;
  }

  // A request's answer, or the end of the stream it opened, ends its span: the operation, how long it took and its error
  // code, never its arguments or result.
  auto finish_request(session& to, std::uint64_t request, std::optional<wire::status> failed) -> void {
    auto found = to.timings_.find(request);
    if (found == to.timings_.end()) {
      return;
    }
    auto const timing = std::move(found->second);
    to.timings_.erase(found);
    auto const code = failed ? std::string{wire::to_string(*failed)} : std::string{"ok"};
    auto const key  = crypto::random_hex_token();
    // A request that names a run is part of that run's trace, a child of the run's own span; any other request starts
    // a trace of its own. The span's own id stays random: one run takes many requests.
    auto const root = timing.run_id_.empty() ? std::string{} : root_of(timing.run_id_);
    telemetry::emit(telemetry::span{
        .trace_id_       = telemetry::trace_id_of(root.empty() ? key : root),
        .span_id_        = telemetry::span_id_of(key, 0),
        .parent_span_id_ = root.empty() ? std::nullopt : std::optional{telemetry::span_id_of(timing.run_id_, 0)},
        .name_           = "daemon.request",
        .kind_           = telemetry::span_kind::server,
        .start_          = timing.start_,
        .end_            = std::chrono::system_clock::now(),
        .status_         = failed ? telemetry::span_status::error : telemetry::span_status::unset,
        .attributes_     = {{.key_ = "operation", .value_ = timing.op_}, {.key_ = "error_code", .value_ = code}},
        .links_          = {},
    });
    telemetry::emit(telemetry::metric_point{
        .name_       = "engine.daemon.request.duration",
        .unit_       = "ms",
        .instrument_ = telemetry::instrument::histogram,
        .value_      = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - timing.started_).count(),
        .attributes_ = {{.key_ = "operation", .value_ = timing.op_}, {.key_ = "error_code", .value_ = code}},
        .time_       = std::chrono::system_clock::now(),
    });
  }

  static auto connections_changed(double by) -> void {
    if (telemetry::installed()) {
      telemetry::emit(telemetry::metric_point{.name_       = "engine.daemon.connections",
                                              .unit_       = "{connection}",
                                              .instrument_ = telemetry::instrument::up_down_counter,
                                              .value_      = by,
                                              .attributes_ = {},
                                              .time_       = std::chrono::system_clock::now()});
    }
  }

  auto send(session& to, wire::server_message const& message) -> void {
    if (!to.timings_.empty()) {
      if (auto const* answer = std::get_if<wire::response>(&message)) {
        finish_request(to, answer->id_,
                       answer->outcome_ ? std::nullopt : std::optional<wire::status>{answer->outcome_.error().code_});
      } else if (auto const* ended = std::get_if<wire::stream_end>(&message)) {
        finish_request(to, ended->id_, std::nullopt);
      }
    }
    auto body = wire::encode(message);
    if (!body) {
      body = wire::encode(
          wire::server_message{wire::connection_error{.failure_ = internal("cannot encode a message"), .supported_ = {}}});
    }
    auto frame = wire::encode_frame(*body);
    if (frame) {
      to.output_ += *frame;
    }
  }

  auto refuse(session& to, wire::status code, std::string message) -> void {
    send(to, wire::connection_error{.failure_   = {.code_ = code, .message_ = std::move(message), .details_json_ = "{}"},
                                    .supported_ = {}});
    to.closing_ = true;
  }

  auto handshake(std::uint64_t, session& to, wire::client_message const& message) -> void {
    auto const* hello = std::get_if<wire::hello>(&message);
    if (hello == nullptr) {
      refuse(to, wire::status::protocol, "the first frame must be hello");
      return;
    }
    auto const chosen = wire::negotiate(*hello, supported_protocols);
    if (!chosen) {
      send(to, wire::connection_error{.failure_   = {.code_         = wire::status::unsupported_protocol,
                                                     .message_      = "no common protocol version",
                                                     .details_json_ = "{}"},
                                      .supported_ = {supported_protocols.begin(), supported_protocols.end()}});
      to.closing_ = true;
      return;
    }
    // The daemon's own uid, the only one admitted, is principals by scope: `--principal alice` in-process is
    // the same owner. Another uid would be `unix:<uid>:<scope>`.
    to.principal_ = to.uid_ == ::geteuid() ? hello->scope_ : std::format("unix:{}:{}", to.uid_, hello->scope_);
    to.greeted_   = true;
    auto names    = options_.read_only_ ? std::span<std::string_view const>{read_operation_names} : served_operations();
    auto ops      = std::vector<std::string>{};
    for (auto const name : names) {
      if (options_.direct_actions_ || !std::ranges::contains(direct_action_names, name)) {
        ops.emplace_back(name);
      }
    }
    if (hub_) {
      ops.insert(ops.end(), worker_operation_names.begin(), worker_operation_names.end());
    }
    // A consumer's operations follow the engine's, in the order registered; a read-only socket lists its reads only.
    for (auto const& operation : options_.operations_) {
      if (!options_.read_only_ || operation.kind_ == operation_kind::read) {
        ops.push_back(operation.name_);
      }
    }
    send(to, wire::welcome{.protocol_  = *chosen,
                           .engine_    = engine_version_,
                           .principal_ = to.principal_,
                           .ops_       = std::move(ops),
                           .limits_ = {.max_frame_bytes_ = options_.max_frame_bytes_, .max_in_flight_ = options_.max_in_flight_},
                           .server_ = server_name_,
                           .contracts_ = contracts_,
                           .schema_    = store::schema_version()});
  }

  auto request(std::uint64_t id, session& to, wire::request const& message) -> void {
    auto const answer = [&](failure value) {
      send(to, wire::response{.id_ = message.id_, .outcome_ = std::unexpected(std::move(value))});
    };
    if (to.open_.contains(message.id_) || to.followers_.contains(message.id_) || to.consumer_streams_.contains(message.id_)) {
      answer(invalid(std::format("request id {} is already open", message.id_)));
      return;
    }
    if (telemetry::installed()) {
      to.timings_.insert_or_assign(
          message.id_,
          request_timing{.op_      = message.op_,
                         .start_   = std::chrono::system_clock::now(),
                         .started_ = std::chrono::steady_clock::now(),
                         .run_id_  = message.op_.starts_with("run.") ? run_id_in(message.args_json_) : std::string{}});
    }
    if (to.open_.size() + to.followers_.size() + to.consumer_streams_.size() >= options_.max_in_flight_) {
      answer(failure{.code_         = wire::status::resource_exhausted,
                     .message_      = std::format("at most {} requests may be open", options_.max_in_flight_),
                     .details_json_ = "{}"});
      return;
    }
    if (stopping_.load()) {
      answer(failure{.code_ = wire::status::unavailable, .message_ = "the daemon is stopping", .details_json_ = "{}"});
      return;
    }
    // A retiring daemon starts nothing new. The caller waits for the lock to be released, then starts a new
    // daemon or works in-process.
    if (retiring_.load()) {
      answer(failure{
          .code_ = wire::status::unavailable, .message_ = "the daemon is retiring", .details_json_ = R"({"reason":"retiring"})"});
      return;
    }
    auto const& op = message.op_;
    if (auto consumer = consumers_.find(op); consumer != consumers_.end()) {
      consumer_request(id, to, message, *consumer->second);
      return;
    }
    if (options_.read_only_ && !std::ranges::contains(read_operation_names, op)) {
      answer(failure{
          .code_ = wire::status::unsupported, .message_ = "the socket serves read operations only", .details_json_ = "{}"});
      return;
    }
    // Refused before the request ledger is read or written, so a refusal leaves nothing behind.
    if (!options_.direct_actions_ && std::ranges::contains(direct_action_names, op)) {
      answer(failure{.code_         = wire::status::unsupported,
                     .message_      = std::format("this daemon does not serve {}", op),
                     .details_json_ = "{}"});
      return;
    }
    if (std::ranges::contains(daemon_operation_names, op)) {
      auto outcome = daemon_request(to, message);
      auto stops   = op == "daemon.stop" && outcome.has_value();
      send(to, wire::response{.id_ = message.id_, .outcome_ = std::move(outcome)});
      // An explicit stop goes through the retire sequence, whatever the idle state
      // and whatever holds there are. From here every new request, on any connection, is refused as retiring.
      if (stops) {
        stop_requested_.store(true);
        retire_now();
      }
      return;
    }
    if (op == "run.follow") {
      auto args = parse_follow(message.args_json_);
      if (!args) {
        answer(args.error());
        return;
      }
      auto& follow          = to.followers_[message.id_];
      follow.run_id_        = args->run_id_;
      follow.cursor_        = args->after_sequence_;
      follow.until_settled_ = args->until_settled_;
      follow.generation_    = ++to.streams_;
      // Subscribe before the first read, so nothing committed after that read is missed. A hint for a run the
      // principal turns out not to own only marks a follower that is about to be dropped.
      follow.wake_ = host_->notifier().subscribe_run(
          follow.run_id_, [this, session = id, request = message.id_](std::string_view, std::uint64_t) {
            {
              auto const guard = std::lock_guard{inbox_mutex_};
              hints_.emplace(session, request);
            }
            wake();
          });
      dispatch_follow(id, message.id_, follow, to.principal_, true);
      return;
    }
    if (std::ranges::contains(worker_operation_names, op)) {
      worker_request(id, to, message);
      return;
    }
    if (std::ranges::contains(pool_request_names, op)) {
      pool_request(id, to, message);
      return;
    }
    using mutation   = std::function<std::expected<std::string, failure>(runtime::runtime&, std::string_view, std::string_view)>;
    auto write       = mutation{};
    using control_op = store::run_control_operation;
    if (op == "run.start_bundle") {
      write = start_bundle;
    } else if (op == "run.start_script") {
      write = start_script;
    } else if (op == "run.pause" || op == "run.resume" || op == "run.cancel") {
      auto const which = op == "run.pause" ? control_op::pause : op == "run.resume" ? control_op::resume : control_op::cancel;
      write            = [which](runtime::runtime& host, std::string_view principal, std::string_view args) {
        return control(host, principal, args, which);
      };
    } else if (op == "run.signal") {
      write = run_signal;
    } else if (op == "interaction.answer") {
      write = interaction_answer;
    }
    if (write) {
      to.open_.insert(message.id_);
      {
        auto const guard = std::lock_guard{writes_mutex_};
        ++writes_;
      }
      // On the scheduler's thread, between passes, in arrival order; a pass follows at once.
      host_->post([this, id, request = message.id_, operation = std::string{op}, principal = to.principal_,
                   args = message.args_json_, write = std::move(write)] {
        auto outcome = std::expected<std::string, failure>{};
        try {
          outcome = write(*host_, principal, args);
        } catch (std::exception const& thrown) {
          outcome = std::unexpected(internal(thrown.what()));
        }
        note_root(operation, args, host_->workflows());
        deliver(answered(id, request, std::move(outcome)));
        {
          auto const guard = std::lock_guard{writes_mutex_};
          --writes_;
        }
        writes_done_.notify_all();
      });
      return;
    }
    using operation = std::expected<std::string, failure> (*)(reader&, std::string_view, std::string_view);
    auto handler    = operation{};
    if (op == "bundle.list") {
      handler = bundle_list;
    } else if (op == "bundle.get") {
      handler = bundle_get;
    } else if (op == "interaction.list") {
      handler = interaction_list;
    } else if (op == "run.get") {
      handler = run_get;
    } else if (op == "run.list") {
      handler = run_list;
    } else if (op == "run.effects") {
      handler = run_effects;
    } else if (op == "activity.pending") {
      handler = activity_pending;
    } else if (op == "pool.list") {
      handler = pool_list;
    } else {
      answer(invalid(std::format("unknown op \"{}\"", op)));
      return;
    }
    to.open_.insert(message.id_);
    post([this, id, request = message.id_, operation = std::string{op}, principal = to.principal_, args = message.args_json_,
          handler](reader& from) {
      auto outcome = std::expected<std::string, failure>{};
      try {
        outcome = handler(from, principal, args);
      } catch (std::exception const& thrown) {
        outcome = std::unexpected(internal(thrown.what()));
      }
      note_root(operation, args, from.workflows_);
      deliver(answered(id, request, std::move(outcome)));
    });
  }

  // -------------------------------------------------------------------------
  // slots of a pool held by a caller outside a run, on the I/O thread

  // Runs @p work on the scheduler's thread, where `stop` waits for it.
  auto post_write(std::function<void()> work) -> void {
    {
      auto const guard = std::lock_guard{writes_mutex_};
      ++writes_;
    }
    host_->post([this, work = std::move(work)] {
      try {
        work();
      } catch (...) { // NOLINT(bugprone-empty-catch): a lease that isn't written runs out by itself
      }
      {
        auto const guard = std::lock_guard{writes_mutex_};
        --writes_;
      }
      writes_done_.notify_all();
    });
  }

  // Gives back the slots, or the places in line, of @p requests. What isn't written here ends with its lease.
  auto release_slots(std::vector<std::string> requests) -> void {
    if (requests.empty()) {
      return;
    }
    post_write([this, requests = std::move(requests)] {
      for (auto const& request : requests) {
        static_cast<void>(host_->pools().release(request, runtime::utc_now()));
      }
    });
  }

  // At an orderly stop: the waiting callers leave the line, and the held slots run out with their leases, since what
  // the callers run goes on without this daemon.
  auto abandon_slots(std::vector<std::string> requests) -> void {
    if (requests.empty()) {
      return;
    }
    post_write(
        [this, requests = std::move(requests)] { static_cast<void>(host_->pools().abandon(requests, runtime::utc_now())); });
  }

  // Keeps the leases of every connected caller's requests, a third of a lease apart. Returns when to do it next.
  auto renew_slots() -> std::optional<std::chrono::steady_clock::time_point> {
    auto requests = std::vector<std::string>{};
    for (auto const& [id, to] : sessions_) {
      for (auto const& [request, held] : to.slots_) {
        requests.push_back(request);
      }
    }
    if (requests.empty()) {
      next_renewal_.reset();
      return std::nullopt;
    }
    auto const now   = std::chrono::steady_clock::now();
    auto const every = std::max(host_->lease_duration() / 3, std::chrono::milliseconds{1});
    if (next_renewal_ && now >= *next_renewal_) {
      post_write([this, requests = std::move(requests)] {
        for (auto const& request : requests) {
          auto const at = runtime::utc_now();
          static_cast<void>(host_->pools().renew(request, at, at + host_->lease_duration()));
        }
      });
      next_renewal_.reset();
    }
    if (!next_renewal_) {
      next_renewal_ = now + every;
    }
    return next_renewal_;
  }

  auto pool_request(std::uint64_t id, session& to, wire::request const& message) -> void {
    auto const answer = [&](std::expected<std::string, failure> outcome) {
      send(to, wire::response{.id_ = message.id_, .outcome_ = std::move(outcome)});
    };
    // A slot is the owner's resource, like a hold on the daemon.
    if (to.uid_ != ::geteuid()) {
      answer(std::unexpected(failure{.code_         = wire::status::unsupported,
                                     .message_      = std::format("only the daemon's own uid may call {}", message.op_),
                                     .details_json_ = "{}"}));
      return;
    }
    if (message.op_ == "pool.acquire") {
      pool_acquire(id, to, message);
      return;
    }
    auto args = arguments::parse(message.args_json_, {"request_id"});
    if (!args) {
      answer(std::unexpected(args.error()));
      return;
    }
    auto request_id = args->text("request_id", true);
    if (!request_id) {
      answer(std::unexpected(request_id.error()));
      return;
    }
    // A connection sees only its own requests; another's is not found, as an unknown one is.
    if (!to.slots_.contains(**request_id)) {
      answer(std::unexpected(not_found_message(std::format("no request for slots named {}", **request_id))));
      return;
    }
    to.open_.insert(message.id_);
    if (message.op_ == "pool.status") {
      post([this, id, request = message.id_, name = **request_id](reader& from) {
        auto state = from.pools_.state(name);
        auto item =
            answered(id, request, state ? pool_request_answer(name, *state) : std::unexpected(pool_failure(state.error())));
        if (!state && state.error().code() == store::error_code::not_found) {
          item.gone_ = name;
        }
        deliver(std::move(item));
      });
      return;
    }
    to.slots_.erase(**request_id);
    released_hold();
    post_write([this, id, request = message.id_, name = **request_id] {
      auto released = host_->pools().release(name, runtime::utc_now());
      deliver(answered(id, request,
                       released ? std::expected<std::string, failure>{R"({"released":true})"}
                                : std::unexpected(pool_failure(released.error()))));
    });
  }

  auto pool_acquire(std::uint64_t id, session& to, wire::request const& message) -> void {
    auto const answer = [&](failure refused) {
      send(to, wire::response{.id_ = message.id_, .outcome_ = std::unexpected(std::move(refused))});
    };
    auto args = arguments::parse(message.args_json_, {"uses", "label"});
    if (!args) {
      answer(args.error());
      return;
    }
    auto label = args->text("label", false);
    if (!label) {
      answer(label.error());
      return;
    }
    auto const document = json::document::parse(message.args_json_);
    auto const found    = document ? document->root().at_key("uses") : std::unexpected(document.error());
    auto const members  = found ? found->get_object() : std::unexpected(found.error());
    auto       uses     = std::vector<store::pool_use>{};
    if (members) {
      for (auto const& member : *members) {
        auto const slots = member.value_.get<std::int64_t>();
        if (!slots || *slots < 1 || *slots > std::int64_t{store::max_pool_slots}) {
          uses.clear();
          break;
        }
        uses.push_back({.pool_ = std::string{member.key_}, .slots_ = static_cast<std::uint32_t>(*slots)});
      }
    }
    if (uses.empty() || uses.size() > max_pools_per_request) {
      answer(invalid(std::format("arg \"uses\" is an object of 1 to {} pool names to slots", max_pools_per_request)));
      return;
    }
    if (to.slots_.size() >= max_holds_per_connection) {
      answer(failure{.code_    = wire::status::resource_exhausted,
                     .message_ = std::format("a connection may make at most {} requests for slots", max_holds_per_connection),
                     .details_json_ = "{}"});
      return;
    }
    auto const name = std::format("slot-{}", crypto::random_hex_token());
    auto const text = label->value_or(std::string{});
    to.slots_.emplace(name, hold{.reason_ = text, .since_ = runtime::utc_now()});
    to.open_.insert(message.id_);
    post_write([this, id, request = message.id_, name, text, uses = std::move(uses)] {
      auto const at    = runtime::utc_now();
      auto       state = host_->pools().request(store::pool_request{
          .holder_id_ = name, .label_ = text, .uses_ = uses, .now_ = at, .lease_expires_at_ = at + host_->lease_duration()});
      if (state) {
        // While its connection lives, a stall of this process never costs the caller its slot or its place.
        if (auto attended = host_->pools().attend(name, host_->lease_duration()); !attended) {
          state = std::unexpected(std::move(attended.error()));
        }
      }
      auto item = answered(id, request, state ? pool_request_answer(name, *state) : std::unexpected(pool_failure(state.error())));
      if (!state) {
        item.gone_ = name;
      }
      deliver(std::move(item));
    });
  }

  // -------------------------------------------------------------------------
  // a consumer's operations, on the I/O thread

  auto consumer_request(std::uint64_t id, session& to, wire::request const& message, consumer_operation const& operation)
      -> void {
    auto const answer = [&](failure value) {
      send(to, wire::response{.id_ = message.id_, .outcome_ = std::unexpected(std::move(value))});
    };
    if (options_.read_only_ && operation.kind_ != operation_kind::read) {
      answer(failure{
          .code_ = wire::status::unsupported, .message_ = "the socket serves read operations only", .details_json_ = "{}"});
      return;
    }
    switch (operation.kind_) {
    case operation_kind::read:
      to.open_.insert(message.id_);
      post([this, id, request = message.id_, principal = to.principal_, args = message.args_json_,
            handler = &operation.handler_](reader& from) {
        auto outcome = std::expected<std::string, failure>{};
        try {
          auto const context = detail::context_access::make(principal, std::nullopt, nullptr, from.workflows_);
          outcome            = checked_result((*handler)(context, args));
        } catch (std::exception const& thrown) {
          outcome = std::unexpected(internal(thrown.what()));
        }
        deliver(answered(id, request, std::move(outcome)));
      });
      return;
    case operation_kind::mutation: {
      // The key is checked before the handler runs; the handler keys its own writes.
      auto key = consumer_request_key(message.args_json_);
      if (!key) {
        answer(std::move(key.error()));
        return;
      }
      to.open_.insert(message.id_);
      {
        auto const guard = std::lock_guard{writes_mutex_};
        ++writes_;
      }
      host_->post([this, id, request = message.id_, principal = to.principal_, args = message.args_json_, key = std::move(*key),
                   handler = &operation.handler_] {
        auto outcome = std::expected<std::string, failure>{};
        try {
          auto const context = detail::context_access::make(principal, key, host_, host_->workflows());
          outcome            = checked_result((*handler)(context, args));
        } catch (std::exception const& thrown) {
          outcome = std::unexpected(internal(thrown.what()));
        }
        deliver(answered(id, request, std::move(outcome)));
        {
          auto const guard = std::lock_guard{writes_mutex_};
          --writes_;
        }
        writes_done_.notify_all();
      });
      return;
    }
    case operation_kind::stream: {
      auto& stream       = to.consumer_streams_[message.id_];
      stream.generation_ = ++to.streams_;
      stream.busy_       = true;
      post([this, id, request = message.id_, principal = to.principal_, args = message.args_json_, handler = &operation.stream_,
            generation = stream.generation_](reader& from) {
        auto opened = std::expected<std::shared_ptr<stream_poll>, failure>{};
        try {
          auto const context = detail::context_access::make(principal, std::nullopt, nullptr, from.workflows_);
          auto       poll    = (*handler)(context, args);
          if (!poll) {
            opened = std::unexpected(checked_failure(std::move(poll.error())));
          } else if (!*poll) {
            opened = std::unexpected(internal("the stream handler opened no poll"));
          } else {
            opened = std::make_shared<stream_poll>(std::move(*poll));
          }
        } catch (std::exception const& thrown) {
          opened = std::unexpected(internal(thrown.what()));
        }
        deliver(delivery{.session_    = id,
                         .request_    = request,
                         .response_   = std::nullopt,
                         .follow_     = false,
                         .step_       = {},
                         .first_step_ = false,
                         .generation_ = generation,
                         .opened_     = std::move(opened),
                         .polled_     = std::nullopt});
      });
      return;
    }
    }
  }

  auto dispatch_consumer_poll(std::uint64_t id, std::uint64_t request, consumer_stream& stream, std::string const& principal)
      -> void {
    stream.busy_  = true;
    stream.dirty_ = false;
    post([this, id, request, principal, poll = stream.poll_, generation = stream.generation_](reader& from) {
      auto step = std::expected<stream_step, failure>{};
      try {
        auto const context = detail::context_access::make(principal, std::nullopt, nullptr, from.workflows_);
        step               = (*poll)(context);
        if (step) {
          for (auto const& data : step->events_) {
            if (!json::document::parse(data)) {
              step = std::unexpected(internal("a stream event is not JSON"));
              break;
            }
          }
        }
      } catch (std::exception const& thrown) {
        step = std::unexpected(internal(thrown.what()));
      }
      deliver(delivery{.session_    = id,
                       .request_    = request,
                       .response_   = std::nullopt,
                       .follow_     = false,
                       .step_       = {},
                       .first_step_ = false,
                       .generation_ = generation,
                       .opened_     = std::nullopt,
                       .polled_     = std::move(step)});
    });
  }

  auto end_consumer_stream(session& to, std::uint64_t request, consumer_stream const& stream, wire::end_reason reason) -> void {
    send(to, wire::stream_end{.id_ = request, .reason_ = reason, .cursor_ = stream.sent_});
  }

  auto apply_consumer(delivery& item, session& to) -> void {
    auto at = to.consumer_streams_.find(item.request_);
    if (at == to.consumer_streams_.end() || at->second.generation_ != item.generation_) {
      return; // cancelled while the job ran, perhaps with its id reused since
    }
    auto& stream = at->second;
    stream.busy_ = false;
    if (item.opened_) {
      if (!*item.opened_) {
        send(to, wire::response{.id_ = item.request_, .outcome_ = std::unexpected(std::move(item.opened_->error()))});
        to.consumer_streams_.erase(at);
        return;
      }
      stream.poll_ = std::move(**item.opened_);
      dispatch_consumer_poll(item.session_, item.request_, stream, to.principal_); // the first poll, at once
      return;
    }
    auto& step = *item.polled_;
    if (!step) {
      end_consumer_stream(to, item.request_, stream, wire::end_reason::shutdown);
      to.consumer_streams_.erase(at);
      return;
    }
    auto const queued_before = to.output_.empty();
    for (auto& data : step->events_) {
      send(to, wire::event{.id_ = item.request_, .data_json_ = std::move(data)});
    }
    stream.sent_ += step->events_.size();
    stream.backlog_ = queued_before ? step->events_.size() : stream.backlog_ + step->events_.size();
    if (step->ended_) {
      end_consumer_stream(to, item.request_, stream, wire::end_reason::terminal);
      to.consumer_streams_.erase(at);
      return;
    }
    if (stream.backlog_ > options_.follow_queue_) {
      end_consumer_stream(to, item.request_, stream, wire::end_reason::lagging);
      to.consumer_streams_.erase(at);
      return;
    }
    if (step->more_ || stream.dirty_) {
      dispatch_consumer_poll(item.session_, item.request_, stream, to.principal_);
    }
  }

  // -------------------------------------------------------------------------
  // remote workers, on the I/O thread

  // Answers a claim on the read pool, which reads the earlier attempts' evidence.
  auto answer_claim(detail::ready_claim ready) -> void {
    post([this, ready = std::move(ready), lease = hub_->lease()](reader& from) {
      auto outcome = std::expected<std::string, failure>{};
      try {
        outcome = claim_result(from, ready.attempts_, lease);
      } catch (std::exception const& thrown) {
        outcome = std::unexpected(internal(thrown.what()));
      }
      deliver(answered(ready.session_, ready.request_, std::move(outcome)));
    });
  }

  auto worker_request(std::uint64_t id, session& to, wire::request const& message) -> void {
    auto const answer = [&](std::expected<std::string, failure> outcome) {
      send(to, wire::response{.id_ = message.id_, .outcome_ = std::move(outcome)});
    };
    if (!hub_) {
      answer(std::unexpected(failure{.code_         = wire::status::unsupported,
                                     .message_      = "this daemon accepts no remote contracts (serve --remote-contracts)",
                                     .details_json_ = "{}"}));
      return;
    }
    auto const& op       = message.op_;
    auto        document = json::document::parse(message.args_json_);
    if (!document || !document->root().get_object()) {
      answer(std::unexpected(invalid("args are not an object")));
      return;
    }
    auto const root   = document->root();
    auto const closed = [&](std::initializer_list<std::string_view> accepted) -> std::optional<failure> {
      for (auto const& member : *root.get_object()) {
        if (!std::ranges::contains(accepted, member.key_)) {
          return invalid(std::format("unknown arg \"{}\"", member.key_));
        }
      }
      return std::nullopt;
    };
    if (op == "worker.register") {
      if (auto refused = closed({"worker", "contracts"})) {
        answer(std::unexpected(*refused));
        return;
      }
      auto name      = root.at_key("worker").and_then([](json::value found) { return found.get<std::string>(); });
      auto contracts = std::vector<std::string>{};
      if (auto list = root.at_key("contracts").and_then([](json::value found) { return found.get_array(); })) {
        for (auto const item : *list) {
          if (auto text = item.get<std::string>()) {
            contracts.push_back(std::move(*text));
          }
        }
      }
      if (!name || name->empty()) {
        answer(std::unexpected(invalid("missing arg \"worker\"")));
        return;
      }
      auto const names = contracts;
      if (auto registered = hub_->register_worker(id, std::move(*name), std::move(contracts)); !registered) {
        answer(std::unexpected(invalid(registered.error())));
        return;
      }
      auto out = json::writer{};
      out.begin_object().key("contracts").begin_array();
      for (auto const& contract : names) {
        out.value(contract);
      }
      out.end_array().key("lease_ms").value(static_cast<std::uint64_t>(hub_->lease().count())).end_object();
      answer(finished(out));
      return;
    }
    if (!hub_->registered(id)) {
      answer(std::unexpected(invalid("call worker.register first")));
      return;
    }
    if (op == "activity.claim") {
      if (auto refused = closed({"max", "wait_ms"})) {
        answer(std::unexpected(*refused));
        return;
      }
      auto const max  = root.at_key("max").and_then([](json::value found) { return found.get<std::uint64_t>(); }).value_or(1);
      auto const wait = root.at_key("wait_ms").and_then([](json::value found) { return found.get<std::uint64_t>(); }).value_or(0);
      if (max == 0 || max > max_claim_attempts || wait > max_claim_wait_ms) {
        answer(std::unexpected(
            invalid(std::format("max is 1 to {}, and wait_ms at most {}", max_claim_attempts, max_claim_wait_ms))));
        return;
      }
      to.open_.insert(message.id_);
      if (auto ready = hub_->claim(id, message.id_, static_cast<std::size_t>(max), std::chrono::milliseconds{wait})) {
        answer_claim(std::move(*ready));
      }
      return;
    }
    auto const fence_of = [&]() -> std::expected<detail::fence, failure> {
      if (op == "activity.heartbeat") {
        return parse_fence(root);
      }
      auto nested = root.at_key("fence");
      if (!nested) {
        return std::unexpected(invalid("missing arg \"fence\""));
      }
      return parse_fence(*nested);
    }();
    if (!fence_of) {
      answer(std::unexpected(fence_of.error()));
      return;
    }
    if (op == "activity.heartbeat") {
      if (auto refused = closed({"activity_id", "attempt_id", "lease_generation"})) {
        answer(std::unexpected(*refused));
        return;
      }
      auto beat = hub_->heartbeat(id, *fence_of);
      if (!beat) {
        answer(std::unexpected(fenced("heartbeat")));
        return;
      }
      answer(beat->stop_ ? std::string{R"({"stop":true,"reason":"control"})"} : std::string{R"({"stop":false})"});
      return;
    }
    if (op == "activity.complete") {
      if (auto refused = closed({"fence", "result"})) {
        answer(std::unexpected(*refused));
        return;
      }
      auto result = root.at_key("result");
      auto text   = result ? json::minify(*result) : std::expected<std::string, json::error>{std::unexpected(result.error())};
      if (!text) {
        answer(std::unexpected(invalid("missing arg \"result\"")));
        return;
      }
      auto settled = hub_->settle(id, *fence_of,
                                  activity::execution_result{.status_        = activity::execution_status::succeeded,
                                                             .result_json_   = *text,
                                                             .error_class_   = {},
                                                             .error_message_ = {},
                                                             .error_json_    = std::nullopt,
                                                             .retry_after_   = std::nullopt},
                                  crypto::sha256_hex("complete\n" + *text));
      answer(settled ? std::expected<std::string, failure>{std::format(R"({{"repeated":{}}})", *settled)}
                     : std::unexpected(fenced("complete")));
      return;
    }
    if (op == "activity.fail") {
      if (auto refused = closed({"fence", "error_class", "message", "error", "retryable"})) {
        answer(std::unexpected(*refused));
        return;
      }
      auto error_class = root.at_key("error_class").and_then([](json::value found) { return found.get<std::string>(); });
      auto text        = root.at_key("message").and_then([](json::value found) { return found.get<std::string>(); });
      auto retryable   = root.at_key("retryable").and_then([](json::value found) { return found.get<bool>(); }).value_or(false);
      if (!error_class || error_class->empty() || !text) {
        answer(std::unexpected(invalid("error_class and message are strings")));
        return;
      }
      // The error, as a workflow sees it: the worker's own, or one built from the class and message.
      auto error_json = std::string{};
      if (auto given = root.at_key("error")) {
        auto minified = json::minify(*given);
        if (!minified || given->type() != json::value_type::object) {
          answer(std::unexpected(invalid("error is an object")));
          return;
        }
        error_json = std::move(*minified);
      } else {
        auto built = json::writer{};
        built.begin_object().key("code").value(*error_class).key("message").value(*text).key("retryable").value(retryable);
        error_json = built.end_object().finish().value_or("{}");
      }
      auto const digest  = crypto::sha256_hex(std::format("fail\n{}\n{}\n{}", *error_class, *text, error_json));
      auto       settled = hub_->settle(id, *fence_of,
                                        activity::execution_result{.status_        = activity::execution_status::failed,
                                                                   .result_json_   = std::nullopt,
                                                                   .error_class_   = std::move(*error_class),
                                                                   .error_message_ = std::move(*text),
                                                                   .error_json_    = std::move(error_json),
                                                                   .retry_after_   = std::nullopt},
                                        digest);
      answer(settled ? std::expected<std::string, failure>{std::format(R"({{"repeated":{}}})", *settled)}
                     : std::unexpected(fenced("fail")));
      return;
    }
    // activity.evidence: published through the attempt's own publisher, on the scheduler's thread.
    if (auto refused = closed({"fence", "kind", "operation_key", "content", "terminal"})) {
      answer(std::unexpected(*refused));
      return;
    }
    auto kind     = root.at_key("kind").and_then([](json::value found) { return found.get<std::string>(); });
    auto key      = root.at_key("operation_key").and_then([](json::value found) { return found.get<std::string>(); });
    auto terminal = root.at_key("terminal").and_then([](json::value found) { return found.get<bool>(); }).value_or(false);
    auto content  = root.at_key("content");
    auto text     = content ? json::minify(*content) : std::expected<std::string, json::error>{std::unexpected(content.error())};
    if (!kind || (*kind != "intent" && *kind != "checkpoint" && *kind != "evidence") || !key || key->empty() || !text) {
      answer(std::unexpected(invalid("kind is intent, checkpoint or evidence; operation_key a string; content a JSON value")));
      return;
    }
    auto held = hub_->held(id, *fence_of);
    if (!held) {
      answer(std::unexpected(fenced("evidence")));
      return;
    }
    to.open_.insert(message.id_);
    {
      auto const guard = std::lock_guard{writes_mutex_};
      ++writes_;
    }
    host_->post([this, id, request = message.id_, attempt = *held, kind = *kind, key = *key, text = *text, terminal] {
      auto outcome = std::expected<std::string, failure>{};
      try {
        auto publisher =
            extension::evidence_publisher{host_->activities(), attempt->context_, [this] { return host_->new_identifier(); }};
        auto const now       = runtime::utc_now();
        auto       published = kind == "intent"       ? publisher.publish_intent(key, text, now)
                               : kind == "checkpoint" ? publisher.publish_checkpoint(key, text, now)
                                                      : publisher.publish_evidence(key, text, terminal, std::nullopt, now);
        if (published) {
          outcome = std::format(R"({{"repeated":{}}})", published->replayed_);
        } else if (published.error().code() == store::error_code::conflict ||
                   published.error().code() == store::error_code::invalid_state) {
          outcome = std::unexpected(failure{
              .code_ = wire::status::conflict, .message_ = std::string{published.error().message()}, .details_json_ = "{}"});
        } else {
          outcome = std::unexpected(invalid(std::string{published.error().message()}));
        }
      } catch (std::exception const& thrown) {
        outcome = std::unexpected(internal(thrown.what()));
      }
      deliver(answered(id, request, std::move(outcome)));
      {
        auto const guard = std::lock_guard{writes_mutex_};
        --writes_;
      }
      writes_done_.notify_all();
    });
  }

  // Answers the claims the hub has made ready, and those whose wait passed (empty). Returns when the next wait passes.
  auto serve_claims() -> std::optional<std::chrono::steady_clock::time_point> {
    if (!hub_) {
      return std::nullopt;
    }
    for (auto& ready : hub_->take_ready()) {
      answer_claim(std::move(ready));
    }
    auto [expired, next] = hub_->expire(std::chrono::steady_clock::now());
    for (auto& empty : expired) {
      if (auto found = sessions_.find(empty.session_); found != sessions_.end()) {
        found->second.open_.erase(empty.request_);
        send(found->second, wire::response{.id_ = empty.request_, .outcome_ = std::string{R"({"attempts":[]})"}});
      }
    }
    return next;
  }

  auto dispatch_follow(std::uint64_t id, std::uint64_t request, follower& follow, std::string const& principal, bool first)
      -> void {
    follow.busy_  = true;
    follow.dirty_ = false;
    post([this, id, request, principal, run_id = follow.run_id_, cursor = follow.cursor_, until = follow.until_settled_, first,
          generation = follow.generation_](reader& from) {
      auto step = std::expected<follow_step, failure>{};
      try {
        if (first) {
          if (auto owned = owned_run(from, principal, run_id); !owned) {
            step = std::unexpected(owned.error());
          }
          note_root("run.follow", std::format(R"json({{"run_id":"{}"}})json", run_id), from.workflows_);
        }
        if (step) {
          step = follow_once(from, run_id, cursor, until);
        }
      } catch (std::exception const& thrown) {
        step = std::unexpected(internal(thrown.what()));
      }
      deliver(delivery{.session_    = id,
                       .request_    = request,
                       .response_   = std::nullopt,
                       .follow_     = true,
                       .step_       = std::move(step),
                       .first_step_ = first,
                       .generation_ = generation,
                       .opened_     = std::nullopt,
                       .polled_     = std::nullopt});
    });
  }

  auto end_stream(session& to, std::uint64_t request, follower const& follow, wire::end_reason reason) -> void {
    send(to, wire::stream_end{.id_ = request, .reason_ = reason, .cursor_ = follow.cursor_});
  }

  auto apply(delivery& item) -> void {
    auto found = sessions_.find(item.session_);
    if (found == sessions_.end()) {
      return; // the connection closed while the job ran
    }
    auto& to = found->second;
    if (item.gone_ && to.slots_.erase(*item.gone_) != 0) {
      released_hold();
    }
    if (item.opened_ || item.polled_) {
      apply_consumer(item, to);
      return;
    }
    if (!item.follow_) {
      to.open_.erase(item.request_);
      if (!to.closing_) {
        send(to, *item.response_);
      }
      return;
    }
    auto at = to.followers_.find(item.request_);
    if (at == to.followers_.end() || at->second.generation_ != item.generation_) {
      return; // cancelled while the job ran, perhaps with its id reused since
    }
    auto& follow = at->second;
    follow.busy_ = false;
    if (!item.step_) {
      if (item.first_step_) {
        send(to, wire::response{.id_ = item.request_, .outcome_ = std::unexpected(item.step_.error())});
      } else {
        end_stream(to, item.request_, follow, wire::end_reason::shutdown);
      }
      to.followers_.erase(at);
      return;
    }
    auto const queued_before = to.output_.empty();
    for (auto& data : item.step_->events_) {
      send(to, wire::event{.id_ = item.request_, .data_json_ = std::move(data)});
    }
    follow.cursor_  = item.step_->cursor_;
    follow.backlog_ = queued_before ? item.step_->events_.size() : follow.backlog_ + item.step_->events_.size();
    if (item.step_->settled_) {
      end_stream(to, item.request_, follow, wire::end_reason::terminal);
      to.followers_.erase(at);
      return;
    }
    if (follow.backlog_ > options_.follow_queue_) {
      end_stream(to, item.request_, follow, wire::end_reason::lagging);
      to.followers_.erase(at);
      return;
    }
    if (item.step_->more_ || follow.dirty_) {
      dispatch_follow(item.session_, item.request_, follow, to.principal_, false);
    }
  }

  auto receive(std::uint64_t id, session& to) -> void {
    auto buffer = std::array<char, 64 * 1024>{};
    while (true) {
      auto const read = ::read(to.descriptor_, buffer.data(), buffer.size());
      if (read > 0) {
        to.reader_.feed(std::string_view{buffer.data(), static_cast<std::size_t>(read)});
        continue;
      }
      if (read == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        close(id);
        return;
      }
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    while (!to.closing_) {
      auto body = to.reader_.next();
      if (!body) {
        refuse(to, wire::status::protocol, std::string{body.error().message()});
        return;
      }
      if (!*body) {
        return;
      }
      auto message = wire::parse_client_message(**body);
      if (!message) {
        refuse(to, wire::status::protocol, std::string{message.error().message()});
        return;
      }
      if (!to.greeted_) {
        handshake(id, to, *message);
        continue;
      }
      if (auto const* asked = std::get_if<wire::request>(&*message)) {
        request(id, to, *asked);
      } else if (auto const* stop = std::get_if<wire::cancel>(&*message)) {
        if (auto at = to.followers_.find(stop->id_); at != to.followers_.end()) {
          end_stream(to, stop->id_, at->second, wire::end_reason::cancelled);
          to.followers_.erase(at);
        } else if (auto open = to.consumer_streams_.find(stop->id_); open != to.consumer_streams_.end()) {
          end_consumer_stream(to, stop->id_, open->second, wire::end_reason::cancelled);
          to.consumer_streams_.erase(open);
        }
      } else {
        refuse(to, wire::status::protocol, "hello was already received");
      }
    }
  }

  auto flush(std::uint64_t id, session& to) -> bool {
    while (!to.output_.empty()) {
      auto const written = ::send(to.descriptor_, to.output_.data(), to.output_.size(),
                                  0
#if defined(MSG_NOSIGNAL)
                                      | MSG_NOSIGNAL
#endif
      );
      if (written > 0) {
        to.output_.erase(0, static_cast<std::size_t>(written));
        continue;
      }
      if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        return true;
      }
      close(id);
      return false;
    }
    for (auto& [request, follow] : to.followers_) {
      follow.backlog_ = 0;
    }
    for (auto& [request, stream] : to.consumer_streams_) {
      stream.backlog_ = 0;
    }
    if (to.closing_) {
      close(id);
      return false;
    }
    return true;
  }

  auto close(std::uint64_t id) -> void {
    auto found = sessions_.find(id);
    if (found == sessions_.end()) {
      return;
    }
    ::close(found->second.descriptor_);
    connections_changed(-1.0);
    auto const held  = !found->second.holds_.empty() || !found->second.slots_.empty();
    auto       slots = std::vector<std::string>{};
    for (auto const& [request, asked] : found->second.slots_) {
      slots.push_back(request);
    }
    sessions_.erase(found); // destroys the followers' notifier subscriptions, here on the I/O thread
    // A hold lives no longer than its connection: closing releases every hold it took, and its slots.
    if (held) {
      released_hold();
    }
    release_slots(std::move(slots));
    if (hub_) {
      hub_->disconnect(id); // what a worker held is lost at once
    }
  }

  auto accept() -> void {
    while (true) {
      auto const descriptor = ::accept(listener_, nullptr, nullptr);
      if (descriptor < 0) {
        return;
      }
      ::fcntl(descriptor, F_SETFD, FD_CLOEXEC);
#if defined(SO_NOSIGPIPE)
      auto const on = 1;
      ::setsockopt(descriptor, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
      // Another uid is closed before a byte is read.
      auto const uid = peer_uid(descriptor);
      if (!uid || *uid != ::geteuid() || !set_nonblocking(descriptor)) {
        ::close(descriptor);
        continue;
      }
      sessions_.emplace(next_session_++, session{.descriptor_       = descriptor,
                                                 .reader_           = wire::frame_reader{options_.max_frame_bytes_},
                                                 .output_           = {},
                                                 .greeted_          = false,
                                                 .closing_          = false,
                                                 .principal_        = {},
                                                 .open_             = {},
                                                 .followers_        = {},
                                                 .streams_          = 0,
                                                 .consumer_streams_ = {},
                                                 .uid_              = *uid,
                                                 .holds_            = {},
                                                 .slots_            = {},
                                                 .timings_          = {}});
      connections_changed(1.0);
    }
  }

  auto drain_inbox() -> void {
    auto byte = std::array<char, 256>{};
    while (::read(wake_[0], byte.data(), byte.size()) > 0) {
    }
    auto items = std::deque<delivery>{};
    auto woken = std::set<std::pair<std::uint64_t, std::uint64_t>>{};
    {
      auto const guard = std::lock_guard{inbox_mutex_};
      items.swap(deliveries_);
      woken.swap(hints_);
    }
    for (auto const& [id, request] : woken) {
      if (auto found = sessions_.find(id); found != sessions_.end()) {
        if (auto at = found->second.followers_.find(request); at != found->second.followers_.end()) {
          at->second.dirty_ = true;
        }
      }
    }
    for (auto& item : items) {
      apply(item);
    }
  }

  auto dispatch_dirty() -> void {
    for (auto& [id, to] : sessions_) {
      if (to.closing_) {
        continue;
      }
      for (auto& [request, follow] : to.followers_) {
        if (follow.dirty_ && !follow.busy_) {
          dispatch_follow(id, request, follow, to.principal_, false);
        }
      }
      for (auto& [request, stream] : to.consumer_streams_) {
        if (stream.dirty_ && !stream.busy_ && stream.poll_) {
          dispatch_consumer_poll(id, request, stream, to.principal_);
        }
      }
    }
  }

  auto mark_all_dirty() -> void {
    for (auto& [id, to] : sessions_) {
      for (auto& [request, follow] : to.followers_) {
        follow.dirty_ = true;
      }
      for (auto& [request, stream] : to.consumer_streams_) {
        stream.dirty_ = true;
      }
    }
  }

  // -------------------------------------------------------------------------
  // idle retirement, on the I/O thread

  // How often the idle check looks again while it waits on the runtime, which doesn't wake this thread.
  static constexpr auto idle_recheck = std::chrono::milliseconds{250};

  // Steps 1 and 2 of retiring. The socket path goes first, so no new client can connect, and then the connections
  // already queued are accepted, so each hears `retiring` instead of losing its request with the listener.
  auto retire_now() -> void {
    if (retiring_.load()) {
      return;
    }
    auto status = std::error_code{};
    std::filesystem::remove(socket_, status);
    accept();
    ::close(listener_);
    listener_closed_ = true;
    for (auto& [id, to] : sessions_) {
      for (auto const& [request, follow] : to.followers_) {
        end_stream(to, request, follow, wire::end_reason::shutdown);
      }
      to.followers_.clear();
      for (auto const& [request, stream] : to.consumer_streams_) {
        end_consumer_stream(to, request, stream, wire::end_reason::shutdown);
      }
      to.consumer_streams_.clear();
    }
    {
      auto const guard = std::lock_guard{retire_mutex_};
      retiring_.store(true);
    }
    retired_.notify_all();
  }

  // Why the daemon is not retiring now, the first conjunct of the idle check that fails, and while it waits
  // out its cooldown, when that ends. Keeps `quiet_since_` as the check does.
  struct stay {
    std::string_view                                     reason_; // `none` once the cooldown has passed
    std::optional<std::chrono::steady_clock::time_point> due_{};  // while `within_cooldown`
  };

  auto stay_reason(std::chrono::steady_clock::time_point now) -> stay {
    if (retiring_.load()) {
      return {.reason_ = "retiring"};
    }
    if (!options_.idle_exit_) {
      return {.reason_ = "long_running"};
    }
    // A consumer's open stream counts as a request in flight; an engine follow doesn't.
    auto open = std::size_t{};
    for (auto const& [id, to] : sessions_) {
      open += to.open_.size() + to.consumer_streams_.size();
    }
    auto writing = false;
    {
      auto const guard = std::lock_guard{writes_mutex_};
      writing          = writes_ != 0;
    }
    // A worker's claim that waits for work is an idle connection, not a request in flight.
    if (writing || open > (hub_ ? hub_->waiting_claims() : 0U)) {
      quiet_since_.reset();
      return {.reason_ = "request_in_flight"};
    }
    if (!quiet_since_) {
      quiet_since_ = now;
    }
    auto const engine = host_->idle();
    if (engine.reason_ == runtime::busy_reason::armed_timer) {
      return {.reason_ = "armed_timer"};
    }
    if (engine.reason_ != runtime::busy_reason::none || !engine.since_) {
      return {.reason_ = "active_work"};
    }
    if (holds() != 0) {
      return {.reason_ = "held"};
    }
    // The cooldown runs from when the last conjunct turned true.
    auto from = std::max(*engine.since_, *quiet_since_);
    if (unheld_since_) {
      from = std::max(from, *unheld_since_);
    }
    auto const due = from + *options_.idle_exit_;
    if (now >= due) {
      return {.reason_ = "none"};
    }
    return {.reason_ = "within_cooldown", .due_ = due};
  }

  // The idle conjunction: no request in flight, the runtime idle (`runtime::idle`) and no hold, all for the whole
  // cooldown. Retires when it holds; otherwise returns when to look again, or none when there is no need.
  auto check_idle() -> std::optional<std::chrono::steady_clock::time_point> {
    if (!options_.idle_exit_ || retiring_.load()) {
      return std::nullopt;
    }
    auto const now     = std::chrono::steady_clock::now();
    auto const staying = stay_reason(now);
    if (staying.reason_ == "none") {
      retire_now();
      return std::nullopt;
    }
    if (staying.due_) {
      return std::min(*staying.due_, now + idle_recheck);
    }
    return now + idle_recheck;
  }

  // -------------------------------------------------------------------------
  // the daemon's own operations, on the I/O thread

  auto holds() const -> std::size_t {
    auto count = std::size_t{};
    for (auto const& [id, to] : sessions_) {
      count += to.holds_.size() + to.slots_.size();
    }
    return count;
  }

  // A hold went away; when it was the last, the cooldown starts from now, like any other conjunct turning true.
  auto released_hold() -> void {
    if (holds() == 0) {
      unheld_since_ = std::chrono::steady_clock::now();
    }
  }

  auto daemon_status() -> std::expected<std::string, failure> {
    auto const now     = std::chrono::steady_clock::now();
    auto const staying = stay_reason(now);
    auto const millis  = [](auto duration) {
      return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());
    };
    auto out = json::writer{};
    out.begin_object();
    out.key("server").value(server_name_).key("engine").value(engine_version_).key("contracts").value(contracts_);
    out.key("pid").value(static_cast<std::int64_t>(::getpid()));
    out.key("mode").value(options_.idle_exit_ ? "on_demand" : "long_running");
    out.key("idle_exit_ms");
    if (options_.idle_exit_) {
      out.value(millis(*options_.idle_exit_));
    } else {
      out.null();
    }
    out.key("uptime_ms").value(millis(now - started_));
    out.key("reason").value(staying.reason_);
    if (staying.due_) {
      out.key("retires_in_ms").value(millis(*staying.due_ - now));
    }
    out.key("connections").value(static_cast<std::uint64_t>(sessions_.size()));
    // Every connection's holds, oldest first.
    auto listed = std::vector<std::tuple<store::timestamp, std::string_view, std::string_view, hold const*>>{};
    for (auto const& [id, to] : sessions_) {
      for (auto const& [hold_id, held] : to.holds_) {
        listed.emplace_back(held.since_, hold_id, to.principal_, &held);
      }
      for (auto const& [request, held] : to.slots_) {
        listed.emplace_back(held.since_, request, to.principal_, &held);
      }
    }
    std::ranges::sort(listed, {}, [](auto const& entry) { return std::pair{std::get<0>(entry), std::get<1>(entry)}; });
    out.key("holds").begin_array();
    for (auto const& [since, hold_id, holder, held] : listed) {
      out.begin_object().key("id").value(hold_id).key("reason").value(held->reason_);
      out.key("principal").value(holder).key("since").value(timestamp_text(since)).end_object();
    }
    out.end_array().end_object();
    return finished(out);
  }

  auto daemon_request(session& to, wire::request const& message) -> std::expected<std::string, failure> {
    auto const& op = message.op_;
    if (op == "daemon.status") {
      if (auto args = arguments::parse(message.args_json_, {}); !args) {
        return std::unexpected(args.error());
      }
      return daemon_status();
    }
    // Stopping and holding spend the owner's resources: only the daemon's own uid may, whatever its scope. Every peer
    // admitted today has that uid; this keeps the rule should another uid ever be admitted.
    if (to.uid_ != ::geteuid()) {
      return std::unexpected(failure{.code_         = wire::status::unsupported,
                                     .message_      = std::format("only the daemon's own uid may call {}", op),
                                     .details_json_ = "{}"});
    }
    if (op == "daemon.stop") {
      if (auto args = arguments::parse(message.args_json_, {}); !args) {
        return std::unexpected(args.error());
      }
      // The caller retires the daemon once this answer is queued, so the caller hears it before any `end` frame.
      return std::string{R"({"retiring":true})"};
    }
    if (op == "daemon.hold") {
      auto args = arguments::parse(message.args_json_, {"reason"});
      if (!args) {
        return std::unexpected(args.error());
      }
      auto reason = args->text("reason", false);
      if (!reason) {
        return std::unexpected(reason.error());
      }
      auto text = reason->value_or(std::string{});
      if (text.size() > max_hold_reason_bytes) {
        return std::unexpected(invalid(std::format("arg \"reason\" is longer than {} bytes", max_hold_reason_bytes)));
      }
      if (to.holds_.size() >= max_holds_per_connection) {
        return std::unexpected(
            failure{.code_         = wire::status::resource_exhausted,
                    .message_      = std::format("a connection may take at most {} holds", max_holds_per_connection),
                    .details_json_ = "{}"});
      }
      auto hold_id = std::format("hold-{}", next_hold_++);
      to.holds_.emplace(hold_id, hold{.reason_ = std::move(text), .since_ = runtime::utc_now()});
      auto out = json::writer{};
      out.begin_object().key("hold_id").value(hold_id).end_object();
      return finished(out);
    }
    // daemon.release
    auto args = arguments::parse(message.args_json_, {"hold_id"});
    if (!args) {
      return std::unexpected(args.error());
    }
    auto hold_id = args->text("hold_id", true);
    if (!hold_id) {
      return std::unexpected(hold_id.error());
    }
    // A connection releases only its own holds; another's is not found, as an unknown one is.
    auto const found = to.holds_.find(**hold_id);
    if (found == to.holds_.end()) {
      return std::unexpected(not_found_message(std::format("hold {} is not held by this connection", **hold_id)));
    }
    to.holds_.erase(found);
    released_hold();
    return std::string{R"({"released":true})"};
  }

  auto io_thread() -> void {
    auto next_scan  = std::chrono::steady_clock::now() + options_.follow_fallback_;
    auto next_claim = std::optional<std::chrono::steady_clock::time_point>{};
    auto next_idle  = check_idle();
    while (!stopping_.load()) {
      auto polled = std::vector<::pollfd>{{.fd = wake_[0], .events = POLLIN, .revents = 0},
                                          {.fd = retiring_.load() ? -1 : listener_, .events = POLLIN, .revents = 0}};
      auto ids    = std::vector<std::uint64_t>{};
      for (auto& [id, to] : sessions_) {
        auto events = static_cast<short>(to.closing_ ? 0 : POLLIN);
        if (!to.output_.empty()) {
          events = static_cast<short>(events | POLLOUT);
        }
        polled.push_back({.fd = to.descriptor_, .events = events, .revents = 0});
        ids.push_back(id);
      }
      auto until = next_claim ? std::min(next_scan, *next_claim) : next_scan;
      if (next_idle) {
        until = std::min(until, *next_idle);
      }
      auto const wait = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
      if (::poll(polled.data(), static_cast<::nfds_t>(polled.size()), static_cast<int>(std::clamp<long long>(wait, 0, 1000))) <
              0 &&
          errno != EINTR) {
        break;
      }
      if (stopping_.load()) {
        break;
      }
      if ((polled[0].revents & POLLIN) != 0) {
        drain_inbox();
      }
      // A daemon whose scheduler ended on an error moves no run: retire, so that the next one recovers. A scheduler
      // may also be started after the server.
      auto const scheduling = host_->running();
      watches_scheduler_    = watches_scheduler_ || scheduling;
      if (retire_requested_.load() || (watches_scheduler_ && !scheduling)) {
        retire_now();
      }
      if (!retiring_.load() && (polled[1].revents & POLLIN) != 0) {
        accept();
      }
      for (std::size_t index = 0; index < ids.size(); ++index) {
        auto const revents = polled[index + 2].revents;
        auto       found   = sessions_.find(ids[index]);
        if (found == sessions_.end() || revents == 0) {
          continue;
        }
        if ((revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
          receive(ids[index], found->second);
        }
      }
      if (std::chrono::steady_clock::now() >= next_scan) {
        mark_all_dirty();
        next_scan = std::chrono::steady_clock::now() + options_.follow_fallback_;
      }
      dispatch_dirty();
      next_claim   = serve_claims();
      auto renewal = renew_slots();
      for (auto const id : ids) {
        if (auto found = sessions_.find(id); found != sessions_.end()) {
          flush(id, found->second);
        }
      }
      // Sessions accepted this round have nothing to flush yet; a session closing with output flushes above.
      // Retiring here queues `end` frames; the next round polls for output and flushes them.
      next_idle = check_idle();
      if (renewal) {
        next_idle = next_idle ? std::min(*next_idle, *renewal) : *renewal;
      }
    }
    shutdown_sessions();
  }

  // Ends every stream with `shutdown` and its cursor, best effort, and closes every connection.
  auto shutdown_sessions() -> void {
    auto slots = std::vector<std::string>{};
    for (auto& [id, to] : sessions_) {
      for (auto const& [request, asked] : to.slots_) {
        slots.push_back(request);
      }
      for (auto const& [request, follow] : to.followers_) {
        end_stream(to, request, follow, wire::end_reason::shutdown);
      }
      to.followers_.clear();
      for (auto const& [request, stream] : to.consumer_streams_) {
        end_consumer_stream(to, request, stream, wire::end_reason::shutdown);
      }
      to.consumer_streams_.clear();
      for (auto const request : to.open_) {
        send(to, wire::response{.id_      = request,
                                .outcome_ = std::unexpected(failure{.code_         = wire::status::unavailable,
                                                                    .message_      = "the daemon is stopping",
                                                                    .details_json_ = "{}"})});
      }
      auto const deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{500};
      while (!to.output_.empty() && std::chrono::steady_clock::now() < deadline) {
        auto const written = ::send(to.descriptor_, to.output_.data(), to.output_.size(),
                                    0
#if defined(MSG_NOSIGNAL)
                                        | MSG_NOSIGNAL
#endif
        );
        if (written > 0) {
          to.output_.erase(0, static_cast<std::size_t>(written));
        } else if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
          auto out = ::pollfd{.fd = to.descriptor_, .events = POLLOUT, .revents = 0};
          ::poll(&out, 1, 50);
        } else {
          break;
        }
      }
      ::close(to.descriptor_);
      if (hub_) {
        hub_->disconnect(id);
      }
    }
    sessions_.clear();
    abandon_slots(std::move(slots));
  }
};

/// @endcond

// ---------------------------------------------------------------------------
// server

server::server(std::unique_ptr<state> started) noexcept : _state(std::move(started)) {
}

auto server::start(runtime::runtime& host, daemon_lock const& lock, serve_options options) -> std::expected<server, error> {
  if (options.max_frame_bytes_ == 0 || options.max_frame_bytes_ > wire::max_frame_bytes_ceiling) {
    return std::unexpected(
        error{error_code::invalid, std::format("the frame limit must be from 1 byte through {}", wire::max_frame_bytes_ceiling)});
  }
  if (options.max_in_flight_ == 0 || options.read_threads_ == 0 || options.follow_queue_ == 0 ||
      options.follow_fallback_ <= std::chrono::milliseconds::zero()) {
    return std::unexpected(
        error{error_code::invalid, "in-flight requests, read threads, the follow queue and the fallback must be positive"});
  }
  if (options.read_only_ && options.workers_) {
    return std::unexpected(error{error_code::invalid, "a read-only server cannot serve remote workers"});
  }
  // Each read thread opens a connection of its own, which may write.
  if (host.read_only()) {
    return std::unexpected(error{error_code::invalid, "a daemon cannot serve a database opened for reading only"});
  }
  if (auto checked = check_operations(options.operations_); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  auto const database = host.database().path();
  if (database.empty() || database == ":memory:") {
    return std::unexpected(error{error_code::invalid, "a daemon serves a database file, not an in-memory database"});
  }
  if (std::filesystem::weakly_canonical(lock.database()) != std::filesystem::weakly_canonical(database)) {
    return std::unexpected(error{error_code::invalid,
                                 std::format("the daemon lock is for {}, not {}", lock.database().string(), database.string())});
  }
  auto s                = std::make_unique<state>();
  s->host_              = &host;
  s->watches_scheduler_ = host.running();
  s->database_          = database;
  s->socket_            = options.socket_.empty() ? socket_path(database) : options.socket_;
  s->options_           = std::move(options);
  if (s->options_.workers_) {
    s->hub_ = s->options_.workers_->_hub;
  }
  for (auto const& operation : s->options_.operations_) {
    s->consumers_.emplace(operation.name_, &operation);
  }
  s->engine_version_ = version::to_string(version::current);
  s->server_name_    = s->options_.server_.empty() ? std::format("centurion-engine {}", s->engine_version_) : s->options_.server_;
  s->contracts_      = contracts_digest(host.contract_names());
  auto listener      = listen_at(s->socket_);
  if (!listener) {
    return std::unexpected(std::move(listener.error()));
  }
  s->listener_ = *listener;
  if (::pipe(s->wake_.data()) != 0 || !set_nonblocking(s->wake_[0]) || !set_nonblocking(s->wake_[1])) {
    auto failure = system_error("cannot create the wake pipe");
    ::close(s->listener_);
    return std::unexpected(std::move(failure));
  }
  for (auto const descriptor : s->wake_) {
    ::fcntl(descriptor, F_SETFD, FD_CLOEXEC);
  }
  for (std::size_t thread = 0; thread < s->options_.read_threads_; ++thread) {
    s->pool_.emplace_back([raw = s.get()] { raw->pool_thread(); });
  }
  if (s->hub_) {
    // An offer that answers a claim wakes the I/O thread; a claim that waits wakes the scheduler, which may now claim
    // an activity for it.
    s->hub_->connect([raw = s.get()] { raw->wake(); }, [&host] { host.post([] {}); });
  }
  s->io_ = std::thread([raw = s.get()] { raw->io_thread(); });
  return server{std::move(s)};
}

auto server::retire() -> void {
  if (!_state || _state->listener_ < 0) {
    return;
  }
  _state->retire_requested_.store(true);
  _state->wake();
}

auto server::stop_requested() const noexcept -> bool {
  return _state && _state->stop_requested_.load();
}

auto server::retiring() const noexcept -> bool {
  return _state && _state->retiring_.load();
}

auto server::wait_retiring(std::chrono::milliseconds timeout) const -> bool {
  if (!_state) {
    return false;
  }
  auto lock = std::unique_lock{_state->retire_mutex_};
  return _state->retired_.wait_for(lock, timeout, [this] { return _state->retiring_.load(); });
}

auto server::stop() -> void {
  if (!_state || _state->listener_ < 0) {
    return;
  }
  auto& s = *_state;
  s.stopping_.store(true);
  // Remove the socket first, while the lock is still held, so no client connects to a stopping daemon.
  auto status = std::error_code{};
  std::filesystem::remove(s.socket_, status);
  s.wake();
  if (s.io_.joinable()) {
    s.io_.join();
  }
  if (s.hub_) {
    s.hub_->connect({}, {}); // the I/O thread disconnected every worker; nothing wakes this server again
  }
  // Mutations already posted run at the scheduler's next pass (or as it stops) and deliver here: wait for them.
  {
    auto lock = std::unique_lock{s.writes_mutex_};
    s.writes_done_.wait(lock, [&s] { return s.writes_ == 0; });
  }
  {
    auto const guard = std::lock_guard{s.jobs_mutex_};
    s.jobs_closed_   = true;
    s.jobs_.clear();
  }
  s.jobs_ready_.notify_all();
  for (auto& thread : s.pool_) {
    if (thread.joinable()) {
      thread.join();
    }
  }
  if (!s.listener_closed_) {
    ::close(s.listener_);
  }
  s.listener_ = -1;
  for (auto& descriptor : s.wake_) {
    ::close(descriptor);
    descriptor = -1;
  }
}

server::~server() {
  stop();
}

server::server(server&& other) noexcept = default;

auto server::operator=(server&& other) noexcept -> server& {
  if (this != &other) {
    stop();
    _state = std::move(other._state);
  }
  return *this;
}

auto server::socket() const -> std::filesystem::path const& {
  return _state->socket_;
}

} // namespace centurion::engine::transport
