/// @file
/// @brief Implements bundle loading (moved from Centurion's daemon) and starting bundle and script runs.
module centurion.engine.runtime;

import std;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.lua;
import centurion.engine.async;

namespace centurion::engine::runtime {

namespace {

constexpr std::string_view manifest_file = "bundle.json";

auto invalid(std::string message) -> std::unexpected<error> {
  return std::unexpected(error(error_code::invalid, std::move(message)));
}

auto read_file(std::filesystem::path const& path) -> std::expected<std::string, error> {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return std::unexpected(error(error_code::not_found, std::format("cannot open {}", path.string())));
  }
  std::string contents{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  if (input.bad()) {
    return std::unexpected(error(error_code::not_found, std::format("cannot read {}", path.string())));
  }
  return contents;
}

// Whether `entry` stays inside `directory` once resolved.
auto stays_within(std::filesystem::path const& directory, std::filesystem::path const& entry) -> bool {
  std::error_code failure;
  auto const      base   = std::filesystem::weakly_canonical(directory, failure);
  auto const      target = std::filesystem::weakly_canonical(entry, failure);
  if (failure) {
    return false;
  }
  auto target_part = target.begin();
  for (auto const& base_part : base) {
    if (target_part == target.end() || base_part != *target_part) {
      return false;
    }
    ++target_part;
  }
  return true;
}

// The most a start gives for one slot.
constexpr auto slot_code_bytes = std::size_t{64} * 1024U;

// The version of the Lua activity functions that code given at a start is written for.
constexpr std::string_view slot_surface = "lua-5.5-activity-v1";

// What a start's request digest adds for its code: nothing without any, so older keys keep matching.
auto slots_digest_line(std::span<const slot_code> slots) -> std::string {
  auto lines = std::vector<std::string>{};
  for (auto const& slot : slots) {
    lines.push_back(std::format("\nslot {} {}", crypto::sha256_hex(slot.name_), crypto::sha256_hex(slot.source_)));
  }
  std::ranges::sort(lines);
  auto line = std::string{};
  for (auto const& one : lines) {
    line += one;
  }
  return line;
}

// The names of the slots a manifest has.
auto slot_names(std::string_view manifest_json) -> std::vector<std::string> {
  auto names    = std::vector<std::string>{};
  auto document = json::document::parse(manifest_json);
  if (!document) {
    return names;
  }
  auto const slots = document->root().at_key("slots").and_then([](json::value v) { return v.get_array(); });
  if (slots) {
    for (auto const slot : *slots) {
      names.emplace_back(slot.at_key("name").and_then([](json::value v) { return v.get<std::string_view>(); }).value_or(""));
    }
  }
  return names;
}

auto kept_slots(std::span<const slot_code> slots) -> std::vector<store::run_slot> {
  auto kept = std::vector<store::run_slot>{};
  for (auto const& slot : slots) {
    kept.push_back({.name_ = slot.name_, .source_ = slot.source_, .surface_ = std::string{slot_surface}});
  }
  return kept;
}

// Why the code a start gives can't be kept, as a code and a message, or nothing.
auto unusable_slots(store::workflow_bundle const& bundle, std::span<const slot_code> slots)
    -> std::optional<std::pair<std::string_view, std::string>> {
  auto const named = slot_names(bundle.identity_.manifest_json_);
  auto       given = std::set<std::string_view>{};
  for (auto const& slot : slots) {
    if (!std::ranges::contains(named, slot.name_)) {
      auto all = std::string{};
      for (auto const& name : named) {
        all += std::format("{}{}", all.empty() ? "" : ", ", name);
      }
      return std::pair{std::string_view{"slot_not_named"},
                       std::format("{} has no slot named {}; its slots are: {}", bundle.qualified_name_,
                                   std::string_view{slot.name_}.substr(0, 64), all.empty() ? "none" : all)};
    }
    if (!given.insert(slot.name_).second) {
      return std::pair{std::string_view{"slot_code_invalid"}, std::format("slot {} is given twice", slot.name_)};
    }
    if (slot.source_.empty() || slot.source_.size() > slot_code_bytes || slot.source_.contains('\0')) {
      return std::pair{std::string_view{"slot_code_invalid"},
                       std::format("the code of slot {} is 1 to {} bytes of text", slot.name_, slot_code_bytes)};
    }
  }
  return std::nullopt;
}

auto write_refused() -> error {
  return error(error_code::read_only, "the database is open for reading only");
}

auto from_store(store::error const& failure) -> error {
  auto const code = failure.code() == store::error_code::read_only       ? error_code::read_only
                    : failure.code() == store::error_code::invalid_state ? error_code::refused
                    : failure.code() == store::error_code::conflict      ? error_code::conflict
                    : failure.code() == store::error_code::not_found     ? error_code::not_found
                    : failure.code() == store::error_code::invalid_data  ? error_code::invalid
                                                                         : error_code::store;
  return error(code, std::string(failure.message()));
}

// Whether a stored definition lacks one of the host's modules, or holds another under its name. A module the host
// no longer has is not told apart from one of the bundle's own, and breaks no run.
auto holds_other_host_modules(store::workflow_definition const& stored, std::span<const lua_module> host) -> bool {
  return loads_modules(stored.engine_version_) && std::ranges::any_of(host, [&stored](lua_module const& module) {
           auto const found = std::ranges::find(stored.modules_, module.name_, &store::definition_module::name_);
           return found == stored.modules_.end() || found->source_ != module.source_;
         });
}

// What an installed bundle's definition says of what it would run.
struct stored_content {
  std::string sha256_;              // The content digest; empty when it cannot be known.
  bool        kept_host_modules_{}; // As `child_content::kept_host_modules_`.
};

auto read_stored_content(runtime& host, store::workflow_bundle const& bundle) -> std::expected<stored_content, error> {
  auto definition = host.workflows().definition(bundle.definition_id_);
  if (!definition) {
    return std::unexpected(from_store(definition.error()));
  }
  if (!*definition) {
    return std::unexpected(error(error_code::store, "a bundle names a missing definition"));
  }
  return stored_content{.sha256_            = installed_content_sha256(**definition, bundle.identity_.manifest_json_),
                        .kept_host_modules_ = holds_other_host_modules(**definition, host.lua_modules())};
}

// Follows `children` from @p root. A child that is not installed, is retired or is closed to @p principal cannot be
// started, so it is reported so and its own list is not followed. Each bundle is read once, so a cycle ends, and the
// walk is bounded by `max_listed_children`; more refuses the start, as `children_too_many`.
auto content_of(runtime& host, store::workflow_bundle const& root, std::string_view principal)
    -> std::expected<bundle_content, error> {
  auto content = bundle_content{};
  auto own     = read_stored_content(host, root);
  if (!own) {
    return std::unexpected(std::move(own.error()));
  }
  content.content_sha256_    = std::move(own->sha256_);
  content.kept_host_modules_ = own->kept_host_modules_;

  using reference     = std::pair<std::string, std::uint64_t>;
  auto       listed   = std::set<reference>{{root.identity_.name_, root.identity_.version_}};
  auto       pending  = std::vector<reference>{};
  auto       too_many = false;
  auto const add      = [&](std::string_view manifest_json) {
    for (auto& child : listed_children(manifest_json)) {
      if (listed.insert(child).second) {
        too_many = too_many || listed.size() > max_listed_children + 1U;
        if (too_many) {
          return;
        }
        pending.push_back(std::move(child));
      }
    }
  };
  add(root.identity_.manifest_json_);
  while (!pending.empty() && !too_many) {
    auto const [name, version] = std::move(pending.back());
    pending.pop_back();
    auto child = child_content{.name_ = name, .version_ = version};
    // No installed version is larger than the database holds.
    auto found = version <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
                     ? host.bundles().find(name, version)
                     : std::optional<store::workflow_bundle>{};
    if (!found) {
      return std::unexpected(from_store(found.error()));
    }
    if (*found && std::ranges::contains((**found).identity_.authorized_principals_, principal)) {
      auto state = host.bundles().admission_state((**found).id_);
      if (!state || !*state) {
        return std::unexpected(error(error_code::store, "the bundle has no admission lifecycle record"));
      }
      if (**state != store::bundle_admission_state::retired) {
        auto stored = read_stored_content(host, **found);
        if (!stored) {
          return std::unexpected(std::move(stored.error()));
        }
        child.installed_         = true;
        child.content_sha256_    = std::move(stored->sha256_);
        child.kept_host_modules_ = stored->kept_host_modules_;
        add((**found).identity_.manifest_json_);
      }
    }
    content.children_.push_back(std::move(child));
  }
  if (too_many) {
    return std::unexpected(
        error(error_code::refused, std::format("children_too_many\nthe bundle {} lists more than {} children, counting theirs",
                                               root.qualified_name_, max_listed_children)));
  }
  std::ranges::sort(content.children_, {}, [](child_content const& child) { return std::tie(child.name_, child.version_); });
  return content;
}

// The hold of a start the host asks about: its approval question, which expires after the host's limit, or else after
// the run's deadline.
auto make_hold(runtime& host, start_question const& question, std::chrono::milliseconds run_deadline, store::timestamp now)
    -> std::expected<store::new_start_hold, error> {
  auto const limit = question.time_limit_.value_or(run_deadline);
  if (limit <= std::chrono::milliseconds::zero() || limit > std::chrono::days{365}) {
    return std::unexpected(error(error_code::invalid, "a held start's time limit is more than 0 and at most 365 days"));
  }
  if (question.prompt_.empty() || question.prompt_.size() > std::size_t{16} * 1024U) {
    return std::unexpected(error(error_code::invalid, "a held start's question is 1 to 16384 bytes"));
  }
  auto const   expires = std::chrono::time_point_cast<std::chrono::milliseconds>(now + limit);
  json::writer spec;
  spec.begin_object();
  spec.key("version").value(std::int64_t{1});
  spec.key("type").value("approval");
  spec.key("prompt").value(std::string_view{question.prompt_});
  spec.key("expires_at").value(std::int64_t{expires.time_since_epoch().count()});
  spec.end_object();
  auto text = spec.finish();
  if (!text) {
    return std::unexpected(error(error_code::invalid, "a held start's question is not UTF-8 text"));
  }
  return store::new_start_hold{.interaction_id_ = host.new_identifier(),
                               .event_id_       = host.new_identifier(),
                               .prompt_         = question.prompt_,
                               .spec_json_      = std::move(*text),
                               .expires_at_     = expires};
}

// The member of a start's input that holds its settings, which no input contract declares.
constexpr auto options_member_name = std::array<std::string_view, 1>{"options"};
constexpr auto options_member      = std::span<const std::string_view>{options_member_name};

// The admitted input byte ceiling from a budget snapshot.
auto input_byte_ceiling(std::string_view budget_snapshot) -> std::optional<std::uint64_t> {
  auto document = json::document::parse(budget_snapshot);
  if (!document) {
    return std::nullopt;
  }
  auto const bytes = document->at_key("input_bytes").and_then([](json::value v) { return v.get<std::uint64_t>(); });
  return bytes ? std::optional{*bytes} : std::nullopt;
}

auto canonical(std::string_view input_json) -> std::expected<std::string, std::string> {
  auto document = json::document::parse(input_json);
  if (!document) {
    return std::unexpected(std::format("input is not JSON: {}", document.error().message()));
  }
  auto compact = json::minify(document->root());
  if (!compact) {
    return std::unexpected(std::string(compact.error().message()));
  }
  return std::move(*compact);
}

auto started_payload(store::workflow_definition const& definition, std::string_view input_json) -> std::string {
  json::writer payload;
  payload.begin_object()
      .key("schema_version")
      .value(1)
      .key("workflow")
      .begin_object()
      .key("id")
      .value(definition.id_)
      .key("name")
      .value(definition.name_)
      .key("version")
      .value(definition.version_)
      .key("engine_version")
      .value(definition.engine_version_)
      .key("source_sha256")
      .value(definition.source_sha256_)
      .end_object();
  auto input = json::document::parse(input_json);
  payload.key("input");
  if (input) {
    payload.value(input->root());
  } else {
    payload.null();
  }
  payload.end_object();
  return payload.finish().value_or("{}");
}

} // namespace

auto resolve_budget(run_budget const& profile, run_budget const& invocation) -> std::expected<store::admission_budget, error> {
  constexpr auto gib    = std::uint64_t{1} << 30U;
  constexpr auto counts = std::uint64_t{65536};
  // A run tree's attempts count every child's, so the attempt ceiling may reach 2^20.
  constexpr auto attempts = std::uint64_t{1} << 20U;
  constexpr auto one_day  = std::uint64_t{24} * 60 * 60 * 1000;
  auto           resolved = store::admission_budget{};
  auto const     pick     = [&](store::admission_value& into, std::optional<std::uint64_t> from_profile,
                                std::optional<std::uint64_t> from_invocation, std::string_view name,
                                std::uint64_t most) -> std::optional<std::string> {
    if (from_invocation) {
      into = {.amount_ = *from_invocation, .source_ = store::admission_source::invocation};
    } else if (from_profile) {
      into = {.amount_ = *from_profile, .source_ = store::admission_source::profile};
    }
    if (into.amount_ < 1 || into.amount_ > most) {
      return std::format("run budget {} is {}; it must be between 1 and {}", name, into.amount_, most);
    }
    return std::nullopt;
  };
  auto const millis = [](std::optional<std::chrono::milliseconds> value) -> std::optional<std::uint64_t> {
    if (!value) {
      return std::nullopt;
    }
    return value->count() < 0 ? std::uint64_t{0} : static_cast<std::uint64_t>(value->count());
  };
  for (auto const& refused : {
           pick(resolved.input_bytes_, profile.input_bytes_, invocation.input_bytes_, "input_bytes", gib),
           pick(resolved.result_bytes_, profile.result_bytes_, invocation.result_bytes_, "result_bytes", gib),
           pick(resolved.evidence_bytes_, profile.evidence_bytes_, invocation.evidence_bytes_, "evidence_bytes", gib),
           pick(resolved.activity_concurrency_, profile.activity_concurrency_, invocation.activity_concurrency_,
                "activity_concurrency", counts),
           pick(resolved.attempt_ceiling_, profile.attempt_ceiling_, invocation.attempt_ceiling_, "attempt_ceiling", attempts),
           pick(resolved.run_deadline_ms_, millis(profile.run_deadline_), millis(invocation.run_deadline_), "run_deadline_ms",
                one_day),
       }) {
    if (refused) {
      return invalid(*refused);
    }
  }
  return resolved;
}

// ---------------------------------------------------------------------------
// grants

auto resolve_effects(run_effects const& effects, run_budget const& budget) -> std::expected<store::effect_settings, error> {
  if ((effects.retention_ && effects.retention_->count() <= 0) ||
      (effects.park_timeout_ && effects.park_timeout_->count() <= 0)) {
    return invalid("an effect retention or park timeout must be positive");
  }
  if (budget.effect_log_bytes_ &&
      *budget.effect_log_bytes_ > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    return invalid("the effect log ceiling is too large");
  }
  return store::effect_settings{
      .capture_      = effects.capture_.value_or(store::effect_capture::full),
      .retention_    = effects.retention_,
      .byte_ceiling_ = budget.effect_log_bytes_.value_or(store::default_effect_log_bytes),
      .unclear_      = effects.unclear_.value_or(store::unclear_call::park),
      .park_timeout_ = effects.park_timeout_,
  };
}

auto parse_effects_json(std::string_view text) -> std::expected<run_effects, error> {
  auto document = json::document::parse(text);
  if (!document) {
    return invalid("effects is a JSON object");
  }
  auto members = document->root().get_object();
  if (!members) {
    return invalid("effects is a JSON object");
  }
  auto effects     = run_effects{};
  auto positive_ms = [](json::value const& value, std::string_view key) -> std::expected<std::chrono::milliseconds, error> {
    auto number = value.get<std::uint64_t>();
    if (!number || *number == 0 || *number > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      return invalid(std::format("effects.{} is a positive integer of milliseconds", key));
    }
    return std::chrono::milliseconds{static_cast<std::int64_t>(*number)};
  };
  for (auto const& member : *members) {
    if (member.key_ == "capture") {
      auto text_value = member.value_.get<std::string>();
      auto capture    = text_value ? store::parse_effect_capture(*text_value) : std::nullopt;
      if (!capture) {
        return invalid("effects.capture is \"full\" or \"metadata\"");
      }
      effects.capture_ = capture;
    } else if (member.key_ == "unclear") {
      auto text_value = member.value_.get<std::string>();
      auto unclear    = text_value ? store::parse_unclear_call(*text_value) : std::nullopt;
      if (!unclear) {
        return invalid("effects.unclear is \"park\" or \"fail\"");
      }
      effects.unclear_ = unclear;
    } else if (member.key_ == "retention_ms") {
      auto period = positive_ms(member.value_, "retention_ms");
      if (!period) {
        return std::unexpected(std::move(period.error()));
      }
      effects.retention_ = *period;
    } else if (member.key_ == "park_timeout_ms") {
      auto period = positive_ms(member.value_, "park_timeout_ms");
      if (!period) {
        return std::unexpected(std::move(period.error()));
      }
      effects.park_timeout_ = *period;
    } else {
      return invalid(std::format("effects has no key {}", member.key_));
    }
  }
  return effects;
}

auto effects_json(std::span<const store::capability_call> calls) -> std::string {
  auto out = json::writer{};
  out.begin_array();
  auto embed = [&out](std::string_view key, std::optional<std::string> const& text) {
    if (!text) {
      return;
    }
    auto document = json::document::parse(*text);
    if (document) {
      out.key(key).value(document->root());
    }
  };
  for (auto const& call : calls) {
    out.begin_object()
        .key("id")
        .value(call.id_)
        .key("activity_id")
        .value(std::string_view{call.activity_id_})
        .key("attempt_id")
        .value(std::string_view{call.attempt_id_})
        .key("position")
        .value(call.position_)
        .key("capability")
        .value(std::string_view{call.capability_})
        .key("capability_version")
        .value(static_cast<std::uint64_t>(call.capability_version_))
        .key("implementation")
        .value(std::string_view{call.implementation_})
        .key("rule")
        .value(store::to_string(call.rule_))
        .key("state")
        .value(store::to_string(call.state_))
        .key("capture")
        .value(store::to_string(call.capture_))
        .key("input_digest")
        .value(std::string_view{call.input_digest_})
        .key("started_at_ms")
        .value(call.started_at_.time_since_epoch().count());
    if (call.finished_at_) {
      out.key("finished_at_ms").value(call.finished_at_->time_since_epoch().count());
    }
    if (call.reuses_) {
      out.key("reuses").value(*call.reuses_);
    }
    embed("input", call.input_json_);
    embed("output", call.output_json_);
    embed("failure", call.failure_json_);
    out.end_object();
  }
  out.end_array();
  return out.finish().value_or("[]");
}

namespace {

// What a start's request digest adds for its effect settings: nothing for the defaults, so older keys keep matching.
auto effects_digest_line(store::effect_settings const& settings) -> std::string {
  if (settings == store::effect_settings{}) {
    return {};
  }
  return std::format("\neffects {} {} {} {} {}", store::to_string(settings.capture_),
                     settings.retention_ ? settings.retention_->count() : 0, settings.byte_ceiling_,
                     store::to_string(settings.unclear_), settings.park_timeout_ ? settings.park_timeout_->count() : 0);
}

} // namespace

namespace {

// Grants built in code, checked and put in the canonical form a manifest's are parsed into.
auto normalized_grants(std::vector<store::capability_grant> grants)
    -> std::expected<std::vector<store::capability_grant>, error> {
  for (auto& grant : grants) {
    if (!capability::valid_name(grant.capability_)) {
      return invalid(std::format("'{}' can't name a capability: 1 to 64 characters of a-z, 0-9, '_' and '.'", grant.capability_));
    }
    auto limits = json::document::parse(grant.limits_json_);
    if (!limits || limits->root().type() != json::value_type::object) {
      return invalid(std::format("the grant of {} has limits that aren't a JSON object", grant.capability_));
    }
    auto compact = json::minify(limits->root());
    if (!compact) {
      return invalid(std::format("the grant of {} has limits that can't be canonicalized", grant.capability_));
    }
    grant.limits_json_ = std::move(*compact);
  }
  std::ranges::sort(grants, {}, &store::capability_grant::capability_);
  if (auto const twice = std::ranges::adjacent_find(grants, {}, &store::capability_grant::capability_); twice != grants.end()) {
    return invalid(std::format("capability {} is granted twice", twice->capability_));
  }
  return grants;
}

// The grants as one line for a request digest: empty without grants, so a start without them keeps the digest it
// always had.
auto grants_digest_line(std::span<const store::capability_grant> grants) -> std::string {
  auto line = std::string{};
  for (auto const& grant : grants) {
    line += std::format("{}={};", grant.capability_, grant.limits_json_);
  }
  return line;
}

} // namespace

// ---------------------------------------------------------------------------
// Lua modules

namespace {

// The number of a `lua-5.5-v<N>` surface, or 0.
auto surface_number(std::string_view engine_version) -> std::uint64_t {
  constexpr auto prefix = std::string_view{"lua-5.5-v"};
  if (!engine_version.starts_with(prefix)) {
    return 0;
  }
  auto const    digits      = engine_version.substr(prefix.size());
  std::uint64_t number      = 0;
  auto const [end, failure] = std::from_chars(digits.data(), digits.data() + digits.size(), number);
  return failure == std::errc{} && end == digits.data() + digits.size() ? number : 0;
}

} // namespace

auto loads_modules(std::string_view engine_version) -> bool {
  return surface_number(engine_version) >= 10U;
}

auto calls_slots(std::string_view engine_version) -> bool {
  return surface_number(engine_version) >= 13U;
}

auto takes_bundle_activities(std::string_view engine_version) -> bool {
  return surface_number(engine_version) >= 15U;
}

auto valid_module_name(std::string_view name) -> bool {
  return !name.empty() && name.size() <= 128U && std::ranges::all_of(name, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.';
  });
}

auto read_lua_modules(std::filesystem::path const& directory, std::optional<std::filesystem::path> entry)
    -> std::expected<std::vector<store::definition_module>, error> {
  std::error_code failure;
  if (!std::filesystem::is_directory(directory, failure)) {
    return std::unexpected(error(error_code::not_found, std::format("{} is not a directory", directory.string())));
  }
  auto const root     = std::filesystem::weakly_canonical(directory, failure);
  auto const excluded = entry ? std::optional{std::filesystem::weakly_canonical(*entry, failure)} : std::nullopt;
  std::vector<store::definition_module> modules;
  auto                                  walk = std::filesystem::recursive_directory_iterator(root, failure);
  for (; !failure && walk != std::filesystem::recursive_directory_iterator(); walk.increment(failure)) {
    auto const& file = *walk;
    if (!file.is_regular_file(failure) || file.path().extension() != ".lua") {
      continue;
    }
    auto const path = std::filesystem::weakly_canonical(file.path(), failure);
    if (excluded && path == *excluded) {
      continue;
    }
    if (!stays_within(root, path)) {
      return invalid(std::format("module file '{}' resolves outside {}", file.path().string(), directory.string()));
    }
    // `lib/batch.lua` is `lib.batch`.
    auto relative = path.lexically_relative(root);
    relative.replace_extension();
    std::string name;
    for (auto const& part : relative) {
      name += name.empty() ? part.string() : "." + part.string();
    }
    if (!valid_module_name(name)) {
      return invalid(std::format("'{}' can't be a module: a module name is 1 to 128 characters of a-z, 0-9, '_' and '.'",
                                 path.lexically_relative(root).string()));
    }
    auto source = read_file(path);
    if (!source) {
      return std::unexpected(std::move(source.error()));
    }
    if (source->empty()) {
      return invalid(std::format("module '{}' is empty", name));
    }
    auto digest = crypto::sha256_hex(*source);
    modules.push_back(
        store::definition_module{.name_ = std::move(name), .source_sha256_ = std::move(digest), .source_ = std::move(*source)});
  }
  if (failure) {
    return std::unexpected(
        error(error_code::not_found, std::format("cannot read {}: {}", directory.string(), failure.message())));
  }
  std::ranges::sort(modules, {}, &store::definition_module::name_);
  if (auto const twice = std::ranges::adjacent_find(modules, {}, &store::definition_module::name_); twice != modules.end()) {
    return invalid(std::format("two files are both module '{}'", twice->name_));
  }
  return modules;
}

auto with_host_modules(std::vector<store::definition_module> own, std::span<const lua_module> host)
    -> std::expected<std::vector<store::definition_module>, error> {
  for (auto const& module : host) {
    if (std::ranges::contains(own, module.name_, &store::definition_module::name_)) {
      return invalid(
          std::format("module '{}' is both the workflow's own and a host module; a name means one thing", module.name_));
    }
    own.push_back(store::definition_module{
        .name_ = module.name_, .source_sha256_ = crypto::sha256_hex(module.source_), .source_ = module.source_});
  }
  std::ranges::sort(own, {}, &store::definition_module::name_);
  for (auto const& module : own) {
    if (!valid_module_name(module.name_) || module.source_.empty() ||
        module.source_sha256_ != crypto::sha256_hex(module.source_)) {
      return invalid(std::format("module '{}' needs a valid name, a source and its digest", module.name_));
    }
  }
  return own;
}

auto read_bundle(std::filesystem::path const& directory, std::string_view convert_command)
    -> std::expected<bundle_manifest, error> {
  auto text = read_file(directory / manifest_file);
  if (!text) {
    return std::unexpected(std::move(text.error()));
  }
  auto manifest = parse_bundle_manifest(*text, convert_command, directory.string());
  if (!manifest) {
    return std::unexpected(std::move(manifest.error()));
  }
  auto const entry = directory / manifest->entry_;
  if (!stays_within(directory, entry)) {
    return invalid(std::format("entry '{}' resolves outside the bundle directory", manifest->entry_));
  }
  auto source = read_file(entry);
  if (!source) {
    return std::unexpected(std::move(source.error()));
  }
  manifest->source_                = std::move(*source);
  manifest->source_sha256_         = crypto::sha256_hex(manifest->source_);
  manifest->input_contract_sha256_ = crypto::sha256_hex(manifest->input_contract_json_);
  // On `lua-5.5-v10` and later, every other `.lua` file is a module. Older bundles are read as before, so a
  // bundle that already carries other Lua files keeps meaning what it meant.
  if (loads_modules(manifest->engine_version_)) {
    auto modules = read_lua_modules(directory, entry);
    if (!modules) {
      return std::unexpected(std::move(modules.error()));
    }
    manifest->modules_ = std::move(*modules);
  }
  manifest->content_sha256_ = bundle_content_sha256(manifest->manifest_json_, manifest->source_, manifest->modules_);
  return manifest;
}

auto install_bundle(store::bundle_repository& bundles, bundle_manifest manifest, const std::function<std::string()>& identifiers,
                    store::timestamp installed_at, std::span<const lua_module> host_modules)
    -> std::expected<installed_bundle_report, error> {
  if (manifest.manifest_json_.empty()) {
    return invalid("the bundle has no manifest; install what read_bundle returns");
  }
  // Taken before the host's modules join the bundle's own, and kept with the definition, which says no longer which
  // is which. A digest the caller set is not trusted.
  auto const content = bundle_content_sha256(manifest.manifest_json_, manifest.source_, manifest.modules_);
  if (loads_modules(manifest.engine_version_)) {
    auto modules = with_host_modules(std::move(manifest.modules_), host_modules);
    if (!modules) {
      return std::unexpected(std::move(modules.error()));
    }
    manifest.modules_ = std::move(*modules);
  }
  // An activity of the bundle's own is one of its own files: not the entry, and not a module of the host's.
  for (auto const& [name, module] : declared_activities(manifest.manifest_json_)) {
    auto const own = std::ranges::find(manifest.modules_, module, &store::definition_module::name_);
    if (own == manifest.modules_.end() || std::ranges::contains(host_modules, module, &lua_module::name_)) {
      return invalid(std::format("activities names module '{}', which is not one of the bundle's own files", module));
    }
    if (auto broken = lua::check_activity_source(own->source_, module)) {
      return invalid(std::format("activity {}: {}", name, *broken));
    }
  }
  auto installed = bundles.install(store::install_workflow_bundle_request{
      .id_           = identifiers(),
      .identity_     = store::workflow_bundle_identity{.name_                  = manifest.name_,
                                                       .version_               = manifest.version_,
                                                       .input_contract_json_   = manifest.input_contract_json_,
                                                       .input_contract_sha256_ = manifest.input_contract_sha256_,
                                                       .authorized_principals_ = manifest.authorized_principals_,
                                                       .grants_                = manifest.grants_,
                                                       .pools_                 = manifest.pools_,
                                                       .manifest_json_         = manifest.manifest_json_},
      .definition_   = store::workflow_definition{.id_                    = identifiers(),
                                                  .name_                  = manifest.name_,
                                                  .version_               = manifest.version_,
                                                  .source_                = manifest.source_,
                                                  .source_sha256_         = manifest.source_sha256_,
                                                  .lua_version_           = manifest.lua_version_,
                                                  .engine_version_        = manifest.engine_version_,
                                                  .capabilities_json_     = std::format(R"({{"content_sha256":"{}"}})", content),
                                                  .default_policy_json_   = "{}",
                                                  .origin_                = store::workflow_origin::file,
                                                  .created_by_session_id_ = std::nullopt,
                                                  .created_at_            = installed_at,
                                                  .modules_               = manifest.modules_},
      .installed_at_ = installed_at,
  });
  if (!installed) {
    // A changed bundle under an installed name@version lands here as a redefinition refusal:
    // the "edited the Lua, forgot to bump the version" mistake.
    return std::unexpected(from_store(installed.error()));
  }
  if (auto published = bundles.publish(manifest.name_, manifest.version_, installed_at); !published) {
    return std::unexpected(from_store(published.error()));
  }
  // A reinstall keeps what the bundle was first stored with, which may say nothing of its content.
  auto stored               = store::workflow_definition{};
  stored.source_            = manifest.source_;
  stored.capabilities_json_ = installed->capabilities_json_;
  stored.modules_           = manifest.modules_;
  return installed_bundle_report{.qualified_name_    = installed->bundle_.qualified_name_,
                                 .source_sha256_     = manifest.source_sha256_,
                                 .reinstalled_       = installed->reinstalled_,
                                 .content_sha256_    = installed_content_sha256(stored, manifest.manifest_json_),
                                 .kept_host_modules_ = installed->kept_modules_};
}

auto install_bundles(store::bundle_repository& bundles, std::filesystem::path const& directory,
                     const std::function<std::string()>& identifiers, store::timestamp installed_at,
                     std::span<const lua_module> host_modules, std::string_view convert_command)
    -> std::expected<std::vector<installed_bundle_report>, error> {
  std::error_code failure;
  if (!std::filesystem::is_directory(directory, failure)) {
    return std::unexpected(error(error_code::not_found, std::format("{} is not a directory", directory.string())));
  }
  // One bundle, or a directory of bundles, in sorted order so the first failure reported does not
  // depend on the order the file system lists them in.
  std::vector<std::filesystem::path> candidates;
  if (std::filesystem::exists(directory / manifest_file, failure)) {
    candidates.push_back(directory);
  } else {
    for (auto const& entry : std::filesystem::directory_iterator(directory, failure)) {
      if (entry.is_directory(failure) && std::filesystem::exists(entry.path() / manifest_file, failure)) {
        candidates.push_back(entry.path());
      }
    }
    std::ranges::sort(candidates);
  }
  if (failure) {
    return std::unexpected(
        error(error_code::not_found, std::format("cannot read {}: {}", directory.string(), failure.message())));
  }
  std::vector<installed_bundle_report> reports;
  for (auto const& bundle_directory : candidates) {
    auto const named = [&bundle_directory](error const& failed) {
      // The refusal of an earlier manifest keeps its code first; it names the bundle and the folder itself.
      if (failed.message().starts_with("manifest_form\n")) {
        return std::unexpected(failed);
      }
      return std::unexpected(
          error(failed.code(), std::format("bundle '{}': {}", bundle_directory.filename().string(), failed.message())));
    };
    auto manifest = read_bundle(bundle_directory, convert_command);
    if (!manifest) {
      return named(manifest.error());
    }
    auto report = install_bundle(bundles, std::move(*manifest), identifiers, installed_at, host_modules);
    if (!report) {
      return named(report.error());
    }
    reports.push_back(std::move(*report));
  }
  return reports;
}

// ---------------------------------------------------------------------------
// starting runs

auto make_child_resolver(store::bundle_repository& bundles, store::workflow_repository& workflows, std::string convert_command)
    -> workflow::child_resolver {
  return [&bundles, &workflows, convert_command = std::move(convert_command)](
             store::workflow_run const& parent, std::string_view reference, std::string_view input_json,
             std::optional<std::vector<std::string>> const& grant_names) -> workflow::child_resolution {
    auto const refuse = [](std::string_view code, std::string_view message) {
      json::writer out;
      out.begin_object();
      out.key("code").value(code);
      out.key("message").value(message);
      out.key("schema_version").value(std::int64_t{1});
      out.end_object();
      return workflow::child_resolution{.definition_id_ = std::nullopt, .refusal_json_ = out.finish().value_or("{}")};
    };
    // `name` is the published version; `name@N` names one.
    auto                         name = reference;
    std::optional<std::uint64_t> version;
    if (auto const at = reference.rfind('@'); at != std::string_view::npos) {
      name                      = reference.substr(0, at);
      std::uint64_t parsed      = 0;
      auto const    digits      = reference.substr(at + 1);
      auto const [end, failure] = std::from_chars(digits.data(), digits.data() + digits.size(), parsed);
      if (failure != std::errc{} || end != digits.data() + digits.size() || parsed == 0U)
        return refuse("invalid_argument", "a workflow reference is a bundle name or name@version");
      version = parsed;
    }
    auto parent_manifest = workflows.definition_manifest(parent.definition_id_);
    if (!parent_manifest)
      return refuse("internal_error", "the parent's manifest cannot be read");
    // For a parent with a manifest, a bare name is the version it lists, whatever is published now.
    if (!version && *parent_manifest) {
      auto const listed = listed_versions(**parent_manifest, name);
      if (listed.size() > 1U)
        return refuse("child_ambiguous", std::format("the parent's manifest lists more than one version of {} in children; "
                                                     "name one, such as {}@{}",
                                                     name, name, listed.front()));
      if (!listed.empty())
        version = listed.front();
    }
    auto principals = workflows.run_principals(parent.root_run_id_);
    if (!principals)
      return refuse("internal_error", "the parent's owners cannot be read");
    auto resolved = version ? bundles.find(name, *version) : bundles.published(name);
    if (!resolved)
      return refuse("internal_error", "the workflow bundle cannot be read");
    // As for a start: unknown, unauthorized and retired are one answer.
    auto const authorized = *resolved && std::ranges::any_of(*principals, [&](std::string const& principal) {
      return std::ranges::contains((**resolved).identity_.authorized_principals_, principal);
    });
    if (!authorized)
      return refuse("not_found", "host-installed workflow bundle does not exist");
    auto state = bundles.admission_state((**resolved).id_);
    if (!state || !*state || **state == store::bundle_admission_state::retired)
      return refuse("not_found", "host-installed workflow bundle does not exist");
    // A parent with a manifest starts only what its `children` names.
    auto const& child = (**resolved).identity_;
    if (*parent_manifest && !lists_child(**parent_manifest, (**resolved).qualified_name_))
      return refuse("child_not_listed", std::format("the parent's manifest does not list {} in children; add it there",
                                                    (**resolved).qualified_name_));
    if (child.manifest_json_.empty()) {
      // A run that was open before manifests ends as it began.
      auto earlier = workflows.started_before_manifests(parent.id_);
      if (!earlier)
        return refuse("internal_error", "the parent's lineage cannot be read");
      if (!*earlier) {
        auto const refused = earlier_form_refusal(std::format("bundle {}", (**resolved).qualified_name_),
                                                  earlier_form_fields(!child.pools_.empty()), convert_command, "<folder>");
        return refuse("manifest_form", std::string_view{refused}.substr(refused.find('\n') + 1));
      }
    }
    // A child that states a need its parent does not give it is refused here, before it does any work. Only the
    // capability's name is compared. A run from before manifests ends as it began.
    if (!child.manifest_json_.empty() && !child.grants_.empty()) {
      auto earlier = workflows.started_before_manifests(parent.id_);
      if (!earlier)
        return refuse("internal_error", "the parent's lineage cannot be read");
      auto held = workflows.grants(parent.id_);
      if (!held)
        return refuse("internal_error", "the parent's grants cannot be read");
      auto const holds = [&held](std::string const& name) {
        return std::ranges::contains(*held, name, &store::capability_grant::capability_);
      };
      // A start that names a grant the parent does not hold is refused for that, where the grants are narrowed.
      if (!*earlier && (!grant_names || std::ranges::all_of(*grant_names, holds))) {
        for (auto const& need : child.grants_) {
          if (!holds(need.capability_) || (grant_names && !std::ranges::contains(*grant_names, need.capability_)))
            return refuse("child_needs", std::format("{} needs {}, which its parent does not give it",
                                                     (**resolved).qualified_name_, need.capability_));
        }
      }
    }
    auto missing = bundles.missing_pools((**resolved).id_);
    if (!missing)
      return refuse("internal_error", "the bundle's pools cannot be read");
    if (!missing->empty())
      return refuse("pool_unavailable", std::format("the bundle names pool {}, which this host does not have", missing->front()));
    if (!child.manifest_json_.empty() &&
        workflow::validate_contract(child.input_contract_json_, workflow::contract_subject::input))
      return refuse("internal_error", "the bundle's input contract is unusable");
    auto canonical_input = canonical(input_json);
    if (!canonical_input)
      return refuse("invalid_argument", canonical_input.error());
    auto const exempt = child.manifest_json_.empty() ? std::span<const std::string_view>{} : options_member;
    if (auto rejected =
            workflow::check_contract(child.input_contract_json_, *canonical_input, workflow::contract_subject::input, exempt))
      return refuse("invalid_argument", *rejected);
    auto resolution = workflow::child_resolution{.definition_id_ = (**resolved).definition_id_, .refusal_json_ = std::nullopt};
    if (!child.manifest_json_.empty()) {
      auto filled = fill_options(child.manifest_json_, *canonical_input);
      if (!filled)
        return refuse("invalid_argument", filled.error());
      if (*filled != *canonical_input)
        resolution.input_json_ = std::move(*filled);
    }
    return resolution;
  };
}

auto read_installed_content(runtime& host, std::string_view name, std::uint64_t version, std::string_view principal)
    -> std::expected<bundle_content, error> {
  auto found = version <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
                   ? host.bundles().find(name, version)
                   : std::optional<store::workflow_bundle>{};
  if (!found) {
    return std::unexpected(from_store(found.error()));
  }
  if (!*found || !std::ranges::contains((**found).identity_.authorized_principals_, principal)) {
    return std::unexpected(error(error_code::not_found, "host-installed workflow bundle does not exist"));
  }
  return content_of(host, **found, principal);
}

auto start_bundle_run(runtime& host, bundle_start const& request) -> std::expected<store::workflow_run, error> {
  if (host.read_only()) {
    return std::unexpected(write_refused());
  }
  if (request.principal_.empty() || request.request_key_.empty() || request.name_.empty()) {
    return invalid("a bundle start needs a bundle name, a principal and a request key");
  }
  auto const canonical_input = canonical(request.input_json_);
  auto const effects = resolve_effects(request.effects_, request.budget_.effect_log_bytes_ ? request.budget_ : host.budget());
  if (!effects) {
    return std::unexpected(effects.error());
  }
  // The digest covers the whole request, so reusing the key for a different start conflicts.
  auto const digest = crypto::sha256_hex(std::format("bundle.start\n{}\n{}\n{}\n{}{}{}", request.name_,
                                                     request.version_ ? std::to_string(*request.version_) : "published",
                                                     canonical_input.value_or(request.input_json_), request.auto_resume_,
                                                     effects_digest_line(*effects), slots_digest_line(request.slots_)));
  auto const identity =
      store::request_identity{.scope_ = request.principal_, .key_ = request.request_key_, .operation_digest_ = digest};
  auto const refuse = [&](std::string_view code, std::string message) -> std::expected<store::workflow_run, error> {
    auto refused = host.bundles().fail_request(
        identity, store::request_failure{.error_code_ = std::string{code}, .error_message_ = std::move(message)}, utc_now());
    if (refused) {
      return std::unexpected(error(error_code::store, "a recorded bundle refusal did not report its outcome"));
    }
    return std::unexpected(from_store(refused.error()));
  };

  // A retry of a request that already succeeded returns its run without re-deciding anything.
  auto replayed = host.bundles().replay_start(identity);
  if (!replayed) {
    return std::unexpected(from_store(replayed.error()));
  }
  if (*replayed) {
    auto run = host.workflows().run(**replayed);
    if (!run || !*run) {
      return std::unexpected(error(error_code::store, "a replayed bundle start names a missing run"));
    }
    return std::move(**run);
  }

  auto resolved =
      request.version_ ? host.bundles().find(request.name_, *request.version_) : host.bundles().published(request.name_);
  if (!resolved) {
    return std::unexpected(from_store(resolved.error()));
  }
  // Unknown, unauthorized and retired are one answer, so a start cannot discover what is installed.
  if (!*resolved || !std::ranges::contains((**resolved).identity_.authorized_principals_, request.principal_)) {
    return refuse("not_found", "host-installed workflow bundle does not exist");
  }
  auto const& bundle = **resolved;
  auto        state  = host.bundles().admission_state(bundle.id_);
  if (!state || !*state) {
    return std::unexpected(error(error_code::store, "the bundle has no admission lifecycle record"));
  }
  if (**state == store::bundle_admission_state::retired) {
    return refuse("not_found", "host-installed workflow bundle does not exist");
  }
  // Not recorded under the request: the host converts the bundle and publishes it, and the same start then runs.
  if (bundle.identity_.manifest_json_.empty()) {
    return std::unexpected(error(error_code::refused, earlier_form_refusal(std::format("bundle {}", bundle.qualified_name_),
                                                                           earlier_form_fields(!bundle.identity_.pools_.empty()),
                                                                           host.convert_command(), "<folder>")));
  }
  if (auto unusable = workflow::validate_contract(bundle.identity_.input_contract_json_, workflow::contract_subject::input)) {
    return std::unexpected(error(error_code::invalid, std::format("the bundle's input contract is unusable: {}", *unusable)));
  }
  if (!canonical_input) {
    return refuse("invalid_argument", canonical_input.error());
  }
  if (auto rejected = workflow::check_contract(bundle.identity_.input_contract_json_, *canonical_input,
                                               workflow::contract_subject::input, options_member)) {
    return refuse("invalid_argument", std::move(*rejected));
  }
  auto const filled_input = fill_options(bundle.identity_.manifest_json_, *canonical_input);
  if (!filled_input) {
    return refuse("invalid_argument", filled_input.error());
  }
  auto admitted = resolve_budget(host.budget(), request.budget_);
  if (!admitted) {
    return std::unexpected(std::move(admitted.error()));
  }
  auto const [policy, budget] = store::admission_snapshots(*admitted);
  if (auto const ceiling = input_byte_ceiling(budget); ceiling && filled_input->size() > *ceiling) {
    return refuse("resource_exhausted", "input exceeds the admitted input byte ceiling");
  }

  if (!request.slots_.empty()) {
    // Not recorded under the request, as it is the host's to set right.
    if (!host.accepts_slot_code()) {
      return std::unexpected(error(error_code::refused, "slot_not_accepted\nthis host takes no code for a slot"));
    }
    if (auto unusable = unusable_slots(bundle, request.slots_)) {
      return refuse(unusable->first, std::move(unusable->second));
    }
  }

  // A pool the host doesn't have refuses the start. Not recorded under the request, as it is the host's to set right.
  auto missing = host.bundles().missing_pools(bundle.id_);
  if (!missing) {
    return std::unexpected(from_store(missing.error()));
  }
  if (!missing->empty()) {
    return std::unexpected(
        error(error_code::refused,
              std::format("pool_unavailable\nthe bundle names pool {}, which this host does not have", missing->front())));
  }

  // A start through the bundle requests exactly the bundle's grants, their blanks filled from the input, subject to
  // the host's policy.
  auto const needs = fill_blanks(bundle.identity_.grants_, *filled_input);
  if (!needs) {
    return refuse("invalid_argument", needs.error());
  }
  if (auto admitted_grants = host.admit_grants(request.principal_, *needs); !admitted_grants) {
    return std::unexpected(std::move(admitted_grants.error()));
  }

  // Not recorded under the request: it is the host's to set right.
  if (!host.runs_bundle_activities() && !declared_activities(bundle.identity_.manifest_json_).empty()) {
    return std::unexpected(error(error_code::refused,
                                 "bundle_activities_refused\nthe bundle has Lua activities of its own, which this host "
                                 "does not run"));
  }

  // The host's check is asked last, of a start that is otherwise admitted: a question holds it.
  auto content = bundle_content{};
  if (host.checks_starts()) {
    auto read = content_of(host, bundle, request.principal_);
    if (!read) {
      return std::unexpected(std::move(read.error()));
    }
    content = std::move(*read);
  }
  auto const run_id = host.new_identifier();
  auto const asked  = host.check_start(start_subject{.run_id_            = run_id,
                                                     .principal_         = request.principal_,
                                                     .bundle_name_       = request.name_,
                                                     .bundle_version_    = bundle.identity_.version_,
                                                     .grants_            = *needs,
                                                     .slots_             = request.slots_,
                                                     .content_sha256_    = content.content_sha256_,
                                                     .children_          = content.children_,
                                                     .kept_host_modules_ = content.kept_host_modules_});
  if (!asked) {
    return std::unexpected(asked.error());
  }
  auto const started_at = utc_now();
  auto       hold       = std::optional<store::new_start_hold>{};
  if (*asked) {
    auto made = make_hold(host, **asked, std::chrono::milliseconds{admitted->run_deadline_ms_.amount_}, started_at);
    if (!made) {
      return std::unexpected(std::move(made.error()));
    }
    hold = std::move(*made);
  }
  auto created = host.workflows().create_run(
      store::new_workflow_run{.id_                    = run_id,
                              .definition_id_         = bundle.definition_id_,
                              .parent_run_id_         = std::nullopt,
                              .root_run_id_           = std::nullopt,
                              .continued_from_run_id_ = std::nullopt,
                              .history_generation_    = 0,
                              .parent_command_key_    = std::nullopt,
                              .input_json_            = *filled_input,
                              .policy_snapshot_json_  = std::string{policy},
                              .budget_snapshot_json_  = std::string{budget},
                              .auto_resume_           = request.auto_resume_,
                              .event_id_              = host.new_identifier(),
                              .correlation_id_        = run_id,
                              .started_payload_json_  = {},
                              .created_at_            = started_at,
                              .grants_                = *needs,
                              .effects_               = *effects,
                              .slots_                 = kept_slots(request.slots_)},
      identity,
      [&filled_input](store::workflow_definition const& definition) -> std::expected<std::string, store::error> {
        return started_payload(definition, *filled_input);
      },
      std::nullopt, store::new_bundle_admission{.bundle_id_ = bundle.id_, .principal_ = request.principal_}, std::move(hold));
  if (!created) {
    return std::unexpected(from_store(created.error()));
  }
  return std::move(*created);
}

auto start_script_run(runtime& host, script_start const& request) -> std::expected<store::workflow_run, error> {
  if (host.read_only()) {
    return std::unexpected(write_refused());
  }
  if (request.source_.empty() || request.name_.empty() || request.principal_.empty()) {
    return invalid("a script run needs a source, a name and a principal");
  }
  auto const canonical_input = canonical(request.input_json_);
  if (!canonical_input) {
    return invalid(canonical_input.error());
  }
  auto const effects = resolve_effects(request.effects_, request.budget_.effect_log_bytes_ ? request.budget_ : host.budget());
  if (!effects) {
    return std::unexpected(effects.error());
  }
  auto const engine_version = request.engine_version_.empty() ? host.default_engine_version() : request.engine_version_;
  if (!host.evaluators().find(engine_version)) {
    return invalid(std::format("this runtime serves no engine version {}", engine_version));
  }
  auto const source_sha256 = crypto::sha256_hex(request.source_);
  auto const name          = std::format("script:{}", request.name_);
  auto       grants        = normalized_grants(request.grants_);
  if (!grants) {
    return std::unexpected(std::move(grants.error()));
  }
  if (auto admitted_grants = host.admit_grants(request.principal_, *grants); !admitted_grants) {
    return std::unexpected(std::move(admitted_grants.error()));
  }
  auto const grants_line = grants_digest_line(*grants);

  // Modules load from `lua-5.5-v10`, with the host's added to the script's own.
  auto modules = std::vector<store::definition_module>{};
  if (loads_modules(engine_version)) {
    auto merged = with_host_modules(request.modules_, host.lua_modules());
    if (!merged) {
      return std::unexpected(std::move(merged.error()));
    }
    modules = std::move(*merged);
  } else if (!request.modules_.empty()) {
    return invalid(std::format("modules need lua-5.5-v10 or later, not {}", engine_version));
  }
  // The module map's names and digests, as one digest; empty without modules, so a start without them keeps the
  // request digest it always had.
  auto modules_digest = std::string{};
  if (!modules.empty()) {
    auto listing = std::string{};
    for (auto const& module : modules) {
      listing += std::format("{}\n{}\n", module.name_, module.source_sha256_);
    }
    modules_digest = crypto::sha256_hex(listing);
  }
  auto const same_modules = [&modules](store::workflow_definition const& stored) {
    return std::ranges::equal(stored.modules_, modules, [](auto const& one, auto const& other) {
      return one.name_ == other.name_ && one.source_sha256_ == other.source_sha256_;
    });
  };

  auto admitted = resolve_budget(host.budget(), request.budget_);
  if (!admitted) {
    return std::unexpected(std::move(admitted.error()));
  }
  auto const [policy, budget] = store::admission_snapshots(*admitted);

  // Finding or adding the definition, the run and its owner commit together: every operation joins this
  // transaction. Taking the write lock before the lookup serializes concurrent starts of one script,
  // from this connection or another process, so the second finds the definition the first added.
  store::sqlite::writer_transaction transaction(host.database().native_handle());
  if (auto begun = transaction.begin("begin script run"); !begun) {
    return std::unexpected(from_store(begun.error()));
  }

  // Reuse a generated definition with the same name, source and engine version; otherwise add the
  // next version of the name. Definitions are immutable, so an edited script is a new version.
  std::optional<std::string> definition_id;
  std::uint64_t              next_version = 1;
  std::optional<std::string> cursor;
  while (true) {
    auto page = host.workflows().definitions_page(cursor ? std::optional<std::string_view>{*cursor} : std::nullopt, 101);
    if (!page) {
      return std::unexpected(from_store(page.error()));
    }
    for (auto const& summary : *page) {
      if (summary.name_ != name) {
        continue;
      }
      next_version = std::max(next_version, summary.version_ + 1);
      if (summary.source_sha256_ == source_sha256 && summary.engine_version_ == engine_version) {
        if (modules.empty()) {
          definition_id = summary.id_;
        } else if (auto stored = host.workflows().definition(summary.id_); stored && *stored && same_modules(**stored)) {
          definition_id = summary.id_;
        }
      }
    }
    if (page->size() < 101) {
      break;
    }
    cursor = page->back().id_;
  }
  auto const now = utc_now();
  if (!definition_id) {
    auto const id = host.new_identifier();
    auto inserted = host.workflows().insert_definition(store::workflow_definition{.id_                  = id,
                                                                                  .name_                = name,
                                                                                  .version_             = next_version,
                                                                                  .source_              = request.source_,
                                                                                  .source_sha256_       = source_sha256,
                                                                                  .lua_version_         = "5.5",
                                                                                  .engine_version_      = engine_version,
                                                                                  .capabilities_json_   = "{}",
                                                                                  .default_policy_json_ = "{}",
                                                                                  .origin_ = store::workflow_origin::generated,
                                                                                  .created_by_session_id_ = std::nullopt,
                                                                                  .created_at_            = now,
                                                                                  .modules_               = modules});
    if (!inserted) {
      return std::unexpected(from_store(inserted.error()));
    }
    definition_id = id;
  }
  auto definition = host.workflows().definition(*definition_id);
  if (!definition || !*definition) {
    return std::unexpected(error(error_code::store, "the script's definition cannot be read back"));
  }

  // With a key, the start goes through the request ledger: a retry of the same start returns the first run, and the
  // key reused for another start is a conflict. The digest covers what the start decides, as a bundle start's does.
  auto identity = std::optional<store::request_identity>{};
  if (!request.request_key_.empty()) {
    identity = store::request_identity{
        .scope_            = request.principal_,
        .key_              = request.request_key_,
        .operation_digest_ = crypto::sha256_hex(std::format("run.start\n{}\n{}\n{}\n{}\n{}{}{}", request.name_, source_sha256,
                                                            engine_version, *canonical_input, request.auto_resume_,
                                                            modules_digest.empty() ? std::string{} : "\n" + modules_digest,
                                                            grants_line.empty() ? std::string{} : "\ngrants " + grants_line) +
                                                effects_digest_line(*effects))};
  }
  auto const run_id  = host.new_identifier();
  auto       created = host.workflows().create_run(
      store::new_workflow_run{.id_                    = run_id,
                              .definition_id_         = *definition_id,
                              .parent_run_id_         = std::nullopt,
                              .root_run_id_           = std::nullopt,
                              .continued_from_run_id_ = std::nullopt,
                              .history_generation_    = 0,
                              .parent_command_key_    = std::nullopt,
                              .input_json_            = *canonical_input,
                              .policy_snapshot_json_  = policy,
                              .budget_snapshot_json_  = budget,
                              .auto_resume_           = request.auto_resume_,
                              .event_id_              = host.new_identifier(),
                              .correlation_id_        = run_id,
                              .started_payload_json_  = started_payload(**definition, *canonical_input),
                              .created_at_            = now,
                              .grants_                = std::move(*grants),
                              .effects_               = *effects},
      identity);
  if (!created) {
    return std::unexpected(from_store(created.error()));
  }
  if (created->id_ != run_id) {
    // A replay: the first start added the owner.
    if (auto committed = transaction.commit("commit script run replay"); !committed) {
      return std::unexpected(from_store(committed.error()));
    }
    return std::move(*created);
  }
  if (auto owned = host.controls().add_owner(store::new_run_owner{.run_id_       = run_id,
                                                                  .principal_    = request.principal_,
                                                                  .lineage_kind_ = "direct",
                                                                  .lineage_ref_  = std::nullopt,
                                                                  .created_at_   = now});
      !owned) {
    return std::unexpected(from_store(owned.error()));
  }
  if (auto committed = transaction.commit("commit script run"); !committed) {
    return std::unexpected(from_store(committed.error()));
  }
  return std::move(*created);
}

auto check_script(runtime& host, std::string_view source, std::string_view engine_version, std::string_view input_json,
                  std::vector<store::definition_module> modules) -> std::expected<workflow::evaluation_result, error> {
  auto const version      = engine_version.empty() ? host.default_engine_version() : std::string{engine_version};
  auto const registration = host.evaluators().find(version);
  if (!registration) {
    return invalid(std::format("this runtime serves no engine version {}", version));
  }
  if (loads_modules(version)) {
    auto merged = with_host_modules(std::move(modules), host.lua_modules());
    if (!merged) {
      return std::unexpected(std::move(merged.error()));
    }
    modules = std::move(*merged);
  } else if (!modules.empty()) {
    return invalid(std::format("modules need lua-5.5-v10 or later, not {}", version));
  }
  auto const now     = utc_now();
  auto const context = workflow::evaluation_context{
      .definition_ = store::workflow_definition{.id_                    = "00000000-0000-7000-8000-000000000000",
                                                .name_                  = "script:check",
                                                .version_               = 1,
                                                .source_                = std::string{source},
                                                .source_sha256_         = crypto::sha256_hex(source),
                                                .lua_version_           = "5.5",
                                                .engine_version_        = version,
                                                .capabilities_json_     = "{}",
                                                .default_policy_json_   = "{}",
                                                .origin_                = store::workflow_origin::generated,
                                                .created_by_session_id_ = std::nullopt,
                                                .created_at_            = now,
                                                .modules_               = std::move(modules)},
      .run_        = store::workflow_run{.id_                      = "00000000-0000-7000-8000-000000000001",
                                         .definition_id_           = "00000000-0000-7000-8000-000000000000",
                                         .parent_run_id_           = std::nullopt,
                                         .root_run_id_             = "00000000-0000-7000-8000-000000000001",
                                         .continued_from_run_id_   = std::nullopt,
                                         .history_generation_      = 0,
                                         .parent_command_key_      = std::nullopt,
                                         .status_                  = store::run_status::running,
                                         .input_json_              = std::string{input_json},
                                         .result_json_             = std::nullopt,
                                         .error_json_              = std::nullopt,
                                         .policy_snapshot_json_    = "{}",
                                         .budget_snapshot_json_    = "{}",
                                         .auto_resume_             = false,
                                         .control_intent_          = std::nullopt,
                                         .control_generation_      = 0,
                                         .control_origin_run_id_   = std::nullopt,
                                         .control_requested_at_    = std::nullopt,
                                         .cancellation_generation_ = 0,
                                         .replay_count_            = 0,
                                         .resume_count_            = 0,
                                         .last_event_sequence_     = 1,
                                         .started_at_              = now,
                                         .suspended_at_            = std::nullopt,
                                         .completed_at_            = std::nullopt,
                                         .created_at_              = now,
                                         .updated_at_              = now},
      .history_    = {},
      .activities_ = {},
  };
  std::optional<workflow::evaluation_result> result;
  async::manual_executor                     executor;
  {
    async::task_scope scope(executor);
    auto              body = [&]() -> async::task<void> { result = co_await registration->handler_(context); };
    if (!scope.spawn(body())) {
      return std::unexpected(error(error_code::execution, "the check scope refused the evaluation"));
    }
    executor.run_until_idle();
    if (auto joined = scope.join(); !joined.failures_.empty()) {
      return std::unexpected(error(error_code::execution, "the script evaluation ended with an exception"));
    }
  }
  if (!result) {
    return std::unexpected(error(error_code::execution, "the script evaluation did not finish"));
  }
  return std::move(*result);
}

auto runtime::settle_start(std::string_view run_id, store::start_decision decision, std::string_view principal,
                           std::string_view request_key) -> std::expected<store::workflow_run, error> {
  if (read_only()) {
    return std::unexpected(write_refused());
  }
  auto const stored = [](store::error const& failed) { return std::unexpected(from_store(failed)); };
  auto const absent = [] { return std::unexpected(error(error_code::not_found, "workflow run does not exist")); };
  auto       run    = workflows().run(run_id);
  if (!run) {
    return stored(run.error());
  }
  if (!*run) {
    return absent();
  }
  // Ownership is judged before the host's check is asked, so that a stranger learns nothing from it.
  auto owners = workflows().run_principals((**run).root_run_id_);
  if (!owners) {
    return stored(owners.error());
  }
  if (!std::ranges::contains(*owners, principal)) {
    return absent();
  }
  auto hold = workflows().start_hold_of(run_id);
  if (!hold) {
    return stored(hold.error());
  }
  if (!*hold) {
    return std::unexpected(error(error_code::refused, "not_held\nthe run's start was never held"));
  }
  if (decision == store::start_decision::admit && (**hold).state_ == store::start_hold_state::held) {
    // Without a check nothing says what the person was asked about is now allowed.
    if (!checks_starts()) {
      return std::unexpected(error(error_code::refused, "still_held\nthis host cannot check a start, so it admits none"));
    }
    auto starter = workflows().bundle_starter_of(run_id);
    if (!starter) {
      return stored(starter.error());
    }
    auto grants = workflows().grants(run_id);
    if (!grants) {
      return stored(grants.error());
    }
    if (!*starter) {
      return std::unexpected(error(error_code::store, "a held run has no bundle admission"));
    }
    // A person's answer admits no more than a start of today would be allowed: the bundle may still start, and the
    // grants still fit the policy.
    auto bundle = bundles().find((**starter).bundle_name_, (**starter).bundle_version_);
    if (!bundle || !*bundle) {
      return std::unexpected(error(error_code::store, "a held run names a missing bundle"));
    }
    auto state = bundles().admission_state((**bundle).id_);
    if (!state || !*state) {
      return std::unexpected(error(error_code::store, "the bundle has no admission lifecycle record"));
    }
    if (**state == store::bundle_admission_state::retired) {
      return std::unexpected(
          error(error_code::refused, std::format("still_held\nthe bundle {} was retired; refuse the start or cancel the run",
                                                 (**bundle).qualified_name_)));
    }
    if (auto allowed = admit_grants((**starter).principal_, *grants); !allowed) {
      return std::unexpected(
          error(error_code::refused,
                std::format("still_held\n{}", allowed.error().message().substr(allowed.error().message().find('\n') + 1))));
    }
    auto kept = workflows().run_slots(run_id);
    if (!kept) {
      return stored(kept.error());
    }
    auto slots = std::vector<slot_code>{};
    for (auto const& slot : *kept) {
      slots.push_back({.name_ = slot.name_, .source_ = slot.source_});
    }
    auto content = content_of(*this, **bundle, (**starter).principal_);
    if (!content) {
      auto const why = content.error().message();
      return std::unexpected(content.error().code() == error_code::refused
                                 ? error(error_code::refused, std::format("still_held\n{}", why.substr(why.find('\n') + 1)))
                                 : std::move(content.error()));
    }
    auto asked = check_start(start_subject{.run_id_            = run_id,
                                           .principal_         = (**starter).principal_,
                                           .bundle_name_       = (**starter).bundle_name_,
                                           .bundle_version_    = (**starter).bundle_version_,
                                           .grants_            = *grants,
                                           .slots_             = slots,
                                           .content_sha256_    = content->content_sha256_,
                                           .children_          = content->children_,
                                           .kept_host_modules_ = content->kept_host_modules_});
    if (!asked) {
      return std::unexpected(std::move(asked.error()));
    }
    if (*asked) {
      return std::unexpected(
          error(error_code::refused, std::format("still_held\nthe start is still not allowed: {}", (**asked).prompt_)));
    }
  }
  auto const admit    = decision == store::start_decision::admit;
  auto const response = std::string{admit ? R"("approve")" : R"("reject")"};
  auto const digest   = crypto::sha256_hex(response);
  auto const id       = (**hold).interaction_id_;
  auto       answered = interactions().answer(store::interaction_answer_request{
      .lineage_ref_           = std::nullopt,
      .interaction_id_        = id,
      .response_json_         = response,
      .response_sha256_       = digest,
      .expected_run_sequence_ = std::nullopt,
      .event_id_              = new_identifier(),
      .correlation_id_        = id,
      .answered_at_           = utc_now(),
      .request_ =
          store::request_identity{.scope_            = std::string{principal},
                                  .key_              = request_key.empty() ? new_identifier() : std::string{request_key},
                                  .operation_digest_ = crypto::sha256_hex(std::format("settle_start\n{}\n{}", id, digest))},
      .start_decision_  = decision,
      .failed_event_id_ = admit ? std::string{} : new_identifier(),
  });
  if (!answered) {
    return stored(answered.error());
  }
  auto settled_run = workflows().run(run_id);
  if (!settled_run || !*settled_run) {
    return std::unexpected(error(error_code::store, "a settled run cannot be read back"));
  }
  return std::move(**settled_run);
}

} // namespace centurion::engine::runtime
