/// @file
/// @brief Implements bundle loading (moved from Centurion's daemon) and starting bundle and script runs.
module centurion.engine.runtime;

import std;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.async;

namespace centurion::engine::runtime {

namespace {

constexpr std::string_view manifest_file            = "bundle.json";
constexpr std::int64_t     supported_schema_version = 1;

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

auto from_store(store::error const& failure) -> error {
  auto const code = failure.code() == store::error_code::invalid_state  ? error_code::refused
                    : failure.code() == store::error_code::conflict     ? error_code::conflict
                    : failure.code() == store::error_code::not_found    ? error_code::not_found
                    : failure.code() == store::error_code::invalid_data ? error_code::invalid
                                                                        : error_code::store;
  return error(code, std::string(failure.message()));
}

// The JSON type names an input contract may declare, as a value has them.
auto declared_type_name(json::value const& element) -> std::string_view {
  switch (element.type()) {
  case json::value_type::object:
    return "object";
  case json::value_type::array:
    return "array";
  case json::value_type::string:
    return "string";
  case json::value_type::signed_integer:
  case json::value_type::unsigned_integer:
  case json::value_type::floating:
    return "number";
  case json::value_type::boolean:
    return "boolean";
  case json::value_type::null:
    return "null";
  }
  return "unknown";
}

auto is_declarable_type(std::string_view name) noexcept -> bool {
  return name == "null" || name == "number" || name == "string" || name == "boolean" || name == "object" || name == "array" ||
         name == "any";
}

// A host-installed contract that is not usable is a host defect, reported rather than guessed past.
auto validate_contract(json::document const& contract) -> std::optional<std::string> {
  auto const version = contract.at_key("schema_version").and_then([](json::value v) { return v.get<std::int64_t>(); });
  if (!version || *version != 1) {
    return "input contract requires schema_version 1";
  }
  if (!contract.at_key("additional_properties").and_then([](json::value v) { return v.get<bool>(); })) {
    return "input contract requires a boolean additional_properties";
  }
  auto const required = contract.at_key("required").and_then([](json::value v) { return v.get_object(); });
  if (!required) {
    return "input contract requires a required object";
  }
  for (auto const [name, declared] : *required) {
    auto const type = declared.get<std::string_view>();
    if (!type || !is_declarable_type(*type)) {
      return std::format("input contract declares an unknown type for field {}", name);
    }
  }
  return std::nullopt;
}

// Checks a caller's input against a contract: required top-level fields and their types, and whether
// undeclared fields are admitted. Returns the refusal, deterministic so it can be recorded and replayed.
auto check_input(json::document const& contract, json::value const& input) -> std::optional<std::string> {
  auto const fields = input.get_object();
  if (!fields) {
    return "input must be a JSON object";
  }
  auto const required = contract.at_key("required").and_then([](json::value v) { return v.get_object(); });
  for (auto const [name, declared] : *required) {
    auto const supplied = input.at_key(name);
    if (!supplied) {
      return std::format("input is missing required field {}", name);
    }
    auto const expected = declared.get<std::string_view>().value_or("any");
    if (expected != "any" && declared_type_name(*supplied) != expected) {
      return std::format("input field {} must be a {}", name, expected);
    }
  }
  auto const additional = contract.at_key("additional_properties").and_then([](json::value v) { return v.get<bool>(); });
  if (additional && !*additional) {
    auto const declared = contract.at_key("required");
    for (auto const [name, ignored] : *fields) {
      static_cast<void>(ignored);
      if (!declared->at_key(name)) {
        // The name is the caller's, so its echo is bounded.
        auto const shown = name.size() > 64 ? std::format("{}...", name.substr(0, 64)) : std::string{name};
        return std::format("input field {} is not declared by the bundle", shown);
      }
    }
  }
  return std::nullopt;
}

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
// manifests and installation

// ---------------------------------------------------------------------------
// grants

namespace {

auto parse_grants_value(json::value const& element) -> std::expected<std::vector<store::capability_grant>, error> {
  auto list = element.get_array();
  if (!list) {
    return invalid("grants must be an array of {\"capability\": name, \"limits\": {…}}");
  }
  std::vector<store::capability_grant> grants;
  for (auto const entry : *list) {
    auto members = entry.get_object();
    if (!members) {
      return invalid("each grant must be an object with a capability and optional limits");
    }
    auto grant = store::capability_grant{};
    for (auto const [key, value] : *members) {
      if (key == "capability") {
        auto name = value.get<std::string>();
        if (!name || !capability::valid_name(*name)) {
          return invalid("a grant's capability is 1 to 64 characters of a-z, 0-9, '_' and '.'");
        }
        grant.capability_ = std::move(*name);
      } else if (key == "limits") {
        if (value.type() != json::value_type::object) {
          return invalid("a grant's limits must be a JSON object");
        }
        auto limits = json::minify(value);
        if (!limits) {
          return invalid(std::format("a grant's limits can't be canonicalized: {}", limits.error().message()));
        }
        grant.limits_json_ = std::move(*limits);
      } else {
        return invalid(std::format("unknown grant key '{}'", key));
      }
    }
    if (grant.capability_.empty()) {
      return invalid("each grant must name its capability");
    }
    grants.push_back(std::move(grant));
  }
  std::ranges::sort(grants, {}, &store::capability_grant::capability_);
  if (auto const twice = std::ranges::adjacent_find(grants, {}, &store::capability_grant::capability_); twice != grants.end()) {
    return invalid(std::format("capability {} is granted twice", twice->capability_));
  }
  return grants;
}

} // namespace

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

auto parse_grants_json(std::string_view text) -> std::expected<std::vector<store::capability_grant>, error> {
  auto document = json::document::parse(text);
  if (!document) {
    return invalid(std::format("grants are not JSON: {}", document.error().message()));
  }
  return parse_grants_value(document->root());
}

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

auto parse_bundle_manifest(std::string_view text) -> std::expected<bundle_manifest, error> {
  auto document = json::document::parse(text);
  if (!document) {
    return invalid(std::format("manifest is not JSON: {}", document.error().message()));
  }
  auto root = document->root().get_object();
  if (!root) {
    return invalid("manifest is not a JSON object");
  }
  bundle_manifest          manifest;
  bool                     saw_schema_version = false;
  bool                     saw_input_contract = false;
  std::vector<std::string> missing;
  // The manifest is closed: an unknown key is refused, never ignored, so a misspelled
  // `authorized_principals` is a spelling error rather than an inert bundle.
  for (auto const [key, element] : *root) {
    auto const non_empty_text = [&](std::string_view field) -> std::expected<std::string, error> {
      auto text_value = element.get<std::string>();
      if (!text_value || text_value->empty()) {
        return invalid(std::format("{} must be a non-empty string", field));
      }
      return std::move(*text_value);
    };
    if (key == "schema_version") {
      auto const value = element.get<std::int64_t>();
      if (!value || *value != supported_schema_version) {
        return invalid(std::format("schema_version must be {}", supported_schema_version));
      }
      saw_schema_version = true;
    } else if (key == "name") {
      auto value = non_empty_text("name");
      if (!value) {
        return std::unexpected(std::move(value.error()));
      }
      manifest.name_ = std::move(*value);
    } else if (key == "version") {
      auto const value = element.get<std::uint64_t>();
      if (!value || *value == 0) {
        return invalid("version must be an integer greater than zero");
      }
      manifest.version_ = *value;
    } else if (key == "entry") {
      auto value = non_empty_text("entry");
      if (!value) {
        return std::unexpected(std::move(value.error()));
      }
      manifest.entry_ = std::move(*value);
    } else if (key == "lua_version") {
      auto value = non_empty_text("lua_version");
      if (!value) {
        return std::unexpected(std::move(value.error()));
      }
      manifest.lua_version_ = std::move(*value);
    } else if (key == "engine_version") {
      auto value = non_empty_text("engine_version");
      if (!value) {
        return std::unexpected(std::move(value.error()));
      }
      manifest.engine_version_ = std::move(*value);
    } else if (key == "input_contract") {
      if (element.type() != json::value_type::object) {
        return invalid("input_contract must be a JSON object");
      }
      // Minified so the frozen contract and its digest are the host's canonical rendering.
      auto contract = json::minify(element);
      if (!contract) {
        return invalid(std::format("input_contract cannot be canonicalized: {}", contract.error().message()));
      }
      manifest.input_contract_json_ = std::move(*contract);
      saw_input_contract            = true;
    } else if (key == "authorized_principals") {
      auto principals = element.get_array();
      if (!principals) {
        return invalid("authorized_principals must be an array of strings");
      }
      for (auto const principal : *principals) {
        auto value = principal.get<std::string>();
        if (!value || value->empty()) {
          return invalid("authorized_principals must hold non-empty strings");
        }
        manifest.authorized_principals_.push_back(std::move(*value));
      }
    } else if (key == "pools") {
      auto members = element.get_object();
      if (!members) {
        return invalid("pools must be an object of pool names to slots");
      }
      for (auto const [pool, slots] : *members) {
        auto const most = slots.get<std::int64_t>();
        if (!store::valid_pool_name(pool)) {
          return invalid("a pool's name is 1 to 64 characters of a-z, 0-9, '_', '.' and '-'");
        }
        if (!most || *most < 1 || *most > std::int64_t{store::max_pool_slots}) {
          return invalid(std::format("pools.{} must be an integer from 1 to {}", pool, store::max_pool_slots));
        }
        if (std::ranges::contains(manifest.pools_, std::string{pool}, &store::pool_use::pool_)) {
          return invalid(std::format("pool {} is named twice", pool));
        }
        manifest.pools_.push_back({.pool_ = std::string{pool}, .slots_ = static_cast<std::uint32_t>(*most)});
      }
      std::ranges::sort(manifest.pools_, {}, &store::pool_use::pool_);
    } else if (key == "grants") {
      auto grants = parse_grants_value(element);
      if (!grants) {
        return std::unexpected(std::move(grants.error()));
      }
      manifest.grants_ = std::move(*grants);
    } else {
      return invalid(std::format("unknown manifest key '{}'", key));
    }
  }
  for (auto const& [present, name] : std::array{
           std::pair{saw_schema_version, "schema_version"},
           std::pair{!manifest.name_.empty(), "name"},
           std::pair{manifest.version_ != 0, "version"},
           std::pair{!manifest.entry_.empty(), "entry"},
           std::pair{!manifest.lua_version_.empty(), "lua_version"},
           std::pair{!manifest.engine_version_.empty(), "engine_version"},
           std::pair{saw_input_contract, "input_contract"},
       }) {
    if (!present) {
      missing.emplace_back(name);
    }
  }
  if (!missing.empty()) {
    std::string joined;
    for (auto const& name : missing) {
      joined += joined.empty() ? name : std::format(", {}", name);
    }
    return invalid(std::format("manifest is missing required key(s): {}", joined));
  }
  return manifest;
}

// ---------------------------------------------------------------------------
// Lua modules

auto loads_modules(std::string_view engine_version) -> bool {
  constexpr auto prefix = std::string_view{"lua-5.5-v"};
  if (!engine_version.starts_with(prefix)) {
    return false;
  }
  auto const    digits      = engine_version.substr(prefix.size());
  std::uint64_t number      = 0;
  auto const [end, failure] = std::from_chars(digits.data(), digits.data() + digits.size(), number);
  return failure == std::errc{} && end == digits.data() + digits.size() && number >= 10U;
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

auto read_bundle(std::filesystem::path const& directory) -> std::expected<bundle_manifest, error> {
  auto text = read_file(directory / manifest_file);
  if (!text) {
    return std::unexpected(std::move(text.error()));
  }
  auto manifest = parse_bundle_manifest(*text);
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
  return manifest;
}

auto install_bundles(store::bundle_repository& bundles, std::filesystem::path const& directory,
                     const std::function<std::string()>& identifiers, store::timestamp installed_at,
                     std::span<const lua_module> host_modules) -> std::expected<std::vector<installed_bundle_report>, error> {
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
      return std::unexpected(
          error(failed.code(), std::format("bundle '{}': {}", bundle_directory.filename().string(), failed.message())));
    };
    auto manifest = read_bundle(bundle_directory);
    if (!manifest) {
      return named(manifest.error());
    }
    if (loads_modules(manifest->engine_version_)) {
      auto modules = with_host_modules(std::move(manifest->modules_), host_modules);
      if (!modules) {
        return named(modules.error());
      }
      manifest->modules_ = std::move(*modules);
    }
    auto installed = bundles.install(store::install_workflow_bundle_request{
        .id_           = identifiers(),
        .identity_     = store::workflow_bundle_identity{.name_                  = manifest->name_,
                                                         .version_               = manifest->version_,
                                                         .input_contract_json_   = manifest->input_contract_json_,
                                                         .input_contract_sha256_ = manifest->input_contract_sha256_,
                                                         .authorized_principals_ = manifest->authorized_principals_,
                                                         .grants_                = manifest->grants_,
                                                         .pools_                 = manifest->pools_},
        .definition_   = store::workflow_definition{.id_                    = identifiers(),
                                                    .name_                  = manifest->name_,
                                                    .version_               = manifest->version_,
                                                    .source_                = manifest->source_,
                                                    .source_sha256_         = manifest->source_sha256_,
                                                    .lua_version_           = manifest->lua_version_,
                                                    .engine_version_        = manifest->engine_version_,
                                                    .capabilities_json_     = "{}",
                                                    .default_policy_json_   = "{}",
                                                    .origin_                = store::workflow_origin::file,
                                                    .created_by_session_id_ = std::nullopt,
                                                    .created_at_            = installed_at,
                                                    .modules_               = manifest->modules_},
        .installed_at_ = installed_at,
    });
    if (!installed) {
      // A changed bundle under an installed name@version lands here as a redefinition refusal:
      // the "edited the Lua, forgot to bump the version" mistake.
      return named(from_store(installed.error()));
    }
    if (auto published = bundles.publish(manifest->name_, manifest->version_, installed_at); !published) {
      return named(from_store(published.error()));
    }
    reports.push_back(installed_bundle_report{.qualified_name_ = installed->bundle_.qualified_name_,
                                              .source_sha256_  = manifest->source_sha256_,
                                              .reinstalled_    = installed->reinstalled_});
  }
  return reports;
}

// ---------------------------------------------------------------------------
// starting runs

auto make_child_resolver(store::bundle_repository& bundles, store::workflow_repository& workflows) -> workflow::child_resolver {
  return [&bundles, &workflows](store::workflow_run const& parent, std::string_view reference,
                                std::string_view input_json) -> workflow::child_resolution {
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
    auto missing = bundles.missing_pools((**resolved).id_);
    if (!missing)
      return refuse("internal_error", "the bundle's pools cannot be read");
    if (!missing->empty())
      return refuse("pool_unavailable",
                    std::format("the bundle names pool {}, which this host does not have", missing->front()));
    auto contract = json::document::parse((**resolved).identity_.input_contract_json_);
    if (!contract || validate_contract(*contract))
      return refuse("internal_error", "the bundle's input contract is unusable");
    auto canonical_input = canonical(input_json);
    if (!canonical_input)
      return refuse("invalid_argument", canonical_input.error());
    auto input = json::document::parse(*canonical_input);
    if (!input)
      return refuse("invalid_argument", "input is not JSON");
    if (auto rejected = check_input(*contract, input->root()))
      return refuse("invalid_argument", *rejected);
    return workflow::child_resolution{.definition_id_ = (**resolved).definition_id_, .refusal_json_ = std::nullopt};
  };
}

auto start_bundle_run(runtime& host, bundle_start const& request) -> std::expected<store::workflow_run, error> {
  if (request.principal_.empty() || request.request_key_.empty() || request.name_.empty()) {
    return invalid("a bundle start needs a bundle name, a principal and a request key");
  }
  auto const canonical_input = canonical(request.input_json_);
  auto const effects = resolve_effects(request.effects_, request.budget_.effect_log_bytes_ ? request.budget_ : host.budget());
  if (!effects) {
    return std::unexpected(effects.error());
  }
  // The digest covers the whole request, so reusing the key for a different start conflicts.
  auto const digest = crypto::sha256_hex(std::format(
      "bundle.start\n{}\n{}\n{}\n{}{}", request.name_, request.version_ ? std::to_string(*request.version_) : "published",
      canonical_input.value_or(request.input_json_), request.auto_resume_, effects_digest_line(*effects)));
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
  auto contract = json::document::parse(bundle.identity_.input_contract_json_);
  if (!contract) {
    return std::unexpected(error(error_code::invalid, "the bundle's input contract is not JSON"));
  }
  if (auto unusable = validate_contract(*contract)) {
    return std::unexpected(error(error_code::invalid, std::format("the bundle's input contract is unusable: {}", *unusable)));
  }
  if (!canonical_input) {
    return refuse("invalid_argument", canonical_input.error());
  }
  auto input = json::document::parse(*canonical_input);
  if (auto rejected = check_input(*contract, input->root())) {
    return refuse("invalid_argument", std::move(*rejected));
  }
  auto admitted = resolve_budget(host.budget(), request.budget_);
  if (!admitted) {
    return std::unexpected(std::move(admitted.error()));
  }
  auto const [policy, budget] = store::admission_snapshots(*admitted);
  if (auto const ceiling = input_byte_ceiling(budget); ceiling && canonical_input->size() > *ceiling) {
    return refuse("resource_exhausted", "input exceeds the admitted input byte ceiling");
  }

  // A pool the host doesn't have refuses the start. Not recorded under the request, as it is the host's to set right.
  auto missing = host.bundles().missing_pools(bundle.id_);
  if (!missing) {
    return std::unexpected(from_store(missing.error()));
  }
  if (!missing->empty()) {
    return std::unexpected(error(
        error_code::refused,
        std::format("pool_unavailable\nthe bundle names pool {}, which this host does not have", missing->front())));
  }

  // A start through the bundle requests exactly the bundle's grants, subject to the host's policy.
  if (auto admitted_grants = host.admit_grants(request.principal_, bundle.identity_.grants_); !admitted_grants) {
    return std::unexpected(std::move(admitted_grants.error()));
  }

  auto const run_id  = host.new_identifier();
  auto       created = host.workflows().create_run(
      store::new_workflow_run{.id_                    = run_id,
                              .definition_id_         = bundle.definition_id_,
                              .parent_run_id_         = std::nullopt,
                              .root_run_id_           = std::nullopt,
                              .continued_from_run_id_ = std::nullopt,
                              .history_generation_    = 0,
                              .parent_command_key_    = std::nullopt,
                              .input_json_            = *canonical_input,
                              .policy_snapshot_json_  = std::string{policy},
                              .budget_snapshot_json_  = std::string{budget},
                              .auto_resume_           = request.auto_resume_,
                              .event_id_              = host.new_identifier(),
                              .correlation_id_        = run_id,
                              .started_payload_json_  = {},
                              .created_at_            = utc_now(),
                              .grants_                = bundle.identity_.grants_,
                              .effects_               = *effects},
      identity,
      [&canonical_input](store::workflow_definition const& definition) -> std::expected<std::string, store::error> {
        return started_payload(definition, *canonical_input);
      },
      std::nullopt, store::new_bundle_admission{.bundle_id_ = bundle.id_, .principal_ = request.principal_});
  if (!created) {
    return std::unexpected(from_store(created.error()));
  }
  return std::move(*created);
}

auto start_script_run(runtime& host, script_start const& request) -> std::expected<store::workflow_run, error> {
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

} // namespace centurion::engine::runtime
