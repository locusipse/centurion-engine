/**
 * @file
 * @brief Checks the declared contracts of a bundle's input and result.
 */
module centurion.engine.workflow;

import centurion.engine.json;
import std;

namespace centurion::engine::workflow {
namespace {

// What a message calls the value and its contract.
struct wording {
  std::string_view value_;
  std::string_view contract_;
  std::string_view root_;
};

auto wording_of(contract_subject subject) noexcept -> wording {
  if (subject != contract_subject::output) {
    return {.value_ = "input", .contract_ = "input contract", .root_ = "input"};
  }
  return {.value_ = "result", .contract_ = "output contract", .root_ = "the result"};
}

auto type_name(json::value const& element) -> std::string_view {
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

// A name that someone else chose, bounded before it is echoed.
auto shown(std::string_view name) -> std::string {
  return name.size() > 64 ? std::format("{}...", name.substr(0, 64)) : std::string{name};
}

auto validate(json::value const& contract, contract_subject subject, std::string const& path) -> std::optional<std::string> {
  auto const words = wording_of(subject);
  auto const where = path.empty() ? std::string{words.contract_} : std::format("{} field {}", words.contract_, path);
  auto const keys  = contract.get_object();
  if (!keys) {
    return std::format("{} must be a JSON object", where);
  }
  for (auto const [key, element] : *keys) {
    if (key != "schema_version" && key != "additional_properties" && key != "required" &&
        !(key == "states" && subject == contract_subject::output)) {
      return std::format("{} has an unknown key '{}'", where, shown(key));
    }
  }
  // Only the outermost input contract has to say its version and whether it admits other fields.
  auto const strict  = path.empty() && subject == contract_subject::input;
  auto const version = contract.at_key("schema_version");
  if ((strict || version) && (!version || version->get<std::int64_t>().value_or(0) != 1)) {
    return std::format("{} requires schema_version 1", where);
  }
  auto const additional = contract.at_key("additional_properties");
  if ((strict || additional) && (!additional || !additional->get<bool>())) {
    return std::format("{} requires a boolean additional_properties", where);
  }
  auto const required = contract.at_key("required").and_then([](json::value v) { return v.get_object(); });
  if (!required) {
    return std::format("{} requires a required object", where);
  }
  for (auto const [name, declared] : *required) {
    auto const at = path.empty() ? shown(name) : std::format("{}.{}", path, shown(name));
    if (auto const type = declared.get<std::string_view>()) {
      if (!is_declarable_type(*type)) {
        return std::format("{} declares an unknown type for field {}", words.contract_, at);
      }
      continue;
    }
    auto const type   = declared.at_key("type").and_then([](json::value v) { return v.get<std::string_view>(); });
    auto const fields = declared.at_key("fields");
    auto const nested = declared.get_object();
    auto       others = false;
    if (nested) {
      for (auto const [key, element] : *nested) {
        others = others || (key != "type" && key != "fields");
      }
    }
    if (!type || *type != "object" || !fields || others) {
      return std::format("{} declares an unknown type for field {}", words.contract_, at);
    }
    if (auto broken = validate(*fields, subject, at)) {
      return broken;
    }
  }
  if (auto const states = contract.at_key("states")) {
    auto const list  = states->get_array();
    auto       named = std::set<std::string_view>{};
    auto       good  = list.has_value();
    if (list) {
      for (auto const state : *list) {
        auto const text = state.get<std::string_view>();
        good            = good && text && !text->empty() && named.insert(*text).second;
      }
    }
    if (!good || named.empty()) {
      return std::format("{}: states must be a non-empty array of different non-empty strings", where);
    }
    auto const member = contract.at_key("required").and_then([](json::value v) { return v.at_key("state"); });
    if (!member || member->get<std::string_view>().value_or("") != "string") {
      return std::format("{}: states needs the required field state, a string", where);
    }
  }
  return std::nullopt;
}

auto check(json::value const& contract, json::value const& value, contract_subject subject, std::string const& path,
           std::span<const std::string_view> exempt) -> std::optional<std::string> {
  auto const words  = wording_of(subject);
  auto const fields = value.get_object();
  if (!fields) {
    return std::format("{} must be a JSON object", words.root_);
  }
  auto const required = contract.at_key("required").and_then([](json::value v) { return v.get_object(); });
  if (!required) {
    return std::format("the bundle's {} is unusable", words.contract_);
  }
  for (auto const [name, declared] : *required) {
    auto const at       = path.empty() ? std::string{name} : std::format("{}.{}", path, name);
    auto const supplied = value.at_key(name);
    if (!supplied) {
      return std::format("{} is missing required field {}", words.value_, at);
    }
    auto const inner    = declared.at_key("fields");
    auto const expected = inner ? std::string_view{"object"} : declared.get<std::string_view>().value_or("unknown");
    if (!is_declarable_type(expected)) {
      return std::format("the bundle's {} is unusable", words.contract_);
    }
    if (expected != "any" && type_name(*supplied) != expected) {
      auto const article = expected == "object" || expected == "array" ? "an" : "a";
      return std::format("{} field {} must be {} {}", words.value_, at, article, expected);
    }
    if (inner) {
      if (auto broken = check(*inner, *supplied, subject, at, {})) {
        return broken;
      }
    }
  }
  if (auto const states = contract.at_key("states").and_then([](json::value v) { return v.get_array(); })) {
    auto const state   = value.at_key("state").and_then([](json::value v) { return v.get<std::string_view>(); });
    auto       allowed = std::string{};
    auto       found   = false;
    for (auto const element : *states) {
      auto const text = element.get<std::string_view>().value_or("");
      found           = found || (state && *state == text);
      allowed += std::format("{}{}", allowed.empty() ? "" : ", ", text);
    }
    if (!found) {
      return std::format("{} field {} must be one of the states {}", words.value_,
                         path.empty() ? std::string{"state"} : std::format("{}.state", path), allowed);
    }
  }
  auto const additional = contract.at_key("additional_properties").and_then([](json::value v) { return v.get<bool>(); });
  if (additional && !*additional) {
    auto const declared = contract.at_key("required");
    for (auto const [name, ignored] : *fields) {
      static_cast<void>(ignored);
      if (!declared->at_key(name) && !std::ranges::contains(exempt, name)) {
        return std::format("{} field {} is not declared by the bundle", words.value_,
                           path.empty() ? shown(name) : std::format("{}.{}", path, shown(name)));
      }
    }
  }
  return std::nullopt;
}

} // namespace

auto validate_contract(std::string_view contract_json, contract_subject subject) -> std::optional<std::string> {
  auto const contract = json::document::parse(contract_json);
  if (!contract) {
    return std::format("{} is not JSON", wording_of(subject).contract_);
  }
  return validate(contract->root(), subject, {});
}

auto check_contract(std::string_view contract_json, std::string_view value_json, contract_subject subject,
                    std::span<const std::string_view> exempt) -> std::optional<std::string> {
  auto const contract = json::document::parse(contract_json);
  if (!contract) {
    return std::format("the bundle's {} is unusable", wording_of(subject).contract_);
  }
  auto const value = json::document::parse(value_json);
  if (!value) {
    return std::format("{} is not JSON", wording_of(subject).root_);
  }
  return check(contract->root(), value->root(), subject, {}, exempt);
}

auto check_result(std::string_view manifest_json, std::string_view result_json) -> std::optional<std::string> {
  auto const manifest = json::document::parse(manifest_json);
  if (!manifest) {
    return "the bundle's manifest is unusable";
  }
  auto const contract = manifest->at_key("output_contract");
  auto const result   = json::document::parse(result_json);
  if (!contract) {
    return "the bundle's manifest is unusable";
  }
  if (!result) {
    return "the result is not JSON";
  }
  return check(*contract, result->root(), contract_subject::output, {}, {});
}

} // namespace centurion::engine::workflow
