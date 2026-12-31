/**
 * @file
 * @brief Implements `centurion.engine.extension`'s descriptor registry and activity-registration adapter.
 *
 * Adaptation into `centurion::engine::activity::activity_registration` re-derives every admission decision on each
 * dispatched attempt from a snapshot taken under the registry lock, so authorization changes and capacity
 * exhaustion are honored per attempt rather than frozen at adaptation time.
 * @see centurion.engine.extension
 * @see centurion.engine.activity
 */
module;

#include <unistd.h>

#if defined(__APPLE__)
#include <libproc.h>
#include <sys/proc_info.h>
#elif defined(__linux__)
#include <sys/types.h>
#endif

module centurion.engine.extension;

import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.crypto;
import centurion.engine.store;
import centurion.engine.error;
import centurion.engine.json;
import centurion.engine.log;
import std;

namespace centurion::engine::extension {
namespace {

constexpr log::logger extension_log{"engine.extension"};

auto refused(std::string error_class, std::string message) -> activity::execution_result {
  return activity::execution_result{
      .status_        = activity::execution_status::failed,
      .result_json_   = std::nullopt,
      .error_class_   = std::move(error_class),
      .error_message_ = std::move(message),
      .error_json_    = R"json({"code":"failed_precondition","retryable":false})json",
      .retry_after_   = std::nullopt,
  };
}

auto capacity_exhausted() -> activity::execution_result {
  return activity::execution_result{
      .status_        = activity::execution_status::failed,
      .result_json_   = std::nullopt,
      .error_class_   = "capacity_exhausted",
      .error_message_ = "extension concurrency ceiling reached",
      .error_json_    = R"json({"code":"resource_exhausted","retryable":true})json",
      .retry_after_   = std::chrono::milliseconds(1000),
  };
}

/**
 * @brief Read the caller-declared `requested_capabilities` array from canonical activity input.
 *
 * Missing input, a missing field, or a non-array field are all treated as an empty request: only an
 * explicit non-string element is a malformed request, since the field is optional caller-supplied data,
 * not a required schema member.
 */
auto requested_capabilities(std::string_view input_json) -> std::expected<std::vector<std::string>, std::string> {
  auto document = centurion::engine::json::document::parse(input_json);
  if (!document) {
    return std::vector<std::string>{};
  }
  auto field = document->at_pointer("/requested_capabilities");
  if (!field) {
    return std::vector<std::string>{};
  }
  auto elements = field->get_array();
  if (!elements) {
    return std::vector<std::string>{};
  }
  std::vector<std::string> capabilities;
  for (const auto& element : *elements) {
    auto text = element.get<std::string>();
    if (!text) {
      return std::unexpected("requested_capabilities must be an array of strings");
    }
    capabilities.push_back(std::move(*text));
  }
  return capabilities;
}

auto is_subset(const std::vector<std::string>& requested, const std::vector<std::string>& authorized) -> bool {
  return std::ranges::all_of(requested, [&authorized](const std::string& capability) {
    return std::ranges::find(authorized, capability) != authorized.end();
  });
}

/**
 * @brief Run one handler instance's `execute` as a free coroutine and capture its outcome or exception.
 *
 * This must be a free function, not a capturing lambda: a lambda coroutine's captures live in the closure
 * object, and an immediately-invoked closure temporary is destroyed at the end of its full expression, long
 * before a scope-spawned coroutine actually resumes on its executor. A free coroutine's parameters are
 * copied into its own frame, so the references below stay valid for the coroutine's entire lifetime.
 * @param handler_instance Per-attempt handler owning this execution.
 * @param owned_work Structured scope passed through to the handler for its own owned children.
 * @param context Claimed activity, fenced attempt, and cancellation token.
 * @param outcome Set to the handler's result when `execute` returns normally.
 * @param thrown Set to the active exception when `execute` throws.
 */
// Wakes an adapter waiting for its owned work: a fresh stop source is armed before each check, and a child's completion
// requests stop on whichever is armed, so a completion between the check and the wait still ends the wait.
struct owned_work_waker {
  std::mutex                        mutex_;
  std::shared_ptr<std::stop_source> armed_{std::make_shared<std::stop_source>()};

  auto arm() -> std::stop_token {
    auto const lock = std::scoped_lock{mutex_};
    armed_          = std::make_shared<std::stop_source>();
    return armed_->get_token();
  }

  auto wake() -> void {
    auto current = std::shared_ptr<std::stop_source>{};
    {
      auto const lock = std::scoped_lock{mutex_};
      current         = armed_;
    }
    current->request_stop();
  }
};

auto run_handler_execution(activity_handler& handler_instance, async::task_scope& owned_work, activity::activity_context context,
                           std::optional<activity::execution_result>& outcome, std::exception_ptr& thrown) -> async::task<void> {
  try {
    outcome = co_await handler_instance.execute(owned_work, context);
  } catch (...) {
    thrown = std::current_exception();
  }
}

auto capability_array(std::vector<std::string> capabilities) -> std::string {
  std::ranges::sort(capabilities);
  const auto duplicates = std::ranges::unique(capabilities);
  capabilities.erase(duplicates.begin(), duplicates.end());
  std::string encoded("[");
  for (const auto& capability : capabilities) {
    if (encoded.size() > 1U) {
      encoded.push_back(',');
    }
    encoded.push_back('"');
    for (const auto character : capability) {
      if (character == '"' || character == '\\') {
        encoded.push_back('\\');
      }
      encoded.push_back(character);
    }
    encoded.push_back('"');
  }
  encoded.push_back(']');
  return encoded;
}

} // namespace

auto contract_identity(const activity_descriptor& descriptor) -> store::activity_contract_identity {
  return store::activity_contract_identity{
      .namespace_                  = descriptor.namespace_,
      .name_                       = descriptor.name_,
      .version_                    = descriptor.contract_version_,
      .qualified_name_             = descriptor.qualified_name(),
      .input_schema_digest_        = descriptor.input_schema_digest_,
      .result_schema_digest_       = descriptor.result_schema_digest_,
      .result_nullable_            = descriptor.result_nullable_,
      .effect_                     = descriptor.effect_,
      .required_capabilities_json_ = capability_array(descriptor.required_capabilities_),
      .max_concurrent_attempts_    = descriptor.max_concurrent_attempts_,
  };
}

auto activity_descriptor::qualified_name() const -> std::string {
  return std::format("{}.{}@{}", namespace_, name_, contract_version_);
}

auto registry::register_lua_activity(activity_descriptor descriptor, lua_activity_source source) -> std::expected<void, error> {
  if (descriptor.namespace_.empty() || descriptor.name_.empty() || descriptor.contract_version_ == 0 ||
      descriptor.input_schema_digest_.empty() || descriptor.result_schema_digest_.empty()) {
    return std::unexpected(
        error(error_code::invalid_descriptor, "extension descriptor requires a namespace, name, version, and schema digests"));
  }
  if (descriptor.max_concurrent_attempts_ == 0) {
    return std::unexpected(error(error_code::invalid_descriptor, "extension descriptor requires a positive concurrency ceiling"));
  }
  if (descriptor.effect_ != store::activity_effect::idempotent) {
    return std::unexpected(
        error(error_code::invalid_descriptor, "a Lua activity's effect is idempotent: its retries are made safe call by call"));
  }
  if (source.source_.empty()) {
    return std::unexpected(error(error_code::invalid_factory, "a Lua activity requires its source"));
  }
  std::ranges::sort(source.modules_, {}, &store::definition_module::name_);
  const auto       qualified = descriptor.qualified_name();
  std::unique_lock lock(_mutex);
  const auto       found = _entries.find(qualified);
  if (found != _entries.end()) {
    if (found->second.descriptor_ == descriptor) {
      return std::unexpected(
          error(error_code::duplicate_descriptor, std::format("extension {} is already registered", qualified)));
    }
    return std::unexpected(error(error_code::incompatible_descriptor,
                                 std::format("extension {} is already registered with an inconsistent descriptor", qualified)));
  }
  _entries.emplace(qualified, entry{
                                  .descriptor_              = std::move(descriptor),
                                  .factory_                 = {},
                                  .executor_                = nullptr,
                                  .authorized_capabilities_ = std::nullopt,
                                  .live_instances_          = std::make_shared<std::atomic_size_t>(0),
                                  .capacity_                = {},
                                  .lua_                     = std::move(source),
                              });
  return {};
}

auto registry::bind_lua_activities(const lua_activity_runner& runner, async::executor& executor) -> void {
  std::unique_lock lock(_mutex);
  for (auto& [qualified, registered] : _entries) {
    if (registered.lua_) {
      registered.factory_  = runner(qualified, *registered.lua_);
      registered.executor_ = std::addressof(executor);
    }
  }
}

auto registry::lua_activity_slots() const -> std::size_t {
  std::shared_lock lock(_mutex);
  auto             slots = std::size_t{};
  for (auto const& [qualified, registered] : _entries) {
    if (registered.lua_) {
      slots += registered.descriptor_.max_concurrent_attempts_;
    }
  }
  return slots;
}

auto registry::register_extension(activity_descriptor descriptor, activity_factory factory, async::executor& executor,
                                  std::function<std::size_t()> capacity) -> std::expected<void, error> {
  if (descriptor.namespace_.empty() || descriptor.name_.empty() || descriptor.contract_version_ == 0 ||
      descriptor.input_schema_digest_.empty() || descriptor.result_schema_digest_.empty()) {
    return std::unexpected(
        error(error_code::invalid_descriptor, "extension descriptor requires a namespace, name, version, and schema digests"));
  }
  if (descriptor.max_concurrent_attempts_ == 0) {
    return std::unexpected(error(error_code::invalid_descriptor, "extension descriptor requires a positive concurrency ceiling"));
  }
  if (!factory) {
    return std::unexpected(error(error_code::invalid_factory, "extension registration requires a per-attempt factory"));
  }

  const auto       qualified = descriptor.qualified_name();
  std::unique_lock lock(_mutex);
  const auto       found = _entries.find(qualified);
  if (found != _entries.end()) {
    if (found->second.descriptor_ == descriptor) {
      return std::unexpected(
          error(error_code::duplicate_descriptor, std::format("extension {} is already registered", qualified)));
    }
    return std::unexpected(error(error_code::incompatible_descriptor,
                                 std::format("extension {} is already registered with an inconsistent descriptor", qualified)));
  }
  _entries.emplace(qualified, entry{
                                  .descriptor_              = std::move(descriptor),
                                  .factory_                 = std::move(factory),
                                  .executor_                = std::addressof(executor),
                                  .authorized_capabilities_ = std::nullopt,
                                  .live_instances_          = std::make_shared<std::atomic_size_t>(0),
                                  .capacity_                = std::move(capacity),
                              });
  return {};
}

auto registry::authorize(std::string_view qualified_name, std::vector<std::string> granted_capabilities)
    -> std::expected<void, error> {
  std::unique_lock lock(_mutex);
  const auto       found = _entries.find(std::string(qualified_name));
  if (found == _entries.end()) {
    return std::unexpected(error(error_code::unknown_extension, std::format("no extension is registered as {}", qualified_name)));
  }
  auto required = found->second.descriptor_.required_capabilities_;
  std::ranges::sort(required);
  auto granted = granted_capabilities;
  std::ranges::sort(granted);
  if (required != granted) {
    return std::unexpected(
        error(error_code::invalid_authorization,
              std::format("authorization for {} must grant exactly its required capabilities", qualified_name)));
  }
  found->second.authorized_capabilities_ = std::move(granted_capabilities);
  return {};
}

auto registry::find_descriptor(std::string_view qualified_name) const -> std::optional<activity_descriptor> {
  std::shared_lock lock(_mutex);
  const auto       found = _entries.find(std::string(qualified_name));
  if (found == _entries.end()) {
    return std::nullopt;
  }
  return found->second.descriptor_;
}

auto registry::is_authorized(std::string_view qualified_name) const -> bool {
  std::shared_lock lock(_mutex);
  const auto       found = _entries.find(std::string(qualified_name));
  return found != _entries.end() && found->second.authorized_capabilities_.has_value();
}

auto registry::size() const -> std::size_t {
  std::shared_lock lock(_mutex);
  return _entries.size();
}

auto registry::active_instances(std::string_view qualified_name) const -> std::size_t {
  std::shared_lock lock(_mutex);
  const auto       found = _entries.find(std::string(qualified_name));
  if (found == _entries.end()) {
    return 0;
  }
  return found->second.live_instances_->load(std::memory_order_acquire);
}

auto registry::contract(std::string_view qualified_name) const -> std::optional<store::activity_contract_identity> {
  std::shared_lock lock(_mutex);
  const auto       found = _entries.find(std::string(qualified_name));
  if (found == _entries.end()) {
    return std::nullopt;
  }
  return contract_identity(found->second.descriptor_);
}

auto registry::authorized_contracts() const -> std::vector<store::activity_contract_identity> {
  std::vector<store::activity_contract_identity> contracts;
  std::shared_lock                               lock(_mutex);
  for (const auto& [name, registered] : _entries) {
    if (registered.authorized_capabilities_) {
      contracts.push_back(contract_identity(registered.descriptor_));
    }
  }
  return contracts;
}

auto registry::diagnose(const store::activity_contract& recorded) const -> contract_diagnostic {
  contract_diagnostic finding{
      .contract_id_    = recorded.id_,
      .qualified_name_ = recorded.identity_.qualified_name_,
      .availability_   = contract_availability::available,
      .detail_         = {},
  };
  std::shared_lock lock(_mutex);
  const auto       found = _entries.find(recorded.identity_.qualified_name_);
  if (found == _entries.end()) {
    finding.availability_ = contract_availability::unregistered;
    finding.detail_       = std::format("no implementation is registered as {}", recorded.identity_.qualified_name_);
    return finding;
  }
  if (contract_identity(found->second.descriptor_) != recorded.identity_) {
    finding.availability_ = contract_availability::incompatible;
    finding.detail_       = std::format("registered {} froze a different schema, effect, capability, or concurrency contract",
                                        recorded.identity_.qualified_name_);
    return finding;
  }
  if (!found->second.authorized_capabilities_) {
    finding.availability_ = contract_availability::unauthorized;
    finding.detail_ = std::format("{} is registered but has no recorded capability grant", recorded.identity_.qualified_name_);
    return finding;
  }
  finding.detail_ =
      std::format("{} is registered, authorized, and matches the recorded contract", recorded.identity_.qualified_name_);
  return finding;
}

auto record_contracts(const registry& source, store::activity_repository& repository,
                      const std::function<std::string()>& identifiers, store::timestamp recorded_at)
    -> std::expected<std::vector<std::string>, store::error> {
  std::vector<std::string> recorded;
  for (auto& identity : source.authorized_contracts()) {
    auto row = repository.record_contract(store::record_activity_contract_request{
        .id_ = identifiers(), .identity_ = std::move(identity), .recorded_at_ = recorded_at});
    if (!row) {
      return std::unexpected(std::move(row.error()));
    }
    recorded.push_back(std::move(row->id_));
  }
  std::ranges::sort(recorded);
  return recorded;
}

auto record_contract_ids(const registry& source, store::activity_repository& repository,
                         const std::function<std::string()>& identifiers, store::timestamp recorded_at)
    -> std::expected<std::unordered_map<std::string, std::string>, store::error> {
  std::unordered_map<std::string, std::string> ids;
  for (auto& identity : source.authorized_contracts()) {
    auto qualified_name = identity.qualified_name_;
    auto row            = repository.record_contract(store::record_activity_contract_request{
        .id_ = identifiers(), .identity_ = std::move(identity), .recorded_at_ = recorded_at});
    if (!row) {
      return std::unexpected(std::move(row.error()));
    }
    ids.emplace(std::move(qualified_name), std::move(row->id_));
  }
  return ids;
}

auto find_contract_ids(const registry& source, const store::activity_repository& repository)
    -> std::expected<std::unordered_map<std::string, std::string>, store::error> {
  std::unordered_map<std::string, std::string> ids;
  for (auto& identity : source.authorized_contracts()) {
    auto const qualified_name = identity.qualified_name_;
    auto       id             = repository.find_contract_id(identity);
    if (!id) {
      return std::unexpected(std::move(id.error()));
    }
    if (*id) {
      ids.emplace(qualified_name, std::move(**id));
    }
  }
  return ids;
}

auto missing_contracts(const registry& source, const store::activity_repository& repository,
                       const std::vector<std::string>& resolvable_contract_ids)
    -> std::expected<std::vector<contract_diagnostic>, store::error> {
  auto blocked = repository.unavailable_contracts(resolvable_contract_ids);
  if (!blocked) {
    return std::unexpected(std::move(blocked.error()));
  }
  std::vector<contract_diagnostic> findings;
  findings.reserve(blocked->size());
  for (const auto& entry : *blocked) {
    auto finding                = source.diagnose(entry.contract_);
    finding.blocked_activities_ = entry.blocked_activities_;
    finding.blocked_runs_       = entry.blocked_runs_;
    findings.push_back(std::move(finding));
  }
  return findings;
}

auto registry::adapt(std::string qualified_name) const -> std::expected<activity::activity_registration, error> {
  store::activity_effect            frozen_effect{};
  store::activity_contract_identity frozen_contract;
  std::size_t                       frozen_limit{};
  bool                              frozen_intent_before_effect{};
  std::function<std::size_t()>      capacity;
  {
    std::shared_lock lock(_mutex);
    const auto       found = _entries.find(qualified_name);
    if (found == _entries.end()) {
      return std::unexpected(
          error(error_code::unknown_extension, std::format("no extension is registered as {}", qualified_name)));
    }
    frozen_effect               = found->second.descriptor_.effect_;
    frozen_contract             = contract_identity(found->second.descriptor_);
    frozen_limit                = found->second.descriptor_.max_concurrent_attempts_;
    frozen_intent_before_effect = found->second.descriptor_.intent_before_effect_;
    capacity                    = found->second.capacity_;
  }

  const registry*            self = this;
  activity::activity_handler handler =
      [self, qualified_name](activity::activity_context context) -> async::task<activity::execution_result> {
    activity_descriptor                     descriptor;
    activity_factory                        factory;
    async::executor*                        target_executor{};
    std::optional<std::vector<std::string>> authorized;
    std::shared_ptr<std::atomic_size_t>     live_instances;
    {
      std::shared_lock lock(self->_mutex);
      const auto       found = self->_entries.find(qualified_name);
      if (found == self->_entries.end()) {
        co_return refused("unknown_extension", "extension was unregistered after adaptation");
      }
      descriptor      = found->second.descriptor_;
      factory         = found->second.factory_;
      target_executor = found->second.executor_;
      authorized      = found->second.authorized_capabilities_;
      live_instances  = found->second.live_instances_;
    }

    if (!authorized) {
      co_return refused("unauthorized", std::format("extension {} is registered but not authorized", qualified_name));
    }
    if (!factory || target_executor == nullptr) {
      co_return refused("unbound_lua_activity", std::format("no runtime runs the Lua activity {} here", qualified_name));
    }
    if (context.claim_.activity_.effect_ != descriptor.effect_) {
      co_return refused("effect_mismatch", "scheduled effect class does not match the frozen extension descriptor");
    }
    auto requested = requested_capabilities(context.claim_.activity_.input_json_);
    if (!requested) {
      co_return refused("invalid_input", requested.error());
    }
    if (!is_subset(*requested, *authorized)) {
      co_return refused("capability_mismatch", "requested capabilities exceed the extension's authorized grant");
    }

    std::size_t observed = live_instances->load(std::memory_order_acquire);
    while (observed < descriptor.max_concurrent_attempts_) {
      if (live_instances->compare_exchange_weak(observed, observed + 1, std::memory_order_acq_rel)) {
        break;
      }
    }
    if (observed >= descriptor.max_concurrent_attempts_) {
      // The claim already waits for a free slot, so for one worker this can't happen: the stored count it
      // checks is never lower than this one. Two workers sharing a registry could get here; the attempt is refused.
      extension_log.warn("attempt refused over the extension's limit after the claim",
                         {{"run_id", context.claim_.activity_.run_id_},
                          {"activity_id", context.claim_.activity_.id_},
                          {"attempt_id", context.claim_.attempt_.id_},
                          {"extension", qualified_name},
                          {"limit", descriptor.max_concurrent_attempts_}});
      co_return capacity_exhausted();
    }
    struct instance_guard {
      std::shared_ptr<std::atomic_size_t> counter_;
      ~instance_guard() {
        counter_->fetch_sub(1, std::memory_order_acq_rel);
      }
    } release{live_instances};

    auto handler_instance = factory();
    if (!handler_instance) {
      co_return refused("invalid_factory", "extension factory produced no handler instance");
    }

    // Each child's completion wakes the wait below, so a handler that runs for minutes (a remote worker's attempt,
    // say) holds no thread while it runs. The source is re-armed before each check, so no completion is missed.
    auto const                                woken = std::make_shared<owned_work_waker>();
    async::task_scope                         owned_work(*target_executor, [woken] { woken->wake(); });
    std::optional<activity::execution_result> outcome;
    std::exception_ptr                        thrown;
    auto spawned = owned_work.spawn(run_handler_execution(*handler_instance, owned_work, context, outcome, thrown));
    if (!spawned) {
      co_return refused("scope_stopped", "extension executor scope refused the dispatched attempt");
    }
    while (true) {
      auto const token = woken->arm();
      if (owned_work.active() == 0) {
        break;
      }
      co_await async::sleep_for(std::chrono::hours{1}, token);
    }

    if (thrown) {
      try {
        std::rethrow_exception(thrown);
      } catch (const std::exception& failure) {
        co_return refused("handler_exception", failure.what());
      } catch (...) {
        co_return refused("handler_exception", "extension handler threw a non-standard exception");
      }
    }
    if (!outcome) {
      co_return refused("handler_exception", "extension handler completed without an outcome");
    }
    if (outcome->status_ == activity::execution_status::succeeded && !descriptor.result_nullable_) {
      const bool is_null = !outcome->result_json_ || *outcome->result_json_ == "null";
      if (is_null) {
        co_return refused("invalid_result", "null result is not valid for a non-nullable extension contract");
      }
    }
    co_return std::move(*outcome);
  };

  return activity::activity_registration{
      .activity_type_        = std::move(qualified_name),
      .effect_               = frozen_effect,
      .handler_              = std::move(handler),
      .contract_             = std::move(frozen_contract),
      .max_running_          = frozen_limit,
      .intent_before_effect_ = frozen_intent_before_effect,
      .capacity_             = std::move(capacity),
  };
}

auto classify_process_ownership(const std::optional<process_claim>& recorded, const std::optional<process_claim>& observed)
    -> process_ownership {
  // Neither silence proves absence: a host that died before recording identity leaves the same
  // empty record as one that never spawned anything, and a process that already exited leaves the
  // same empty observation as one that never existed.
  if (!recorded || !observed) {
    return process_ownership::unknown;
  }
  if (recorded->identity_.pid_ != observed->identity_.pid_) {
    return process_ownership::foreign;
  }
  // A matching pid is not ownership; pids are reused.
  if (recorded->identity_.start_token_ != observed->identity_.start_token_) {
    return process_ownership::reused;
  }
  if (recorded->identity_.process_group_ != observed->identity_.process_group_ ||
      recorded->operation_key_ != observed->operation_key_) {
    return process_ownership::foreign;
  }
  return process_ownership::owned;
}

evidence_view::evidence_view(std::string activity_id, std::vector<store::activity_effect_record> records)
    : _activity_id(std::move(activity_id)), _records(std::move(records)) {
  std::ranges::sort(_records, [](const auto& left, const auto& right) {
    return std::tie(left.published_at_, left.id_) < std::tie(right.published_at_, right.id_);
  });
}

auto evidence_view::activity_id() const -> std::string_view {
  return _activity_id;
}

auto evidence_view::records() const -> std::span<const store::activity_effect_record> {
  return _records;
}

auto evidence_view::empty() const -> bool {
  return _records.empty();
}

auto evidence_view::attempts() const -> std::vector<std::string> {
  std::vector<std::string> ordered;
  for (const auto& record : _records) {
    if (std::ranges::find(ordered, record.attempt_id_) == ordered.end()) {
      ordered.push_back(record.attempt_id_);
    }
  }
  return ordered;
}

auto evidence_view::attempt_records(std::string_view attempt_id) const -> std::vector<store::activity_effect_record> {
  std::vector<store::activity_effect_record> selected;
  for (const auto& record : _records) {
    if (record.attempt_id_ == attempt_id) {
      selected.push_back(record);
    }
  }
  return selected;
}

auto evidence_view::find(std::string_view attempt_id, std::string_view operation_key) const
    -> std::optional<store::activity_effect_record> {
  const auto match = std::ranges::find_if(
      _records, [&](const auto& record) { return record.attempt_id_ == attempt_id && record.operation_key_ == operation_key; });
  if (match == _records.end()) {
    return std::nullopt;
  }
  return *match;
}

auto evidence_view::disposition(std::string_view attempt_id) const -> effect_disposition {
  auto admitted_intent = false;
  auto checkpointed    = false;
  auto proven          = false;
  for (const auto& record : _records) {
    if (record.attempt_id_ != attempt_id) {
      continue;
    }
    if (record.kind_ == store::effect_record_kind::intent && record.disposition_ == store::effect_record_disposition::admitted) {
      admitted_intent = true;
    }
    if (record.kind_ == store::effect_record_kind::checkpoint) {
      checkpointed = true;
    }
    if (record.terminal_) {
      proven = true;
    }
  }
  if (!admitted_intent) {
    return effect_disposition::no_effect_admitted;
  }
  if (proven) {
    return effect_disposition::resolved;
  }
  return checkpointed ? effect_disposition::unresolved : effect_disposition::ambiguous_start;
}

auto evidence_view::disposition() const -> effect_disposition {
  // Most blocking wins, so one attempt whose outcome is unknown is never masked by a sibling that
  // resolved: the unaccounted effect still forbids repeating anything.
  const auto severity = [](effect_disposition value) {
    switch (value) {
    case effect_disposition::ambiguous_start:
      return 3;
    case effect_disposition::unresolved:
      return 2;
    case effect_disposition::resolved:
      return 1;
    case effect_disposition::no_effect_admitted:
      return 0;
    }
    return 0;
  };
  auto worst = effect_disposition::no_effect_admitted;
  for (const auto& attempt : attempts()) {
    const auto candidate = disposition(attempt);
    if (severity(candidate) > severity(worst)) {
      worst = candidate;
    }
  }
  return worst;
}

auto evidence_view::process_claims(std::string_view attempt_id) const -> std::vector<process_claim> {
  std::vector<process_claim> claims;
  for (const auto& record : _records) {
    if (record.attempt_id_ == attempt_id && record.process_identity_) {
      claims.push_back(process_claim{.identity_ = *record.process_identity_, .operation_key_ = record.operation_key_});
    }
  }
  return claims;
}

auto evidence_view::proven_outcome() const -> std::optional<store::activity_effect_record> {
  // Two things narrow the search, and both are load-bearing.
  //
  // The record must belong to an attempt this view classifies as `resolved`. A terminal record in an
  // attempt that is not resolved does not prove that attempt's admitted operation, and the durable
  // acceptance path is attempt-scoped: it re-queries proof for the attempt named on the request.
  //
  // Among those, an `admitted` record wins over a `documentary` one wherever both exist. Both
  // durable consumers require admitted proof -- `recover_expired` reads
  // `terminal = 1 AND disposition = 'admitted'`, and `accept_reconciled_outcome` refuses anything
  // else -- so returning an earlier documentary record would mask genuine proof published later and
  // park an activity forever that in fact holds an accepted outcome. Records are already ordered by
  // publication time then identifier, so the first admitted match is the earliest genuine proof.
  std::optional<store::activity_effect_record> documented;
  for (const auto& attempt : attempts()) {
    if (disposition(attempt) != effect_disposition::resolved) {
      continue;
    }
    for (const auto& record : _records) {
      if (record.attempt_id_ != attempt || !record.terminal_) {
        continue;
      }
      if (record.disposition_ == store::effect_record_disposition::admitted) {
        return record;
      }
      if (!documented) {
        documented = record;
      }
    }
  }
  return documented;
}

auto evidence_view::staged_object_keys() const -> std::vector<std::string> {
  std::vector<std::string> keys;
  for (const auto& record : _records) {
    if (record.staged_object_key_) {
      keys.push_back(*record.staged_object_key_);
    }
  }
  std::ranges::sort(keys);
  const auto duplicates = std::ranges::unique(keys);
  keys.erase(duplicates.begin(), duplicates.end());
  return keys;
}

auto reconcile(const evidence_view& evidence) -> reconciliation_decision {
  const auto disposition = evidence.disposition();
  switch (disposition) {
  case effect_disposition::no_effect_admitted:
    return reconciliation_decision{
        .action_           = reconciliation_action::retry,
        .disposition_      = disposition,
        .proven_outcome_   = std::nullopt,
        .documentary_only_ = false,
        .detail_           = "no intent was admitted, so no effect can have started",
    };
  case effect_disposition::resolved: {
    auto       outcome     = evidence.proven_outcome();
    const auto documentary = outcome.has_value() && outcome->disposition_ == store::effect_record_disposition::documentary;
    return reconciliation_decision{
        .action_           = reconciliation_action::accept_completion,
        .disposition_      = disposition,
        .proven_outcome_   = std::move(outcome),
        .documentary_only_ = documentary,
        .detail_           = documentary ? "a prior effect is documented by evidence published under an obsolete "
                                           "generation; accepting it does not restore run eligibility"
                                         : "committed evidence proves the effect's outcome",
    };
  }
  case effect_disposition::ambiguous_start:
    return reconciliation_decision{
        .action_           = reconciliation_action::await_resolution,
        .disposition_      = disposition,
        .proven_outcome_   = std::nullopt,
        .documentary_only_ = false,
        .detail_           = "an intent committed and no further record followed, so the effect may or may not have run",
    };
  case effect_disposition::unresolved:
    return reconciliation_decision{
        .action_           = reconciliation_action::await_resolution,
        .disposition_      = disposition,
        .proven_outcome_   = std::nullopt,
        .documentary_only_ = false,
        .detail_           = "the effect was checkpointed but no evidence proves its outcome",
    };
  }
  return reconciliation_decision{
      .action_           = reconciliation_action::await_resolution,
      .disposition_      = disposition,
      .proven_outcome_   = std::nullopt,
      .documentary_only_ = false,
      .detail_           = "the durable record cannot be classified",
  };
}

auto load_evidence(const store::activity_repository& repository, std::string_view activity_id)
    -> std::expected<evidence_view, store::error> {
  auto records = repository.effect_records(activity_id);
  if (!records) {
    return std::unexpected(std::move(records.error()));
  }
  return evidence_view{std::string(activity_id), std::move(*records)};
}

namespace {

/**
 * Read a process's own start marker. Both platform sources report a value the kernel assigns when
 * the process is created, which is precisely the property a recycled pid cannot reproduce.
 */
auto read_start_marker(std::int64_t pid) -> std::expected<std::string, std::string> {
#if defined(__APPLE__)
  proc_bsdinfo info{};
  const auto   read = ::proc_pidinfo(static_cast<int>(pid), PROC_PIDTBSDINFO, 0, &info, sizeof(info));
  if (read != static_cast<int>(sizeof(info))) {
    return std::unexpected(std::string("proc_pidinfo reported no task info for the pid"));
  }
  return std::format("darwin.tbsd:{}.{:06}", info.pbi_start_tvsec, info.pbi_start_tvusec);
#elif defined(__linux__)
  // Field 22 of /proc/<pid>/stat is the process start time in clock ticks since boot. It is paired
  // with the boot identifier so the marker cannot collide across a reboot that resets the counter.
  std::ifstream stat(std::format("/proc/{}/stat", pid));
  if (!stat) {
    return std::unexpected(std::string("no /proc entry exists for the pid"));
  }
  std::string contents((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
  // The second field is the executable name in parentheses and may itself contain spaces, so
  // fields are counted from the last ')' rather than by splitting the whole line.
  const auto command_end = contents.rfind(')');
  if (command_end == std::string::npos) {
    return std::unexpected(std::string("the /proc stat entry is malformed"));
  }
  auto        remainder = std::string_view(contents).substr(command_end + 1);
  std::size_t field     = 2; // field 1 is the pid, field 2 the command just skipped.
  std::string start_ticks;
  while (!remainder.empty()) {
    const auto begin = remainder.find_first_not_of(' ');
    if (begin == std::string_view::npos) {
      break;
    }
    remainder      = remainder.substr(begin);
    const auto end = remainder.find(' ');
    const auto tok = remainder.substr(0, end);
    ++field;
    if (field == 22) {
      start_ticks = std::string(tok);
      break;
    }
    remainder = end == std::string_view::npos ? std::string_view{} : remainder.substr(end);
  }
  if (start_ticks.empty()) {
    return std::unexpected(std::string("the /proc stat entry carries no start time"));
  }
  std::ifstream boot("/proc/sys/kernel/random/boot_id");
  std::string   boot_id;
  if (boot) {
    std::getline(boot, boot_id);
  }
  if (boot_id.empty()) {
    return std::unexpected(std::string("the host exposes no boot identifier to bound the start time"));
  }
  return std::format("linux.proc:{}:{}", boot_id, start_ticks);
#else
  static_cast<void>(pid);
  return std::unexpected(std::string("this build has no authoritative process start marker source"));
#endif
}

constexpr auto platform_has_start_marker() -> bool {
#if defined(__APPLE__) || defined(__linux__)
  return true;
#else
  return false;
#endif
}

/** Escape a host-authored reason so it is always a well-formed JSON string member. */
auto json_string(std::string_view value) -> std::string {
  std::string encoded;
  encoded.reserve(value.size() + 2);
  encoded.push_back('"');
  for (const auto character : value) {
    switch (character) {
    case '"':
      encoded += "\\\"";
      break;
    case '\\':
      encoded += R"(\\)";
      break;
    case '\n':
      encoded += R"(\n)";
      break;
    case '\r':
      encoded += R"(\r)";
      break;
    case '\t':
      encoded += R"(\t)";
      break;
    default:
      if (static_cast<unsigned char>(character) < 0x20U) {
        encoded += std::format(R"(\u{:04x})", static_cast<unsigned>(static_cast<unsigned char>(character)));
      } else {
        encoded.push_back(character);
      }
      break;
    }
  }
  encoded.push_back('"');
  return encoded;
}

auto canonical_process_content(std::int64_t pid, const process_start_attestation& attestation) -> std::string {
  if (attestation.status_ == attestation_status::attested) {
    return std::format(R"json({{"attested":true,"pid":{},"process_group":"{}"}})json", pid,
                       attestation.identity_->process_group_);
  }
  // The pid is recorded for an operator, explicitly flagged as not attested. It carries no typed
  // identity, so nothing can read it back as an ownership claim.
  return std::format(R"json({{"attested":false,"pid":{},"reason":{}}})json", pid, json_string(attestation.detail_));
}

} // namespace

auto attest_process_start(std::int64_t pid) -> process_start_attestation {
  if (pid <= 0) {
    return process_start_attestation{
        .status_   = attestation_status::unavailable,
        .identity_ = std::nullopt,
        .detail_   = "a process identifier must be positive to be attested",
    };
  }
  if constexpr (!platform_has_start_marker()) {
    return process_start_attestation{
        .status_   = attestation_status::unsupported_platform,
        .identity_ = std::nullopt,
        .detail_   = "this build has no authoritative process start marker source",
    };
  }
  auto marker = read_start_marker(pid);
  if (!marker) {
    return process_start_attestation{
        .status_   = attestation_status::unavailable,
        .identity_ = std::nullopt,
        .detail_   = std::move(marker.error()),
    };
  }
  const auto group = ::getpgid(static_cast<pid_t>(pid));
  if (group < 0) {
    return process_start_attestation{
        .status_   = attestation_status::unavailable,
        .identity_ = std::nullopt,
        .detail_   = "the process tree owning the pid could not be read",
    };
  }
  return process_start_attestation{
      .status_ = attestation_status::attested,
      .identity_ =
          store::effect_process_identity{
              .pid_           = pid,
              .start_token_   = std::move(*marker),
              .process_group_ = std::format("{}", group),
          },
      .detail_ = {},
  };
}

auto observe_process_start(std::int64_t pid, std::string operation_key) -> std::optional<process_claim> {
  auto attestation = attest_process_start(pid);
  if (attestation.status_ != attestation_status::attested) {
    return std::nullopt;
  }
  return process_claim{.identity_ = std::move(*attestation.identity_), .operation_key_ = std::move(operation_key)};
}

auto evidence_publisher::publish_process_start(std::string operation_key, std::int64_t pid, store::timestamp published_at)
    -> std::expected<published_process_start, store::error> {
  auto       attestation = attest_process_start(pid);
  const auto content     = canonical_process_content(pid, attestation);
  const auto attested    = attestation.status_ == attestation_status::attested;
  auto       published   = attested ? publish_process_identity(operation_key, *attestation.identity_, content, published_at)
                                    : publish_checkpoint(operation_key, content, published_at);
  if (!published) {
    return std::unexpected(std::move(published.error()));
  }
  return published_process_start{
      .record_      = std::move(*published),
      .attestation_ = attestation.status_,
      .detail_      = std::move(attestation.detail_),
  };
}

auto reconcile_recovered_activities(store::activity_repository& repository, const std::function<std::string()>& identifiers,
                                    store::timestamp now, std::size_t limit)
    -> std::expected<reconciliation_summary, store::error> {
  auto parked = repository.activities_requiring_reconciliation(limit);
  if (!parked) {
    return std::unexpected(std::move(parked.error()));
  }
  reconciliation_summary summary{};
  for (const auto& activity : *parked) {
    auto evidence = load_evidence(repository, activity.id_);
    if (!evidence) {
      return std::unexpected(std::move(evidence.error()));
    }
    const auto decision = reconcile(*evidence);
    ++summary.inspected_;
    reconciliation_outcome outcome{
        .activity_id_      = activity.id_,
        .disposition_      = decision.disposition_,
        .action_           = decision.action_,
        .accepted_         = false,
        .documentary_only_ = decision.documentary_only_,
        .detail_           = decision.detail_,
    };

    // Only a proof published under a live fence may change status. Documentary proof documents a
    // prior effect and creates no eligibility, and an unknown outcome is never guessed at.
    if (decision.action_ != reconciliation_action::accept_completion || decision.documentary_only_ || !decision.proven_outcome_) {
      ++summary.awaiting_;
      summary.outcomes_.push_back(std::move(outcome));
      continue;
    }
    const auto& proof    = *decision.proven_outcome_;
    auto        accepted = repository.accept_reconciled_outcome(store::accept_reconciled_outcome_request{
        .activity_id_        = activity.id_,
        .attempt_id_         = proof.attempt_id_,
        .result_json_        = proof.content_json_,
        .evidence_json_      = "0",
        .event_id_           = identifiers(),
        .correlation_id_     = activity.run_id_,
        .event_payload_json_ = std::format(
            R"json({{"schema_version":1,"activity_id":"{}","attempt_id":"{}","effect_record_id":"{}","reconciled":true}})json",
            activity.id_, proof.attempt_id_, proof.id_),
        .accepted_at_ = now,
    });
    if (!accepted) {
      // A fence that moved under this pass is not a reconciliation failure: the activity stays
      // parked and visible, and the next pass reads whatever the new state proves.
      if (accepted.error().code() != store::error_code::conflict) {
        return std::unexpected(std::move(accepted.error()));
      }
      outcome.detail_ = std::format("{}; acceptance was refused: {}", outcome.detail_, accepted.error().message());
      ++summary.awaiting_;
      summary.outcomes_.push_back(std::move(outcome));
      continue;
    }
    outcome.accepted_ = true;
    ++summary.accepted_;
    summary.outcomes_.push_back(std::move(outcome));
  }
  return summary;
}

evidence_publisher::evidence_publisher(store::activity_repository& repository, const activity::activity_context& context,
                                       std::function<std::string()> identifiers)
    : _repository(&repository), _activity_id(context.claim_.activity_.id_), _attempt_id(context.claim_.attempt_.id_),
      _cancellation_generation(context.claim_.activity_.cancellation_generation_),
      _lease_generation(context.claim_.attempt_.lease_generation_), _identifiers(std::move(identifiers)) {
}

namespace {

auto publish(store::activity_repository& repository, const std::function<std::string()>& identifiers,
             store::publish_effect_record_request request) -> std::expected<store::published_effect_record, store::error> {
  if (!identifiers) {
    return std::unexpected(store::error(store::error_code::invalid_data, "publishing an effect record requires an id source"));
  }
  request.id_             = identifiers();
  request.content_sha256_ = crypto::sha256_hex(request.content_json_);
  return repository.publish_effect_record(request);
}

} // namespace

auto evidence_publisher::publish_intent(std::string operation_key, std::string content_json, store::timestamp published_at)
    -> std::expected<store::published_effect_record, store::error> {
  return publish(*_repository, _identifiers,
                 store::publish_effect_record_request{
                     .id_                               = {},
                     .activity_id_                      = _activity_id,
                     .attempt_id_                       = _attempt_id,
                     .operation_key_                    = std::move(operation_key),
                     .kind_                             = store::effect_record_kind::intent,
                     .content_json_                     = std::move(content_json),
                     .content_sha256_                   = {},
                     .expected_cancellation_generation_ = _cancellation_generation,
                     .expected_lease_generation_        = _lease_generation,
                     .terminal_                         = false,
                     .process_identity_                 = std::nullopt,
                     .staged_object_key_                = std::nullopt,
                     .published_at_                     = published_at,
                 });
}

auto evidence_publisher::publish_process_identity(std::string operation_key, store::effect_process_identity identity,
                                                  std::string content_json, store::timestamp published_at)
    -> std::expected<store::published_effect_record, store::error> {
  return publish(*_repository, _identifiers,
                 store::publish_effect_record_request{
                     .id_                               = {},
                     .activity_id_                      = _activity_id,
                     .attempt_id_                       = _attempt_id,
                     .operation_key_                    = std::move(operation_key),
                     .kind_                             = store::effect_record_kind::checkpoint,
                     .content_json_                     = std::move(content_json),
                     .content_sha256_                   = {},
                     .expected_cancellation_generation_ = _cancellation_generation,
                     .expected_lease_generation_        = _lease_generation,
                     .terminal_                         = false,
                     .process_identity_                 = std::move(identity),
                     .staged_object_key_                = std::nullopt,
                     .published_at_                     = published_at,
                 });
}

auto evidence_publisher::publish_checkpoint(std::string operation_key, std::string content_json, store::timestamp published_at)
    -> std::expected<store::published_effect_record, store::error> {
  return publish(*_repository, _identifiers,
                 store::publish_effect_record_request{
                     .id_                               = {},
                     .activity_id_                      = _activity_id,
                     .attempt_id_                       = _attempt_id,
                     .operation_key_                    = std::move(operation_key),
                     .kind_                             = store::effect_record_kind::checkpoint,
                     .content_json_                     = std::move(content_json),
                     .content_sha256_                   = {},
                     .expected_cancellation_generation_ = _cancellation_generation,
                     .expected_lease_generation_        = _lease_generation,
                     .terminal_                         = false,
                     .process_identity_                 = std::nullopt,
                     .staged_object_key_                = std::nullopt,
                     .published_at_                     = published_at,
                 });
}

auto evidence_publisher::publish_evidence(std::string operation_key, std::string content_json, bool terminal,
                                          std::optional<std::string> staged_object_key, store::timestamp published_at)
    -> std::expected<store::published_effect_record, store::error> {
  return publish(*_repository, _identifiers,
                 store::publish_effect_record_request{
                     .id_                               = {},
                     .activity_id_                      = _activity_id,
                     .attempt_id_                       = _attempt_id,
                     .operation_key_                    = std::move(operation_key),
                     .kind_                             = store::effect_record_kind::evidence,
                     .content_json_                     = std::move(content_json),
                     .content_sha256_                   = {},
                     .expected_cancellation_generation_ = _cancellation_generation,
                     .expected_lease_generation_        = _lease_generation,
                     .terminal_                         = terminal,
                     .process_identity_                 = std::nullopt,
                     .staged_object_key_                = std::move(staged_object_key),
                     .published_at_                     = published_at,
                 });
}

} // namespace centurion::engine::extension
