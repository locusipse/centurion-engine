/// @file
/// @brief Implements the bundle manifest: its one form, and what a start takes from it.
module centurion.engine.runtime;

import std;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.lua;

namespace centurion::engine::runtime {

namespace {

constexpr std::int64_t supported_schema_version = 2;
constexpr std::int64_t earlier_schema_version   = 1;
constexpr std::size_t  max_purpose_characters   = 500;

// The fields the earlier form did not have. Each is required, and may be empty.
constexpr auto added_fields = std::array<std::string_view, 11>{
    "purpose", "requires", "output_contract", "needs", "pools", "options", "steps", "gates", "children", "effects", "slots"};

using refusal = std::optional<std::string>;

auto invalid(std::string message) -> std::unexpected<error> {
  return std::unexpected(error(error_code::invalid, std::move(message)));
}

auto is_number(json::value const& element) -> bool {
  return element.type() == json::value_type::signed_integer || element.type() == json::value_type::unsigned_integer ||
         element.type() == json::value_type::floating;
}

auto non_empty_string(json::value const& element) -> bool {
  auto const text = element.get<std::string_view>();
  return text && !text->empty();
}

auto parse_grants_value(json::value const& element, std::string_view field)
    -> std::expected<std::vector<store::capability_grant>, error> {
  auto list = element.get_array();
  if (!list) {
    return invalid(std::format("{} must be an array of {{\"capability\": name, \"limits\": {{…}}}}", field));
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

auto parse_pools(json::value const& element) -> std::expected<std::vector<store::pool_use>, error> {
  auto members = element.get_object();
  if (!members) {
    return invalid("pools must be an object of pool names to slots");
  }
  auto pools = std::vector<store::pool_use>{};
  for (auto const [pool, slots] : *members) {
    auto const most = slots.get<std::int64_t>();
    if (!store::valid_pool_name(pool)) {
      return invalid("a pool's name is 1 to 64 characters of a-z, 0-9, '_', '.' and '-'");
    }
    if (!most || *most < 1 || *most > std::int64_t{store::max_pool_slots}) {
      return invalid(std::format("pools.{} must be an integer from 1 to {}", pool, store::max_pool_slots));
    }
    if (std::ranges::contains(pools, std::string{pool}, &store::pool_use::pool_)) {
      return invalid(std::format("pool {} is named twice", pool));
    }
    pools.push_back({.pool_ = std::string{pool}, .slots_ = static_cast<std::uint32_t>(*most)});
  }
  std::ranges::sort(pools, {}, &store::pool_use::pool_);
  return pools;
}

// An object with exactly the keys `required` and any of `optional`, or what is wrong with it.
auto check_keys(json::value const& element, std::string_view what, std::span<const std::string_view> required,
                std::span<const std::string_view> optional = {}) -> refusal {
  auto const members = element.get_object();
  if (!members) {
    return std::format("{} must be an object", what);
  }
  for (auto const [key, value] : *members) {
    if (!std::ranges::contains(required, key) && !std::ranges::contains(optional, key)) {
      return std::format("{} has an unknown key '{}'", what, key);
    }
  }
  for (auto const key : required) {
    if (!element.at_key(key)) {
      return std::format("{} is missing {}", what, key);
    }
  }
  return std::nullopt;
}

// An array of non-empty strings.
auto check_texts(json::value const& element, std::string_view what) -> refusal {
  auto const list = element.get_array();
  auto       good = list.has_value();
  if (list) {
    for (auto const item : *list) {
      good = good && non_empty_string(item);
    }
  }
  return good ? refusal{} : std::format("{} must be an array of non-empty strings", what);
}

auto check_purpose(json::value const& element) -> refusal {
  auto const text = element.get<std::string_view>();
  // Characters, not bytes: every byte that doesn't continue a UTF-8 sequence begins one.
  auto const characters = text ? std::ranges::count_if(*text, [](char byte) { return (byte & 0xC0) != 0x80; }) : 0;
  if (characters < 1 || std::cmp_greater(characters, max_purpose_characters)) {
    return std::format("purpose must be a string of 1 to {} characters", max_purpose_characters);
  }
  return std::nullopt;
}

auto check_effects(json::value const& element) -> refusal {
  constexpr auto keys = std::array<std::string_view, 2>{"writes", "never"};
  if (auto broken = check_keys(element, "effects", keys)) {
    return broken;
  }
  for (auto const key : keys) {
    if (auto broken = check_texts(*element.at_key(key), std::format("effects.{}", key))) {
      return broken;
    }
  }
  return std::nullopt;
}

auto check_option(std::string_view name, json::value const& option) -> refusal {
  auto const what     = std::format("options.{}", name);
  auto const fallback = option.at_key("default");
  if (!fallback) {
    return std::format("{} must be an object with a default", what);
  }
  if (is_number(*fallback)) {
    constexpr auto keys = std::array<std::string_view, 3>{"default", "min", "max"};
    if (auto broken = check_keys(option, what, keys)) {
      return broken;
    }
    auto const least = *option.at_key("min");
    auto const most  = *option.at_key("max");
    if (!is_number(least) || !is_number(most)) {
      return std::format("{}: min and max must be numbers", what);
    }
    auto const value = fallback->get<double>().value_or(0);
    if (value < least.get<double>().value_or(0) || value > most.get<double>().value_or(0)) {
      return std::format("{}: the default must be from min to max", what);
    }
    return std::nullopt;
  }
  if (fallback->type() == json::value_type::string) {
    constexpr auto keys = std::array<std::string_view, 2>{"default", "values"};
    if (auto broken = check_keys(option, what, keys)) {
      return broken;
    }
    auto const list  = option.at_key("values")->get_array();
    auto       named = std::set<std::string_view>{};
    auto       good  = list.has_value();
    if (list) {
      for (auto const item : *list) {
        auto const text = item.get<std::string_view>();
        good            = good && text && named.insert(*text).second;
      }
    }
    if (!good) {
      return std::format("{}: values must be an array of different strings", what);
    }
    if (!named.contains(*fallback->get<std::string_view>())) {
      return std::format("{}: the default must be one of the values", what);
    }
    return std::nullopt;
  }
  if (fallback->type() == json::value_type::boolean) {
    constexpr auto keys = std::array<std::string_view, 1>{"default"};
    return check_keys(option, what, keys);
  }
  return std::format("{}: the default must be a number, a string or a boolean", what);
}

auto check_options(json::value const& element) -> refusal {
  auto const members = element.get_object();
  if (!members) {
    return "options must be an object of names to their default and bounds";
  }
  auto named = std::set<std::string_view>{};
  for (auto const [name, option] : *members) {
    if (name.empty() || !named.insert(name).second) {
      return "each option needs a name of its own";
    }
    if (auto broken = check_option(name, option)) {
      return broken;
    }
  }
  return std::nullopt;
}

// A child is `name@version`: the version has to be said.
auto check_children(json::value const& element) -> refusal {
  auto const list  = element.get_array();
  auto       named = std::set<std::string_view>{};
  auto       good  = list.has_value();
  if (list) {
    for (auto const item : *list) {
      auto const text = item.get<std::string_view>().value_or("");
      auto const at   = text.rfind('@');
      good            = good && at != std::string_view::npos && at > 0 && named.insert(text).second;
      if (good) {
        auto const    digits      = text.substr(at + 1);
        std::uint64_t version     = 0;
        auto const [end, failure] = std::from_chars(digits.data(), digits.data() + digits.size(), version);
        // A leading zero would name a version that no reference matches.
        good = failure == std::errc{} && end == digits.data() + digits.size() && version > 0 && digits.front() != '0';
      }
    }
  }
  return good ? refusal{} : refusal{"children must be an array of different name@version references"};
}

// The entries of `steps`, `gates` and `slots`: objects with a name of their own.
auto check_entries(json::value const& element, std::string_view field, std::string_view name_key,
                   std::span<const std::string_view> required, std::span<const std::string_view> optional,
                   std::function<refusal(json::value const&, std::string const&)> const& check_entry) -> refusal {
  auto const list = element.get_array();
  if (!list) {
    return std::format("{} must be an array of objects", field);
  }
  auto        named = std::set<std::string_view>{};
  std::size_t index = 0;
  for (auto const entry : *list) {
    auto const what = std::format("{}[{}]", field, index++);
    if (auto broken = check_keys(entry, what, required, optional)) {
      return broken;
    }
    auto const name = entry.at_key(name_key)->get<std::string_view>();
    if (!name || name->empty()) {
      return std::format("{}.{} must be a non-empty string", what, name_key);
    }
    if (!named.insert(*name).second) {
      return std::format("{} names {} twice", field, *name);
    }
    if (auto broken = check_entry(entry, what)) {
      return broken;
    }
  }
  return std::nullopt;
}

// The named members, where present, are non-empty strings.
auto check_strings(json::value const& entry, std::string const& what, std::span<const std::string_view> keys) -> refusal {
  for (auto const key : keys) {
    if (auto const member = entry.at_key(key); member && !non_empty_string(*member)) {
      return std::format("{}.{} must be a non-empty string", what, key);
    }
  }
  return std::nullopt;
}

// What a kind of step or gate means is the author's and the host's: it is only required to be said.
auto check_steps(json::value const& element) -> refusal {
  constexpr auto required = std::array<std::string_view, 2>{"id", "kind"};
  constexpr auto optional = std::array<std::string_view, 3>{"repeats", "gate", "bundle"};
  constexpr auto texts    = std::array<std::string_view, 4>{"kind", "repeats", "gate", "bundle"};
  return check_entries(element, "steps", "id", required, optional,
                       [&](json::value const& entry, std::string const& what) { return check_strings(entry, what, texts); });
}

auto check_gates(json::value const& element) -> refusal {
  constexpr auto required = std::array<std::string_view, 3>{"name", "kind", "shows"};
  constexpr auto optional = std::array<std::string_view, 1>{"repeats"};
  constexpr auto texts    = std::array<std::string_view, 2>{"kind", "repeats"};
  return check_entries(element, "gates", "name", required, optional,
                       [&](json::value const& entry, std::string const& what) -> refusal {
                         if (auto broken = check_strings(entry, what, texts)) {
                           return broken;
                         }
                         return check_texts(*entry.at_key("shows"), std::format("{}.shows", what));
                       });
}

auto check_slots(json::value const& element) -> refusal {
  constexpr auto required = std::array<std::string_view, 3>{"name", "input", "output"};
  return check_entries(element, "slots", "name", required, {}, [](json::value const& entry, std::string const& what) -> refusal {
    for (auto const key : {"input", "output"}) {
      if (entry.at_key(key)->type() != json::value_type::object) {
        return std::format("{}.{} must be an object", what, key);
      }
    }
    return std::nullopt;
  });
}

// The most Lua activities one bundle has of its own.
constexpr auto max_bundle_activities = std::size_t{16};

// Whether a workflow may call an activity of the bundle's own by @p name: nothing with a namespace or a version, so no
// contract of a host's is called so.
auto activity_name(std::string_view name) -> bool {
  return !name.empty() && name.size() <= 64 &&
         std::ranges::all_of(name, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; });
}

auto check_activities(json::value const& element) -> refusal {
  constexpr auto required = std::array<std::string_view, 3>{"name", "module", "surface"};
  if (auto const list = element.get_array()) {
    auto count = std::size_t{0};
    for (auto const entry : *list) {
      static_cast<void>(entry);
      ++count;
    }
    if (count > max_bundle_activities) {
      return std::format("activities holds at most {} entries", max_bundle_activities);
    }
  }
  return check_entries(element, "activities", "name", required, {},
                       [](json::value const& entry, std::string const& what) -> refusal {
                         if (!activity_name(entry.at_key("name")->get<std::string_view>().value_or(""))) {
                           return std::format("{}.name must be 1 to 64 characters of a-z, 0-9 and '_'", what);
                         }
                         auto const module = entry.at_key("module")->get<std::string_view>();
                         if (!module || !valid_module_name(*module)) {
                           return std::format("{}.module must name one of the bundle's files as a module", what);
                         }
                         auto const surface = entry.at_key("surface")->get<std::string_view>();
                         if (!surface || !lua::serves_activity_surface(*surface)) {
                           return std::format("{}.surface {} is not a version of the Lua activity functions this engine serves",
                                              what, surface.value_or("(not a string)"));
                         }
                         return std::nullopt;
                       });
}

// What a call of each slot is given and returns, as contracts. Asked of a bundle that can call one: an earlier
// surface has no call of a slot, and its bundles install as before.
auto check_slot_contracts(json::value const& slots) -> refusal {
  auto const entries = slots.get_array();
  if (!entries) {
    return std::nullopt;
  }
  auto position = std::size_t{0};
  for (auto const entry : *entries) {
    for (auto const [key, subject] :
         {std::pair{"input", workflow::contract_subject::argument}, std::pair{"output", workflow::contract_subject::output}}) {
      auto const text = json::minify(*entry.at_key(key));
      if (!text) {
        return std::format("slots[{}].{} cannot be canonicalized", position, key);
      }
      if (auto broken = workflow::validate_contract(*text, subject)) {
        return std::format("slots[{}].{}: {}", position, key, *broken);
      }
    }
    ++position;
  }
  return std::nullopt;
}

// The member that makes an object in a grant's limits a blank: a value that a start takes from its input.
constexpr std::string_view blank_key = "from_input";

// What a field's declaration in a contract says it holds, with its article.
auto described(json::value const& declared) -> std::string {
  auto const type = declared.get<std::string_view>().value_or("object");
  if (type == "array" || type == "object") {
    return std::format("an {}", type);
  }
  if (type == "any" || type == "null") {
    return std::format("of type {}", type);
  }
  return std::format("a {}", type);
}

// The most strings a blank's list holds, and the most bytes of each.
constexpr auto blank_list_size    = std::size_t{64};
constexpr auto blank_string_bytes = std::size_t{4096};

// Where a value of a grant's limits stands: it is the limits, an item of an array, or a member of an object.
enum class place : std::uint8_t { limits, item, member };

// The refusal of a blank at or below @p element of a grant's limits. A blank names a field that `required` declares
// as a string or an array, so every start that passes the input contract has a value for it. A list is put where the
// blank is, so as an item of an array it would be an array in an array.
auto check_blanks(json::value const& element, json::value const& required, std::string const& path, place where) -> refusal {
  if (auto const members = element.get_object()) {
    if (auto const named = element.at_key(blank_key)) {
      if (where == place::limits) {
        return std::format("{}: {} stands for a value in the limits, not for the limits", path, blank_key);
      }
      auto const field = named->get<std::string_view>();
      auto       only  = std::size_t{0};
      for (auto const [key, value] : *members) {
        static_cast<void>(value);
        only += key == blank_key ? 1 : 2;
      }
      if (only != 1 || !field) {
        return std::format("{}: {} takes one field name and no other member", path, blank_key);
      }
      auto const declared = required.at_key(*field);
      if (!declared) {
        return std::format("{}: {} names {}, which input_contract.required does not have", path, blank_key, *field);
      }
      auto const type = declared->get<std::string_view>();
      if (type == "array" && where == place::item) {
        return std::format("{}: {} names {}, a list, which can't be an item of an array", path, blank_key, *field);
      }
      if (type != "string" && type != "array") {
        return std::format("{}: {} names {}, {}; a blank takes a string or a list of strings", path, blank_key, *field,
                           described(*declared));
      }
      return std::nullopt;
    }
    for (auto const [key, value] : *members) {
      if (auto broken = check_blanks(value, required, std::format("{}.{}", path, key), place::member)) {
        return broken;
      }
    }
  } else if (auto const list = element.get_array()) {
    std::size_t index = 0;
    for (auto const item : *list) {
      if (auto broken = check_blanks(item, required, std::format("{}[{}]", path, index++), place::item)) {
        return broken;
      }
    }
  }
  return std::nullopt;
}

// The blanks of every entry of `needs`, each named by its place in the manifest.
auto check_needs_blanks(json::value const& root) -> refusal {
  auto const required = root.at_key("input_contract").and_then([](json::value v) { return v.at_key("required"); });
  auto const needs    = root.at_key("needs").and_then([](json::value v) { return v.get_array(); });
  if (!required || !needs) {
    return std::nullopt;
  }
  std::size_t index = 0;
  for (auto const entry : *needs) {
    auto const path = std::format("needs[{}].limits", index++);
    if (auto const limits = entry.at_key("limits")) {
      if (auto broken = check_blanks(*limits, *required, path, place::limits)) {
        return broken;
      }
    }
  }
  return std::nullopt;
}

// Writes the list a blank takes, within its bounds.
auto write_list(json::writer& out, json::value const& given) -> bool {
  auto const list = given.get_array();
  if (!list) {
    return false;
  }
  std::size_t count = 0;
  out.begin_array();
  for (auto const item : *list) {
    auto const text = item.get<std::string_view>();
    if (++count > blank_list_size || !text || text->empty() || text->size() > blank_string_bytes) {
      return false;
    }
    out.value(*text);
  }
  out.end_array();
  return count != 0;
}

// Writes @p element with every blank replaced by the input's string or list. A false answer leaves the fault in
// @p fault.
auto write_filled(json::writer& out, json::value const& element, json::value const& input, std::string& fault) -> bool {
  if (auto const members = element.get_object()) {
    if (auto const named = element.at_key(blank_key)) {
      auto const field = named->get<std::string_view>().value_or("");
      auto const given = input.at_key(field);
      if (!given) {
        return false;
      }
      if (auto const text = given->get<std::string_view>()) {
        out.value(*text);
        return true;
      }
      if (write_list(out, *given)) {
        return true;
      }
      fault = std::format("{} has to hold 1 to {} strings, each of 1 to {} bytes", field, blank_list_size, blank_string_bytes);
      return false;
    }
    out.begin_object();
    for (auto const [key, value] : *members) {
      out.key(key);
      if (!write_filled(out, value, input, fault)) {
        return false;
      }
    }
    out.end_object();
    return true;
  }
  if (auto const list = element.get_array()) {
    out.begin_array();
    for (auto const item : *list) {
      if (!write_filled(out, item, input, fault)) {
        return false;
      }
    }
    out.end_array();
    return true;
  }
  out.value(element);
  return true;
}

// The refusal of one of the two contracts, or its canonical text.
auto parse_contract(json::value const& element, workflow::contract_subject subject, std::string_view field)
    -> std::expected<std::string, error> {
  if (element.type() != json::value_type::object) {
    return invalid(std::format("{} must be a JSON object", field));
  }
  // Minified so the frozen contract and its digest are the host's canonical rendering.
  auto contract = json::minify(element);
  if (!contract) {
    return invalid(std::format("{} cannot be canonicalized: {}", field, contract.error().message()));
  }
  if (auto broken = workflow::validate_contract(*contract, subject)) {
    return invalid(std::move(*broken));
  }
  return std::move(*contract);
}

// The refusal of a manifest in the earlier form, saying what it lacks.
auto refuse_earlier(json::value const& root, std::string_view convert_command, std::string_view folder)
    -> std::unexpected<error> {
  auto const name    = root.at_key("name").and_then([](json::value v) { return v.get<std::string_view>(); });
  auto const version = root.at_key("version").and_then([](json::value v) { return v.get<std::uint64_t>(); });
  auto       missing = std::vector<std::string_view>{};
  for (auto const field : added_fields) {
    if (!root.at_key(field)) {
      missing.push_back(field);
    }
  }
  return invalid(earlier_form_refusal(name && version ? std::format("bundle {}@{}", *name, *version) : "the bundle", missing,
                                      convert_command, folder));
}

// The folder as one word of a shell command. `<folder>` stands for a folder nobody has named yet, and stays as it is.
auto shell_word(std::string_view folder) -> std::string {
  if (folder == "<folder>" || folder.find_first_of(" \t\n'\"\\$`&|;<>()*?[]{}#~!") == std::string_view::npos) {
    return std::string{folder};
  }
  auto quoted = std::string{"'"};
  for (auto const character : folder) {
    if (character == '\'') {
      quoted += "'\\''";
    } else {
      quoted += character;
    }
  }
  return quoted + "'";
}

} // namespace

auto earlier_form_refusal(std::string_view bundle, std::span<const std::string_view> missing, std::string_view convert_command,
                          std::string_view folder) -> std::string {
  auto lacks = std::string{};
  for (auto const field : missing) {
    lacks += std::format("{}{}", lacks.empty() ? " Missing: " : ", ", field);
  }
  if (!lacks.empty()) {
    lacks += '.';
  }
  return std::format("manifest_form\n{} is in the earlier form.{}\n{}", bundle, lacks,
                     convert_command.empty() ? std::string{"Convert the bundle to schema_version 2, under a new version."}
                                             : std::format("Convert it with: {} {}", convert_command, shell_word(folder)));
}

auto earlier_form_fields(bool states_pools) -> std::vector<std::string_view> {
  auto missing = std::vector<std::string_view>{};
  for (auto const field : added_fields) {
    if (field != "pools" || !states_pools) {
      missing.push_back(field);
    }
  }
  return missing;
}

auto parse_grants_json(std::string_view text) -> std::expected<std::vector<store::capability_grant>, error> {
  auto document = json::document::parse(text);
  if (!document) {
    return invalid(std::format("grants are not JSON: {}", document.error().message()));
  }
  return parse_grants_value(document->root(), "grants");
}

auto parse_bundle_manifest(std::string_view text, std::string_view convert_command, std::string_view folder)
    -> std::expected<bundle_manifest, error> {
  auto document = json::document::parse(text);
  if (!document) {
    return invalid(std::format("manifest is not JSON: {}", document.error().message()));
  }
  auto const top  = document->root();
  auto       root = top.get_object();
  if (!root) {
    return invalid("manifest is not a JSON object");
  }
  // Said before anything else is judged: the other fields of an earlier manifest follow its rules.
  if (auto const version = top.at_key("schema_version"); version && version->get<std::int64_t>() == earlier_schema_version) {
    return refuse_earlier(top, convert_command, folder);
  }
  bundle_manifest            manifest;
  bool                       saw_schema_version = false;
  std::set<std::string_view> seen;
  // The manifest is closed: an unknown key is refused, never ignored, so a misspelled
  // `authorized_principals` is a spelling error rather than an inert bundle.
  for (auto const [key, element] : *root) {
    seen.insert(key);
    auto const non_empty_text = [&](std::string_view field) -> std::expected<std::string, error> {
      auto text_value = element.get<std::string>();
      if (!text_value || text_value->empty()) {
        return invalid(std::format("{} must be a non-empty string", field));
      }
      return std::move(*text_value);
    };
    auto broken = refusal{};
    if (key == "schema_version") {
      auto const value = element.get<std::int64_t>();
      if (!value || *value != supported_schema_version) {
        return invalid(std::format("schema_version must be {}", supported_schema_version));
      }
      saw_schema_version = true;
    } else if (key == "name" || key == "entry" || key == "lua_version" || key == "engine_version") {
      auto value = non_empty_text(key);
      if (!value) {
        return std::unexpected(std::move(value.error()));
      }
      auto& field = key == "name"          ? manifest.name_
                    : key == "entry"       ? manifest.entry_
                    : key == "lua_version" ? manifest.lua_version_
                                           : manifest.engine_version_;
      field       = std::move(*value);
    } else if (key == "version") {
      auto const value = element.get<std::uint64_t>();
      if (!value || *value == 0) {
        return invalid("version must be an integer greater than zero");
      }
      manifest.version_ = *value;
    } else if (key == "input_contract") {
      auto contract = parse_contract(element, workflow::contract_subject::input, key);
      if (!contract) {
        return std::unexpected(std::move(contract.error()));
      }
      // `options` is where a start's settings are, so no contract may claim it.
      if (element.at_key("required").and_then([](json::value v) { return v.at_key("options"); })) {
        return invalid("input_contract can't declare a field called options: the start's options are there");
      }
      manifest.input_contract_json_ = std::move(*contract);
    } else if (key == "output_contract") {
      if (auto contract = parse_contract(element, workflow::contract_subject::output, key); !contract) {
        return std::unexpected(std::move(contract.error()));
      }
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
    } else if (key == "needs") {
      auto grants = parse_grants_value(element, "needs");
      if (!grants) {
        return std::unexpected(std::move(grants.error()));
      }
      manifest.grants_ = std::move(*grants);
    } else if (key == "pools") {
      auto pools = parse_pools(element);
      if (!pools) {
        return std::unexpected(std::move(pools.error()));
      }
      manifest.pools_ = std::move(*pools);
    } else if (key == "purpose") {
      broken = check_purpose(element);
    } else if (key == "requires") {
      broken = check_texts(element, "requires");
    } else if (key == "effects") {
      broken = check_effects(element);
    } else if (key == "options") {
      broken = check_options(element);
    } else if (key == "children") {
      broken = check_children(element);
    } else if (key == "steps") {
      broken = check_steps(element);
    } else if (key == "gates") {
      broken = check_gates(element);
    } else if (key == "slots") {
      broken = check_slots(element);
    } else if (key == "activities") {
      broken = check_activities(element);
    } else {
      return invalid(std::format("unknown manifest key '{}'", key));
    }
    if (broken) {
      return invalid(std::move(*broken));
    }
  }
  auto missing = std::string{};
  auto require = [&missing](bool present, std::string_view name) {
    if (!present) {
      missing += std::format("{}{}", missing.empty() ? "" : ", ", name);
    }
  };
  require(saw_schema_version, "schema_version");
  for (auto const name : {"name", "version", "entry", "lua_version", "engine_version", "input_contract"}) {
    require(seen.contains(name), name);
  }
  for (auto const name : added_fields) {
    require(seen.contains(name), name);
  }
  if (!missing.empty()) {
    return invalid(std::format("manifest is missing required key(s): {}", missing));
  }
  // Judged last: it needs both `needs` and the input contract, in whatever order the manifest wrote them.
  if (auto broken = check_needs_blanks(top)) {
    return invalid(std::move(*broken));
  }
  if (auto const slots = top.at_key("slots"); slots && calls_slots(manifest.engine_version_)) {
    if (auto broken = check_slot_contracts(*slots)) {
      return invalid(std::move(*broken));
    }
  }
  // Held to a surface that an engine without them does not serve: it leaves such a run waiting rather than ending it.
  if (auto const own = top.at_key("activities").and_then([](json::value v) { return v.get_array(); });
      own && own->begin() != own->end() && !takes_bundle_activities(manifest.engine_version_)) {
    return invalid("activities need engine_version lua-5.5-v15 or later");
  }
  auto compact = json::minify(top);
  if (!compact) {
    return invalid(std::format("manifest cannot be canonicalized: {}", compact.error().message()));
  }
  manifest.manifest_json_ = std::move(*compact);
  return manifest;
}

auto declared_activities(std::string_view manifest_json) -> std::vector<std::pair<std::string, std::string>> {
  auto       found    = std::vector<std::pair<std::string, std::string>>{};
  auto const manifest = json::document::parse(manifest_json);
  if (!manifest) {
    return found;
  }
  if (auto const list = manifest->at_key("activities").and_then([](json::value v) { return v.get_array(); })) {
    for (auto const entry : *list) {
      auto const text = [&entry](std::string_view key) {
        return std::string{entry.at_key(key).and_then([](json::value v) { return v.get<std::string_view>(); }).value_or("")};
      };
      found.emplace_back(text("name"), text("module"));
    }
  }
  return found;
}

auto fill_options(std::string_view manifest_json, std::string_view input_json) -> std::expected<std::string, std::string> {
  auto const manifest = json::document::parse(manifest_json);
  auto const input    = json::document::parse(input_json);
  if (!manifest || !input) {
    return std::unexpected("the bundle's manifest or the input is not JSON");
  }
  auto const declared = manifest->at_key("options").and_then([](json::value v) { return v.get_object(); });
  auto const members  = input->root().get_object();
  if (!declared || !members) {
    return std::unexpected("the bundle's manifest is unusable");
  }
  auto const given = input->at_key("options");
  if (given) {
    auto const chosen = given->get_object();
    if (!chosen) {
      return std::unexpected("input field options must be an object");
    }
    for (auto const [name, value] : *chosen) {
      auto const option = manifest->at_key("options").and_then([&](json::value v) { return v.at_key(name); });
      auto const shown  = name.size() > 64 ? std::format("{}...", name.substr(0, 64)) : std::string{name};
      if (!option) {
        return std::unexpected(std::format("option {} is not declared by the bundle", shown));
      }
      auto const fallback = *option->at_key("default");
      if (is_number(fallback)) {
        auto const least  = *option->at_key("min");
        auto const most   = *option->at_key("max");
        auto const number = is_number(value) ? value.get<double>().value_or(0) : 0.0;
        if (!is_number(value) || number < least.get<double>().value_or(0) || number > most.get<double>().value_or(0)) {
          return std::unexpected(std::format("option {} must be a number from {} to {}", shown, json::minify(least).value_or("?"),
                                             json::minify(most).value_or("?")));
        }
      } else if (fallback.type() == json::value_type::string) {
        auto const values  = *option->at_key("values")->get_array();
        auto const text    = value.get<std::string_view>();
        auto       found   = false;
        auto       allowed = std::string{};
        for (auto const item : values) {
          auto const one = item.get<std::string_view>().value_or("");
          found          = found || (text && *text == one);
          allowed += std::format("{}{}", allowed.empty() ? "" : ", ", one);
        }
        if (!found) {
          return std::unexpected(std::format("option {} must be one of {}", shown, allowed));
        }
      } else if (value.type() != json::value_type::boolean) {
        return std::unexpected(std::format("option {} must be a boolean", shown));
      }
    }
  }
  // A bundle without settings takes its input as it came.
  if (manifest->at_key("options")->get_object()->begin() == manifest->at_key("options")->get_object()->end()) {
    return std::string{input_json};
  }
  json::writer out;
  out.begin_object();
  for (auto const [name, value] : *members) {
    if (name != "options") {
      out.key(name).value(value);
    }
  }
  out.key("options").begin_object();
  for (auto const [name, option] : *declared) {
    auto const chosen = given ? given->at_key(name) : option.at_key("default");
    out.key(name).value(chosen ? *chosen : *option.at_key("default"));
  }
  out.end_object().end_object();
  auto filled = out.finish();
  if (!filled) {
    return std::unexpected("the input's options cannot be written");
  }
  return std::move(*filled);
}

auto fill_blanks(std::span<const store::capability_grant> needs, std::string_view input_json)
    -> std::expected<std::vector<store::capability_grant>, std::string> {
  auto const input  = json::document::parse(input_json);
  auto       filled = std::vector<store::capability_grant>{needs.begin(), needs.end()};
  for (auto& grant : filled) {
    // Limits without a blank stay the bytes they were installed as.
    if (!grant.limits_json_.contains(blank_key)) {
      continue;
    }
    auto const limits = json::document::parse(grant.limits_json_);
    if (!limits || !input) {
      return std::unexpected("the bundle's needs or the input is not JSON");
    }
    json::writer out;
    auto         fault   = std::string{};
    auto const   written = write_filled(out, limits->root(), input->root(), fault);
    auto         text    = written ? out.finish() : decltype(out.finish()){};
    if (!written || !text) {
      return std::unexpected(std::format("the input does not fill the blanks of the grant of {}{}{}", grant.capability_,
                                         fault.empty() ? "" : ": ", fault));
    }
    grant.limits_json_ = std::move(*text);
  }
  return filled;
}

auto bundle_content_sha256(std::string_view manifest_json, std::string_view source,
                           std::span<const store::definition_module> modules) -> std::string {
  auto sorted = std::vector<store::definition_module const*>{};
  for (auto const& module : modules) {
    sorted.push_back(&module);
  }
  std::ranges::sort(sorted, {}, [](auto const* module) -> std::string const& { return module->name_; });
  // Each part is preceded by its length, so no bytes can move from one part into another.
  auto       text = std::string{"centurion.bundle.content.v1\n"};
  auto const add  = [&text](std::string_view part) {
    text += std::format("{}:", part.size());
    text += part;
  };
  add(manifest_json);
  add(source);
  for (auto const* module : sorted) {
    add(module->name_);
    add(module->source_);
  }
  return crypto::sha256_hex(text);
}

auto installed_content_sha256(store::workflow_definition const& definition, std::string_view manifest_json) -> std::string {
  if (manifest_json.empty()) {
    return {};
  }
  if (auto const kept = json::document::parse(definition.capabilities_json_)) {
    if (auto const member = kept->at_key("content_sha256")) {
      // Anything that is not a digest is none, whoever wrote it.
      auto const digest = member->get<std::string_view>();
      auto const hex    = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); };
      return digest && digest->size() == 64U && std::ranges::all_of(*digest, hex) ? std::string{*digest} : std::string{};
    }
  }
  // Stored before digests were kept: nothing says which modules were the host's, unless there are none.
  if (!definition.modules_.empty()) {
    return {};
  }
  return bundle_content_sha256(manifest_json, definition.source_, {});
}

auto listed_children(std::string_view manifest_json) -> std::vector<std::pair<std::string, std::uint64_t>> {
  auto       children = std::vector<std::pair<std::string, std::uint64_t>>{};
  auto const manifest = json::document::parse(manifest_json);
  if (!manifest) {
    return children;
  }
  auto const list = manifest->at_key("children").and_then([](json::value v) { return v.get_array(); });
  if (!list) {
    return children;
  }
  for (auto const item : *list) {
    auto const text = item.get<std::string_view>().value_or("");
    auto const at   = text.rfind('@');
    if (at == std::string_view::npos) {
      continue;
    }
    auto const    digits      = text.substr(at + 1);
    std::uint64_t version     = 0;
    auto const [end, failure] = std::from_chars(digits.data(), digits.data() + digits.size(), version);
    if (failure == std::errc{} && end == digits.data() + digits.size()) {
      children.emplace_back(text.substr(0, at), version);
    }
  }
  return children;
}

auto listed_versions(std::string_view manifest_json, std::string_view name) -> std::vector<std::uint64_t> {
  auto       versions = std::vector<std::uint64_t>{};
  auto const manifest = json::document::parse(manifest_json);
  if (!manifest) {
    return versions;
  }
  auto const list = manifest->at_key("children").and_then([](json::value v) { return v.get_array(); });
  if (!list) {
    return versions;
  }
  for (auto const item : *list) {
    auto const text = item.get<std::string_view>().value_or("");
    auto const at   = text.rfind('@');
    if (at == std::string_view::npos || text.substr(0, at) != name) {
      continue;
    }
    std::uint64_t version = 0;
    std::from_chars(text.data() + at + 1, text.data() + text.size(), version);
    versions.push_back(version);
  }
  return versions;
}

auto lists_child(std::string_view manifest_json, std::string_view qualified_name) -> bool {
  auto const manifest = json::document::parse(manifest_json);
  if (!manifest) {
    return false;
  }
  auto const list = manifest->at_key("children").and_then([](json::value v) { return v.get_array(); });
  if (!list) {
    return false;
  }
  auto found = false;
  for (auto const item : *list) {
    found = found || item.get<std::string_view>() == qualified_name;
  }
  return found;
}

} // namespace centurion::engine::runtime
