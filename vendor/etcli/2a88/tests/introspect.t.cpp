// @file introspect.t.cpp
// @brief Unit tests for `etcli:introspect` — the one seam through which all spec introspection goes.
//
// Everything here is a `static_assert`. That is not stylistic: the seam is
// `consteval`, so a test that compiles at all has already proven the property
// it asserts, and a REQUIRE at runtime would be testing a weaker claim than
// the one the library makes. The Catch2 TEST_CASEs exist to give the
// assertions a name in the ctest output and a place to hang, which is the
// same arrangement argpcli uses for its 449 static_asserts.
//
// Include-before-import is deliberate: the supported direction for mixing
// textual headers with module imports is include-then-import, not the
// reverse.
#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

namespace {

// A stand-in for a caller's command struct. Under reflection, etcli derives
// its description from the type itself and the specialization below is
// deleted; today the specialization IS the description, which is exactly why
// description_is_well_formed() exists to catch it drifting from the struct.
struct sample_spec {
  bool             verbose_{};
  std::string_view output_{};
  int              retries_{};
};

// A spec with no description at all — the negative case for the concept.
struct undescribed_spec {
  int value_{};
};

} // namespace

namespace etcli {

/// @brief Hand-written description of the test's sample spec.
template <>
struct describe<sample_spec> {
  /// @brief Field descriptions, in declaration order.
  static constexpr std::array<field_info, 3> fields{{
      {.name_ = "verbose_", .index_ = 0, .value_ = value_kind_of<bool>()},
      {.name_ = "output_", .index_ = 1, .value_ = value_kind_of<std::string_view>()},
      {.name_ = "retries_", .index_ = 2, .value_ = value_kind_of<int>()},
  }};
};

} // namespace etcli

TEST_CASE("described concept distinguishes described from undescribed specs", "[introspect]") {
  static_assert(etcli::described<sample_spec>);
  static_assert(!etcli::described<undescribed_spec>);
  // The concept, not the specialization, is the contract every other
  // partition constrains on — see the partition's file comment.
  SUCCEED("compile-time only");
}

TEST_CASE("fields_of yields the declared descriptions in order", "[introspect]") {
  static_assert(etcli::field_count<sample_spec>() == 3);
  static_assert(etcli::fields_of<sample_spec>()[0] ==
                etcli::field_info{.name_ = "verbose_", .index_ = 0, .value_ = etcli::value_kind::boolean});
  static_assert(etcli::fields_of<sample_spec>()[2].name_ == "retries_");
  SUCCEED("compile-time only");
}

TEST_CASE("index_of resolves names and rejects unknown ones", "[introspect]") {
  static_assert(etcli::index_of<sample_spec>("output_") == 1);
  static_assert(etcli::index_of<sample_spec>("verbose_") == 0);
  static_assert(!etcli::index_of<sample_spec>("nonexistent").has_value());
  static_assert(etcli::has_field<sample_spec>("retries_"));
  static_assert(!etcli::has_field<sample_spec>(""));
  SUCCEED("compile-time only");
}

TEST_CASE("well-formedness catches the mistakes hand-written descriptions make", "[introspect]") {
  static_assert(etcli::description_is_well_formed<sample_spec>());
  SUCCEED("compile-time only");
}

namespace {

// Three ways a hand-written description can lie about its struct. Each must
// be caught, because each binds a parsed token to the wrong destination
// without any other symptom.
struct misindexed_spec {
  int a_{};
  int b_{};
};
struct duplicated_spec {
  int a_{};
  int b_{};
};
struct unnamed_spec {
  int a_{};
};

} // namespace

namespace etcli {

/// @brief A description whose indices do not match declaration order.
template <>
struct describe<misindexed_spec> {
  /// @brief Deliberately mis-ordered field descriptions.
  static constexpr std::array<field_info, 2> fields{{
      {.name_ = "a", .index_ = 1},
      {.name_ = "b", .index_ = 0},
  }};
};

/// @brief A description that names the same field twice.
template <>
struct describe<duplicated_spec> {
  /// @brief Deliberately duplicated field names.
  static constexpr std::array<field_info, 2> fields{{
      {.name_ = "a", .index_ = 0},
      {.name_ = "a", .index_ = 1},
  }};
};

/// @brief A description with an empty field name.
template <>
struct describe<unnamed_spec> {
  /// @brief Deliberately empty field name.
  static constexpr std::array<field_info, 1> fields{{
      {.name_ = "", .index_ = 0},
  }};
};

} // namespace etcli

TEST_CASE("well-formedness rejects misindexed, duplicated, and unnamed fields", "[introspect]") {
  static_assert(!etcli::description_is_well_formed<misindexed_spec>());
  static_assert(!etcli::description_is_well_formed<duplicated_spec>());
  static_assert(!etcli::description_is_well_formed<unnamed_spec>());
  SUCCEED("compile-time only");
}
