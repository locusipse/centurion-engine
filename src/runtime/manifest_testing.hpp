/// @file
/// @brief Writes bundle manifests for tests.
#pragma once

namespace centurion::engine::testing {

/// What a test says about a bundle's manifest; the rest is filled in and empty. The fields that are JSON are spliced
/// into the text as written.
struct manifest_spec {
  std::string_view name_{};                        ///< Bundle name.
  std::string_view engine_version_{"lua-5.5-v12"}; ///< Host surface.
  std::string_view version_{"1"};                  ///< Version.
  std::string_view required_{"{}"};                ///< The input contract's required fields.
  bool             additional_{true};              ///< Whether other input fields are admitted.
  std::string_view output_{R"({"required":{}})"};  ///< The output contract.
  std::string_view needs_{"[]"};                   ///< Grants.
  std::string_view pools_{"{}"};                   ///< Pools.
  std::string_view options_{"{}"};                 ///< Settings.
  std::string_view children_{"[]"};                ///< Children, as `name@version`.
  std::string_view principals_{R"(["local"])"};    ///< Who may start it.
  std::string_view slots_{"[]"};                   ///< Slots for a project's own code.
  std::string_view activities_{};                  ///< The bundle's own Lua activities; left out when empty.
};

/// The manifest's text.
inline auto manifest_text(manifest_spec const& spec) -> std::string {
  return std::format(R"({{"schema_version":2,"name":"{}","version":{},"entry":"main.lua","lua_version":"5.5",)"
                     R"("engine_version":"{}","input_contract":{{"schema_version":1,"additional_properties":{},"required":{}}},)"
                     R"("authorized_principals":{},"purpose":"A test workflow.","requires":[],"output_contract":{},)"
                     R"("needs":{},"pools":{},"options":{},"steps":[],"gates":[],"children":{},)"
                     R"("effects":{{"writes":[],"never":[]}},"slots":{}{}{}}})",
                     spec.name_, spec.version_, spec.engine_version_, spec.additional_, spec.required_, spec.principals_,
                     spec.output_, spec.needs_, spec.pools_, spec.options_, spec.children_, spec.slots_,
                     spec.activities_.empty() ? "" : R"(,"activities":)", spec.activities_);
}

} // namespace centurion::engine::testing
