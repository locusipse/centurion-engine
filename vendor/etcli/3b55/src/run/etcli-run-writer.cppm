/// @file etcli-run-writer.cppm
/// @brief `etcli.run:writer` — how the runner reaches the process: non-owning
/// callable references, the writer, and the writer over a `std::FILE*`.
///
/// The runner never opens, writes or flushes a stream of its own (SPEC-SCOPE-4).
/// Everything it emits goes through a `writer` its caller hands it, and
/// everything it needs to know about the machine (whether stdout is a terminal,
/// what `NO_COLOR` holds) comes through a value or a lookup function the caller
/// supplies. That is what lets a whole run be tested over strings, and checked
/// in a `static_assert`, with no process behind it.
///
/// The references are non-owning on purpose. An owning, type-erased callable
/// (`std::function`) may allocate, and ADR 0002 allows no allocation on this
/// path; a pointer to the caller's object and one function pointer need no
/// storage and are constant-evaluable. The price is the usual one: the callable
/// must outlive every use, so a reference binds only to an lvalue, and a
/// temporary is rejected rather than left to dangle.

export module etcli.run:writer;

import std;

namespace etcli {

/// @brief A non-owning reference to a callable with the signature `Signature`.
///
/// Holds the address of the caller's object and one function pointer; copies
/// are cheap and the callable is never copied. An empty reference tests false
/// and must not be called.
///
/// @tparam Signature A function type, `Result(Arguments...)`.
export template <typename Signature>
class callable_ref;

/// @brief The specialization over a function type.
/// @tparam Result The result type of a call.
/// @tparam Arguments The argument types of a call.
export template <typename Result, typename... Arguments>
class callable_ref<Result(Arguments...)> {
public:
  /// @brief An empty reference; it tests false.
  constexpr callable_ref() noexcept = default;

  /// @brief Refer to the caller's callable.
  /// @tparam Callable The callable's type; an lvalue reference.
  /// @param callable The callable to call through. It must outlive every call.
  ///
  /// Only an lvalue object binds: a temporary would be destroyed at the end of
  /// the statement and leave the reference pointing at nothing, and a plain
  /// function has no object to point at, so wrap it in a lambda.
  template <typename Callable>
    requires(std::is_lvalue_reference_v<Callable> && !std::is_function_v<std::remove_reference_t<Callable>> &&
             !std::same_as<std::remove_cvref_t<Callable>, callable_ref> && std::is_invocable_r_v<Result, Callable, Arguments...>)
  constexpr callable_ref(Callable&& callable) noexcept // NOLINT(google-explicit-constructor)
      : _object{const_cast<void*>(static_cast<void const*>(std::addressof(callable)))}, _call{&invoke_through<Callable>} {
  }

  /// @brief Whether the reference holds a callable.
  /// @return True unless the reference is empty.
  [[nodiscard]] constexpr explicit operator bool() const noexcept {
    return _call != nullptr;
  }

  /// @brief Call the referenced callable.
  /// @param arguments The arguments to forward.
  /// @return What the callable returns.
  constexpr auto operator()(Arguments... arguments) const -> Result {
    return _call(_object, std::forward<Arguments>(arguments)...);
  }

private:
  template <typename Callable>
  static constexpr auto invoke_through(void* object, Arguments... arguments) -> Result {
    return std::invoke(*static_cast<std::remove_reference_t<Callable>*>(object), std::forward<Arguments>(arguments)...);
  }

  void* _object{nullptr};
  auto (*_call)(void*, Arguments...) -> Result{nullptr};
};

/// @brief Where the runner writes: a non-owning reference to a callable that
/// takes text and says whether it was written.
///
/// A writer is `bool(std::string_view)`: it returns `false` when the write
/// failed. When the referenced object also has a `flush()`, the runner calls it
/// at the points SPEC-RUN names; an object without one is simply never flushed.
/// A writer binds to an lvalue only, which must outlive every use.
export class writer {
public:
  /// @brief Refer to the caller's writing object.
  /// @tparam Sink The object's type; an lvalue reference to a callable taking a
  ///         `std::string_view` and returning something convertible to `bool`.
  /// @param sink The object to write through. It must outlive every use.
  template <typename Sink>
    requires(std::is_lvalue_reference_v<Sink> && !std::is_function_v<std::remove_reference_t<Sink>> &&
             !std::same_as<std::remove_cvref_t<Sink>, writer> && std::is_invocable_r_v<bool, Sink, std::string_view>)
  constexpr writer(Sink&& sink) noexcept // NOLINT(google-explicit-constructor)
      : _object{const_cast<void*>(static_cast<void const*>(std::addressof(sink)))}, _write{&write_through<Sink>},
        _flush{&flush_through<Sink>} {
  }

  /// @brief Write text.
  /// @param text The characters to write.
  /// @return False when the write failed.
  constexpr auto operator()(std::string_view text) const -> bool {
    return _write(_object, text);
  }

  /// @brief Flush what has been written, when the object can.
  /// @return False when the object's flush failed; true otherwise, including
  ///         when the object has nothing to flush.
  constexpr auto flush() const -> bool {
    return _flush(_object);
  }

private:
  template <typename Sink>
  static constexpr auto write_through(void* object, std::string_view text) -> bool {
    return static_cast<bool>(std::invoke(*static_cast<std::remove_reference_t<Sink>*>(object), text));
  }

  template <typename Sink>
  static constexpr auto flush_through(void* object) -> bool {
    auto& target = *static_cast<std::remove_reference_t<Sink>*>(object);
    if constexpr (requires { static_cast<bool>(target.flush()); }) {
      return static_cast<bool>(target.flush());
    } else if constexpr (requires { target.flush(); }) {
      target.flush();
      return true;
    } else {
      return true;
    }
  }

  void* _object;
  auto (*_write)(void*, std::string_view) -> bool;
  auto (*_flush)(void*) -> bool;
};

/// @brief A writer's backing object over a C stream.
///
/// Writes with `std::fwrite` and flushes with `std::fflush`. It is the one
/// place in `etcli.run` that touches a stream (SPEC-WRITE-1), and it is the
/// caller who names which: `etcli::stdio_writer standard_out{stdout};`, then
/// `.stdout_ = standard_out` in the run options.
export class stdio_writer {
public:
  /// @brief Wrap a stream.
  /// @param stream The stream to write to; it must stay open while in use.
  constexpr explicit stdio_writer(std::FILE* stream) noexcept : _stream{stream} {
  }

  /// @brief Write text to the stream.
  /// @param text The characters to write.
  /// @return False when `std::fwrite` stored fewer bytes than asked.
  auto operator()(std::string_view text) const -> bool {
    return text.empty() || std::fwrite(text.data(), 1, text.size(), _stream) == text.size();
  }

  /// @brief Flush the stream.
  /// @return False when `std::fflush` failed.
  auto flush() const -> bool {
    return std::fflush(_stream) == 0;
  }

private:
  std::FILE* _stream;
};

/// @brief The environment lookup `run_options::environment_` takes: a variable
/// name gives its value, or nothing when it is unset.
export using environment_lookup = callable_ref<std::optional<std::string_view>(std::string_view)>;

} // namespace etcli
