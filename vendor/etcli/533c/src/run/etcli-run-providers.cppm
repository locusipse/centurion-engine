/// @file etcli-run-providers.cppm
/// @brief `etcli.run:providers` — dynamic completion: the providers table and
/// `complete`, which answers a generated script's `__complete` request.
///
/// The tree reserves a provider's name (`dynamic_completion("hosts")`) and
/// implements nothing; this is where a program gives the name a function
/// (SPEC-COMP-10). As with handlers, the table sits beside the tree and is
/// checked against it when declared, so a provider that no completion names, a
/// name given twice and a function of the wrong shape are compile errors with a
/// fixture each in `tests/compile_fail/`.
///
/// The generated scripts run `<program> __complete <--option> <prefix>` and read
/// one candidate per line from stdout. A candidate goes through a shell that
/// expands what it reads, so `candidate_writer` writes only candidates made of
/// the characters the scripts' static lists allow and counts the others as
/// skipped: a provider that returns `$(rm -rf ~)` writes nothing for it.

export module etcli.run:providers;

import etcli;
import :writer;
import :handlers;
import std;

namespace etcli {

namespace detail {

/// @brief Whether a character may appear in a candidate a script's shell reads.
///
/// The same set as the static lists of the generated scripts: letters, digits and
/// `- _ . / @ % + , =`.
///
/// @param character The character.
/// @return True when it is allowed.
constexpr auto is_candidate_character(char character) -> bool {
  return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
         (character >= '0' && character <= '9') || character == '-' || character == '_' || character == '.' || character == '/' ||
         character == '@' || character == '%' || character == '+' || character == ',' || character == '=';
}

/// @brief Whether a whole candidate is allowed: not empty, and only allowed characters.
/// @param candidate The candidate.
/// @return True when `candidate_writer` would write it.
constexpr auto is_candidate(std::string_view candidate) -> bool {
  return !candidate.empty() && std::ranges::all_of(candidate, is_candidate_character);
}

} // namespace detail

/// @brief Where a provider puts its candidates: one line each, to the program's stdout.
///
/// Made by `complete`; a provider receives it by reference and calls `add`. It
/// writes through the caller's writer and stops writing after the first write that
/// fails.
export class candidate_writer {
public:
  /// @brief Write through a writer.
  /// @param out Where candidates go, one per line. A writer refers to its object, which must outlive this one; the
  ///        writer itself is copied, so one made from a sink in the call is fine.
  constexpr explicit candidate_writer(writer out) noexcept : _out{out} {
  }

  /// @brief Offer a candidate.
  ///
  /// A candidate is written as itself and a newline when it is not empty and
  /// holds only letters, digits and `- _ . / @ % + , =`; any other is skipped and
  /// counted, never changed, so what a shell reads is what the provider meant.
  ///
  /// @param candidate The candidate.
  /// @return True when it was written.
  constexpr auto add(std::string_view candidate) -> bool {
    if (!detail::is_candidate(candidate)) {
      ++_skipped;
      return false;
    }
    if (_failed) {
      return false;
    }
    if (!_out(candidate) || !_out("\n")) {
      _failed = true;
      return false;
    }
    ++_written;
    return true;
  }

  /// @brief How many candidates were written.
  /// @return The count.
  [[nodiscard]] constexpr auto written() const noexcept -> std::size_t {
    return _written;
  }

  /// @brief How many candidates were skipped because they are not allowed.
  /// @return The count.
  [[nodiscard]] constexpr auto skipped() const noexcept -> std::size_t {
    return _skipped;
  }

  /// @brief Whether a write failed.
  /// @return True after the first write that returned false.
  [[nodiscard]] constexpr auto failed() const noexcept -> bool {
    return _failed;
  }

private:
  writer      _out;
  std::size_t _written{0};
  std::size_t _skipped{0};
  bool        _failed{false};
};

/// @brief A reference to a program's providers, as `run_options` holds it.
///
/// Called with a provider's name, the prefix typed so far and the writer to give
/// it candidates; it returns whether a provider of that name exists. A table from
/// `providers<tree>(...)` binds to it, as a handler's writer does.
export using provider_ref = callable_ref<bool(std::string_view, std::string_view, candidate_writer&)>;

namespace detail {

/// @brief Whether any option or positional of the tree names a dynamic provider.
/// @tparam Tree The declaration tree.
/// @param name The provider name.
/// @return True when a completion declares it.
template <auto Tree>
consteval auto tree_declares_provider(std::string_view name) -> bool {
  for (std::size_t command = 0; command < Tree.size(); ++command) {
    auto const& node = Tree.nodes_[command];
    for (std::size_t index = 0; index < node.option_count_; ++index) {
      auto const& metadata = node.options_[index].completion_;
      if (metadata.kind_ == completion_kind::dynamic && metadata.provider_.view() == name) {
        return true;
      }
    }
    for (std::size_t index = 0; index < node.positional_count_; ++index) {
      auto const& metadata = node.positionals_[index].completion_;
      if (metadata.kind_ == completion_kind::dynamic && metadata.provider_.view() == name) {
        return true;
      }
    }
  }
  return false;
}

/// @brief Whether an entry's name is declared by a completion of the tree.
/// @tparam Tree The declaration tree.
/// @tparam Entry A `provider_entry`.
template <auto Tree, typename Entry>
inline constexpr bool provider_declared = tree_declares_provider<Tree>(Entry::name());

/// @brief Whether an entry's function fits: it takes the prefix and the candidate writer and returns nothing.
/// @tparam Entry A `provider_entry`.
template <typename Entry>
inline constexpr bool provider_fits =
    std::is_invocable_r_v<void, decltype(std::declval<Entry const&>().function_) const&, std::string_view, candidate_writer&>;

/// @brief Whether no two entries have the same name.
/// @tparam Entries The entries.
template <typename... Entries>
consteval auto distinct_providers() -> bool {
  constexpr std::array<std::string_view, sizeof...(Entries)> names{Entries::name()...};
  for (std::size_t first = 0; first < names.size(); ++first) {
    for (std::size_t second = first + 1; second < names.size(); ++second) {
      if (names[first] == names[second]) {
        return false;
      }
    }
  }
  return true;
}

} // namespace detail

/// @brief One entry of a providers table: a provider's name and its function.
/// @tparam Name The provider's name, as the tree's `dynamic_completion` spells it.
/// @tparam Function The function's type.
export template <detail::path_literal Name, typename Function>
struct provider_entry {
  /// @brief The function.
  Function function_;

  /// @brief The name the entry serves.
  /// @return The name text.
  [[nodiscard]] static constexpr auto name() -> std::string_view {
    return Name.view();
  }
};

/// @brief Name a provider and give it its function.
///
/// `provide<"hosts">(hosts)`, where `hosts` is callable as
/// `hosts(std::string_view prefix, etcli::candidate_writer& out)` and calls
/// `out.add(candidate)` for each candidate it offers. It need not filter by the
/// prefix: the generated scripts do.
///
/// @tparam Name The provider's name.
/// @tparam Function The function's type, deduced.
/// @param function A callable; it is copied into the table.
/// @return The entry, for `providers`.
export template <detail::path_literal Name, typename Function>
[[nodiscard]] constexpr auto provide(Function function) -> provider_entry<Name, std::decay_t<Function>> {
  return {std::move(function)};
}

/// @brief The providers of a program, checked against its tree.
///
/// Every name must be declared by a `dynamic_completion` of the tree, no name may
/// appear twice and every function must take a prefix and a `candidate_writer`
/// (SPEC-COMP-11). A name the tree declares but the table leaves out simply
/// completes nothing. Built by `providers`.
///
/// @tparam Tree The declaration tree.
/// @tparam Entries The `provider_entry` types.
export template <auto Tree, typename... Entries>
class provider_table {
  static_assert((detail::provider_declared<Tree, Entries> && ...),
                "etcli providers: the name is declared by no completion of the tree");
  static_assert(detail::distinct_providers<Entries...>(), "etcli providers: a provider is named by two entries");
  static_assert((detail::provider_fits<Entries> && ...),
                "etcli providers: a provider does not fit: it must take a prefix and a candidate_writer and return nothing");

public:
  /// @brief Hold the entries.
  /// @param entries The entries, from `provide`.
  constexpr explicit provider_table(Entries... entries) : _entries{std::move(entries)...} {
  }

  /// @brief Call the provider of a name.
  /// @param name The provider's name.
  /// @param prefix What has been typed of the word being completed.
  /// @param out Where the provider puts its candidates.
  /// @return True when the table has a provider of that name, whether or not it offered anything.
  constexpr auto operator()(std::string_view name, std::string_view prefix, candidate_writer& out) const -> bool {
    return std::apply([&](auto const&... entry) { return (call_one(entry, name, prefix, out) || ...); }, _entries);
  }

private:
  template <typename Entry>
  static constexpr auto call_one(Entry const& entry, std::string_view name, std::string_view prefix, candidate_writer& out)
      -> bool {
    if (Entry::name() != name) {
      return false;
    }
    std::invoke(entry.function_, prefix, out);
    return true;
  }

  std::tuple<Entries...> _entries;
};

/// @brief Declare the providers of a program beside its tree.
///
/// `etcli::providers<tree>(etcli::provide<"hosts">(hosts))`.
///
/// @tparam Tree The declaration tree the entries are checked against.
/// @tparam Entries The entry types, deduced.
/// @param entries The entries, from `provide`.
/// @return The checked table, for `complete` and `run_options::providers_`.
export template <auto Tree, typename... Entries>
[[nodiscard]] constexpr auto providers(Entries... entries) -> provider_table<Tree, Entries...> {
  return provider_table<Tree, Entries...>{std::move(entries)...};
}

/// @brief Answer a generated script's `__complete` request (SPEC-COMP-12).
///
/// `words` are the tokens after `__complete`: the option's canonical long name,
/// then the prefix typed so far, which may be absent. The first option of the tree
/// whose long name is that and whose completion is `dynamic` names a provider;
/// the provider is called with the prefix and each candidate it offers is written,
/// one per line, by a `candidate_writer`. The writer is flushed afterwards. With no
/// words, an option that is not dynamic, a provider the table lacks or an empty
/// `providers`, nothing is written and nothing is flushed. Words after the prefix
/// are ignored. It allocates nothing and reads nothing of the process.
///
/// @tparam Caps The tree's capacity profile.
/// @param tree The declaration tree.
/// @param providers The program's providers, from `providers<tree>(...)`; an empty reference completes nothing.
/// @param words The tokens after `__complete`.
/// @param out Where candidates are written.
/// @return False when a write or the flush failed; true otherwise.
export template <capacities Caps>
constexpr auto complete(command_tree<Caps> const& tree, provider_ref providers, borrowed_arguments const& words,
                        writer const& out) -> bool {
  if (!providers || words.empty()) {
    return true;
  }
  auto const option = words[0];
  auto const prefix = words.size() >= 2 ? words[1] : std::string_view{};
  for (std::size_t command = 0; command < tree.count_; ++command) {
    auto const& node = tree.nodes_.at(command);
    for (std::size_t index = 0; index < node.option_count_; ++index) {
      auto const& declared = node.options_.at(index);
      if (declared.long_name_.view() != option || declared.completion_.kind_ != completion_kind::dynamic) {
        continue;
      }
      candidate_writer candidates{out};
      if (!providers(declared.completion_.provider_.view(), prefix, candidates)) {
        return true;
      }
      return !candidates.failed() && out.flush();
    }
  }
  return true;
}

} // namespace etcli
