/// @file
/// @brief Implements the daemon client.
module;

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

module centurion.engine.client;

import std;
import centurion.engine.json;
import centurion.engine.wire;

namespace centurion::engine::client {

namespace {

auto refused(wire::failure const& failure) -> error {
  return error{to_error_code(failure.code_), failure.message_};
}

auto unexpected_message() -> error {
  return error{error_code::protocol, "the daemon sent a message this client didn't expect"};
}

} // namespace

auto to_error_code(wire::status status) noexcept -> error_code {
  switch (status) {
  case wire::status::invalid:
    return error_code::invalid;
  case wire::status::not_found:
    return error_code::not_found;
  case wire::status::conflict:
    return error_code::conflict;
  case wire::status::fenced:
    return error_code::fenced;
  case wire::status::resource_exhausted:
    return error_code::resource_exhausted;
  case wire::status::unavailable:
    return error_code::unavailable;
  case wire::status::unsupported:
  case wire::status::unsupported_protocol:
    return error_code::unsupported;
  case wire::status::protocol:
    return error_code::protocol;
  case wire::status::internal:
    return error_code::internal;
  }
  return error_code::internal;
}

connection::connection(int descriptor) : _descriptor(descriptor) {
}

connection::~connection() {
  if (_descriptor >= 0) {
    ::close(_descriptor);
  }
}

connection::connection(connection&& other) noexcept
    : _descriptor(std::exchange(other._descriptor, -1)), _reader(std::move(other._reader)), _welcome(std::move(other._welcome)),
      _next_id(other._next_id) {
}

auto connection::operator=(connection&& other) noexcept -> connection& {
  if (this != &other) {
    if (_descriptor >= 0) {
      ::close(_descriptor);
    }
    _descriptor = std::exchange(other._descriptor, -1);
    _reader     = std::move(other._reader);
    _welcome    = std::move(other._welcome);
    _next_id    = other._next_id;
  }
  return *this;
}

auto connection::open(std::filesystem::path const& socket, connect_options const& options) -> std::expected<connection, error> {
  if (!wire::valid_scope(options.scope_)) {
    return std::unexpected(
        error{error_code::invalid, std::format("scope \"{}\" is not 1 to 64 of a-z, 0-9, '.', '_' and '-'", options.scope_)});
  }
  auto       address = ::sockaddr_un{};
  auto const path    = socket.string();
  if (path.size() >= sizeof address.sun_path) {
    return std::unexpected(error{error_code::invalid, std::format("socket path {} is too long", path)});
  }
  auto const descriptor = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (descriptor < 0) {
    return std::unexpected(error{error_code::connect, std::format("cannot create a socket: {}", std::strerror(errno))});
  }
  ::fcntl(descriptor, F_SETFD, FD_CLOEXEC);
#if defined(SO_NOSIGPIPE)
  auto const on = 1;
  ::setsockopt(descriptor, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
  address.sun_family = AF_UNIX;
  std::ranges::copy(path, address.sun_path);
  if (::connect(descriptor, reinterpret_cast<::sockaddr const*>(&address), sizeof address) != 0) {
    auto failure = error{error_code::connect, std::format("no daemon is listening on {}: {}", path, std::strerror(errno))};
    ::close(descriptor);
    return std::unexpected(std::move(failure));
  }
  auto opened = connection{descriptor};
  if (auto sent =
          opened.send(wire::hello{.protocols_ = {wire::protocol_version}, .client_ = options.client_, .scope_ = options.scope_});
      !sent) {
    return std::unexpected(sent.error());
  }
  auto answer = opened.receive(std::chrono::steady_clock::now() + options.timeout_);
  if (!answer) {
    return std::unexpected(answer.error());
  }
  if (auto const* failed = std::get_if<wire::connection_error>(&*answer)) {
    return std::unexpected(refused(failed->failure_));
  }
  auto const* welcome = std::get_if<wire::welcome>(&*answer);
  if (welcome == nullptr) {
    return std::unexpected(unexpected_message());
  }
  opened._welcome = *welcome;
  opened._reader  = wire::frame_reader{static_cast<std::size_t>(welcome->limits_.max_frame_bytes_)};
  return opened;
}

auto connection::welcome() const noexcept -> wire::welcome const& {
  return _welcome;
}

auto connection::send(wire::client_message const& message) -> std::expected<void, error> {
  auto body = wire::encode(message);
  if (!body) {
    return std::unexpected(error{error_code::invalid, std::string{body.error().message()}});
  }
  auto frame = wire::encode_frame(*body);
  if (!frame) {
    return std::unexpected(error{error_code::invalid, std::string{frame.error().message()}});
  }
  auto remaining = std::string_view{*frame};
  while (!remaining.empty()) {
    auto const written = ::send(_descriptor, remaining.data(), remaining.size(),
                                0
#if defined(MSG_NOSIGNAL)
                                    | MSG_NOSIGNAL
#endif
    );
    if (written < 0 && errno == EINTR) {
      continue;
    }
    if (written <= 0) {
      return std::unexpected(error{error_code::closed, "the daemon closed the connection"});
    }
    remaining.remove_prefix(static_cast<std::size_t>(written));
  }
  return {};
}

auto connection::receive(std::chrono::steady_clock::time_point deadline) -> std::expected<wire::server_message, error> {
  while (true) {
    auto body = _reader.next();
    if (!body) {
      return std::unexpected(error{error_code::protocol, std::string{body.error().message()}});
    }
    if (*body) {
      auto message = wire::parse_server_message(**body);
      if (!message) {
        return std::unexpected(error{error_code::protocol, std::string{message.error().message()}});
      }
      return std::move(*message);
    }
    auto const left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
    if (left <= 0) {
      return std::unexpected(error{error_code::timeout, "the daemon didn't answer in time"});
    }
    auto       ready  = ::pollfd{.fd = _descriptor, .events = POLLIN, .revents = 0};
    auto const polled = ::poll(&ready, 1, static_cast<int>(std::min<long long>(left, 60'000)));
    if (polled < 0 && errno != EINTR) {
      return std::unexpected(error{error_code::closed, std::format("cannot wait on the connection: {}", std::strerror(errno))});
    }
    if (polled <= 0) {
      continue;
    }
    auto       buffer = std::array<char, 64 * 1024>{};
    auto const read   = ::read(_descriptor, buffer.data(), buffer.size());
    if (read < 0 && errno == EINTR) {
      continue;
    }
    if (read <= 0) {
      return std::unexpected(error{error_code::closed, "the daemon closed the connection"});
    }
    _reader.feed(std::string_view{buffer.data(), static_cast<std::size_t>(read)});
  }
}

auto connection::call(std::string_view op, std::string_view args_json, std::chrono::milliseconds timeout)
    -> std::expected<std::string, error> {
  auto const id = _next_id++;
  if (auto sent = send(wire::request{.id_ = id, .op_ = std::string{op}, .args_json_ = std::string{args_json}}); !sent) {
    return std::unexpected(sent.error());
  }
  auto const deadline = std::chrono::steady_clock::now() + timeout;
  while (true) {
    auto message = receive(deadline);
    if (!message) {
      return std::unexpected(message.error());
    }
    if (auto const* failed = std::get_if<wire::connection_error>(&*message)) {
      return std::unexpected(refused(failed->failure_));
    }
    auto const* answer = std::get_if<wire::response>(&*message);
    if (answer == nullptr || answer->id_ != id) {
      continue; // a late item of a stream this client cancelled
    }
    if (!answer->outcome_) {
      return std::unexpected(refused(answer->outcome_.error()));
    }
    return *answer->outcome_;
  }
}

auto connection::end_stream(std::uint64_t id) -> void {
  if (!send(wire::cancel{.id_ = id})) {
    return;
  }
  // The daemon ends a cancelled stream at once; events already on the way come first. A daemon that does not answer
  // within the bound leaves the stream to the connection's close.
  auto const deadline = std::chrono::steady_clock::now() + stream_end_wait;
  while (true) {
    auto message = receive(deadline);
    if (!message || std::holds_alternative<wire::connection_error>(*message)) {
      return;
    }
    if (auto const* ended = std::get_if<wire::stream_end>(&*message); ended != nullptr && ended->id_ == id) {
      return;
    }
    if (auto const* answer = std::get_if<wire::response>(&*message); answer != nullptr && answer->id_ == id) {
      return;
    }
  }
}

auto connection::follow(std::string_view run_id, std::uint64_t after_sequence, bool until_settled,
                        std::function<bool(std::string_view event_json)> const& on_event, std::chrono::milliseconds timeout)
    -> std::expected<follow_end, error> {
  auto args = json::writer{};
  args.begin_object()
      .key("run_id")
      .value(run_id)
      .key("after_sequence")
      .value(after_sequence)
      .key("until_settled")
      .value(until_settled)
      .end_object();
  auto args_json = args.finish();
  if (!args_json) {
    return std::unexpected(error{error_code::invalid, std::string{args_json.error().message()}});
  }
  auto const id = _next_id++;
  if (auto sent = send(wire::request{.id_ = id, .op_ = "run.follow", .args_json_ = std::move(*args_json)}); !sent) {
    return std::unexpected(sent.error());
  }
  auto cancelled = false;
  while (true) {
    auto message = receive(std::chrono::steady_clock::now() + timeout);
    if (!message) {
      // A follow that times out ends its stream on the daemon before it returns: a stream left open counts against
      // the connection's open requests, and a caller that follows in slices would exhaust them.
      if (message.error().code() == error_code::timeout) {
        end_stream(id);
      }
      return std::unexpected(message.error());
    }
    if (auto const* failed = std::get_if<wire::connection_error>(&*message)) {
      return std::unexpected(refused(failed->failure_));
    }
    if (auto const* answer = std::get_if<wire::response>(&*message); answer != nullptr && answer->id_ == id) {
      // A follow answers with a response only when it is refused.
      return std::unexpected(answer->outcome_ ? unexpected_message() : refused(answer->outcome_.error()));
    }
    if (auto const* ended = std::get_if<wire::stream_end>(&*message); ended != nullptr && ended->id_ == id) {
      return follow_end{.reason_ = ended->reason_, .cursor_ = ended->cursor_};
    }
    if (auto const* item = std::get_if<wire::event>(&*message); item != nullptr && item->id_ == id && !cancelled) {
      if (!on_event(item->data_json_)) {
        cancelled = true;
        if (auto sent = send(wire::cancel{.id_ = id}); !sent) {
          return std::unexpected(sent.error());
        }
      }
    }
  }
}

} // namespace centurion::engine::client
