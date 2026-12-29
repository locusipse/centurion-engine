/// @file
/// @brief Implements the daemon protocol's framing and messages.
module centurion.engine.wire;

import std;
import centurion.engine.json;

namespace centurion::engine::wire {

namespace {

constexpr std::array status_names{
    std::pair{status::invalid, std::string_view{"invalid"}},
    std::pair{status::not_found, std::string_view{"not_found"}},
    std::pair{status::conflict, std::string_view{"conflict"}},
    std::pair{status::fenced, std::string_view{"fenced"}},
    std::pair{status::resource_exhausted, std::string_view{"resource_exhausted"}},
    std::pair{status::unavailable, std::string_view{"unavailable"}},
    std::pair{status::unsupported, std::string_view{"unsupported"}},
    std::pair{status::protocol, std::string_view{"protocol"}},
    std::pair{status::internal, std::string_view{"internal"}},
    std::pair{status::unsupported_protocol, std::string_view{"unsupported_protocol"}},
};

constexpr std::array end_reason_names{
    std::pair{end_reason::terminal, std::string_view{"terminal"}},
    std::pair{end_reason::cancelled, std::string_view{"cancelled"}},
    std::pair{end_reason::lagging, std::string_view{"lagging"}},
    std::pair{end_reason::shutdown, std::string_view{"shutdown"}},
};

auto malformed(std::string message) -> error {
  return error{error_code::malformed, std::move(message)};
}

// ---------------------------------------------------------------------------
// encoding

// Writes @p text, which must be one JSON value, minified. A parse failure is kept as the result's error.
auto embed(json::writer& out, std::string_view text, std::string_view field, std::optional<error>& failed) -> void {
  auto parsed = json::document::parse(text);
  if (!parsed) {
    if (!failed) {
      failed = malformed(std::format("{} is not JSON: {}", field, parsed.error().message()));
    }
    out.null();
    return;
  }
  out.value(parsed->root());
}

auto embed_object(json::writer& out, std::string_view text, std::string_view field, std::optional<error>& failed) -> void {
  auto parsed = json::document::parse(text);
  if (!parsed || parsed->root().type() != json::value_type::object) {
    if (!failed) {
      failed = malformed(std::format("{} is not a JSON object", field));
    }
    out.begin_object().end_object();
    return;
  }
  out.value(parsed->root());
}

auto write_failure(json::writer& out, failure const& value, std::optional<error>& failed) -> void {
  out.key("code").value(to_string(value.code_));
  out.key("message").value(value.message_);
  out.key("details");
  embed_object(out, value.details_json_, "details", failed);
}

auto finish(json::writer& out, std::optional<error> const& failed) -> std::expected<std::string, error> {
  if (failed) {
    return std::unexpected(*failed);
  }
  auto text = out.finish();
  if (!text) {
    return std::unexpected(malformed(std::string{text.error().message()}));
  }
  return std::move(*text);
}

struct client_encoder {
  json::writer&         out_;
  std::optional<error>& failed_;

  auto operator()(hello const& value) const -> void {
    out_.key("type").value("hello");
    out_.key("protocols").begin_array();
    for (auto const version : value.protocols_) {
      out_.value(static_cast<std::uint64_t>(version));
    }
    out_.end_array();
    out_.key("client").value(value.client_);
    out_.key("scope").value(value.scope_);
  }
  auto operator()(request const& value) const -> void {
    out_.key("type").value("request").key("id").value(value.id_).key("op").value(value.op_).key("args");
    embed_object(out_, value.args_json_, "args", failed_);
  }
  auto operator()(cancel const& value) const -> void {
    out_.key("type").value("cancel").key("id").value(value.id_);
  }
};

struct server_encoder {
  json::writer&         out_;
  std::optional<error>& failed_;

  auto operator()(welcome const& value) const -> void {
    out_.key("type").value("welcome");
    out_.key("protocol").value(static_cast<std::uint64_t>(value.protocol_));
    out_.key("engine").value(value.engine_);
    out_.key("principal").value(value.principal_);
    out_.key("ops").begin_array();
    for (auto const& op : value.ops_) {
      out_.value(op);
    }
    out_.end_array();
    out_.key("limits").begin_object();
    out_.key("max_frame_bytes").value(value.limits_.max_frame_bytes_);
    out_.key("max_in_flight").value(value.limits_.max_in_flight_);
    out_.end_object();
    // Added within protocol 1; left out when empty, as a daemon before them sent neither.
    if (!value.server_.empty()) {
      out_.key("server").value(value.server_);
    }
    if (!value.contracts_.empty()) {
      out_.key("contracts").value(value.contracts_);
    }
    if (value.schema_ != 0) {
      out_.key("schema").value(value.schema_);
    }
  }
  auto operator()(response const& value) const -> void {
    out_.key("type").value("response").key("id").value(value.id_);
    if (value.outcome_) {
      out_.key("result");
      embed(out_, *value.outcome_, "result", failed_);
    } else {
      out_.key("error").begin_object();
      write_failure(out_, value.outcome_.error(), failed_);
      out_.end_object();
    }
  }
  auto operator()(event const& value) const -> void {
    out_.key("type").value("event").key("id").value(value.id_).key("data");
    embed(out_, value.data_json_, "data", failed_);
  }
  auto operator()(stream_end const& value) const -> void {
    out_.key("type").value("end").key("id").value(value.id_);
    out_.key("reason").value(to_string(value.reason_)).key("cursor").value(value.cursor_);
  }
  auto operator()(connection_error const& value) const -> void {
    out_.key("type").value("error");
    write_failure(out_, value.failure_, failed_);
    if (!value.supported_.empty()) {
      out_.key("supported").begin_array();
      for (auto const version : value.supported_) {
        out_.value(static_cast<std::uint64_t>(version));
      }
      out_.end_array();
    }
  }
};

// ---------------------------------------------------------------------------
// decoding

auto field(json::value const& root, std::string_view name) -> std::expected<json::value, error> {
  auto found = root.at_key(name);
  if (!found) {
    return std::unexpected(malformed(std::format("missing field \"{}\"", name)));
  }
  return *found;
}

template <typename Value> auto read(json::value const& root, std::string_view name) -> std::expected<Value, error> {
  auto found = field(root, name);
  if (!found) {
    return std::unexpected(found.error());
  }
  auto value = found->get<Value>();
  if (!value) {
    return std::unexpected(malformed(std::format("field \"{}\" has the wrong type", name)));
  }
  return std::move(*value);
}

template <typename Value>
auto read_or(json::value const& root, std::string_view name, Value fallback) -> std::expected<Value, error> {
  if (!root.at_key(name)) {
    return fallback;
  }
  return read<Value>(root, name);
}

auto read_json(json::value const& root, std::string_view name, bool object_only) -> std::expected<std::string, error> {
  auto found = field(root, name);
  if (!found) {
    return std::unexpected(found.error());
  }
  if (object_only && found->type() != json::value_type::object) {
    return std::unexpected(malformed(std::format("field \"{}\" is not an object", name)));
  }
  auto text = json::minify(*found);
  if (!text) {
    return std::unexpected(malformed(std::string{text.error().message()}));
  }
  return std::move(*text);
}

auto read_versions(json::value const& root, std::string_view name) -> std::expected<std::vector<std::uint32_t>, error> {
  auto found = field(root, name);
  if (!found) {
    return std::unexpected(found.error());
  }
  auto items = found->get_array();
  if (!items) {
    return std::unexpected(malformed(std::format("field \"{}\" is not an array", name)));
  }
  auto versions = std::vector<std::uint32_t>{};
  for (auto const item : *items) {
    auto version = item.get<std::uint64_t>();
    if (!version || *version > std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(malformed(std::format("field \"{}\" holds a value that isn't a version", name)));
    }
    versions.push_back(static_cast<std::uint32_t>(*version));
  }
  return versions;
}

auto read_failure(json::value const& root) -> std::expected<failure, error> {
  auto code    = read<std::string>(root, "code");
  auto message = read_or<std::string>(root, "message", {});
  if (!code || !message) {
    return std::unexpected(!code ? code.error() : message.error());
  }
  auto details = root.at_key("details") ? read_json(root, "details", true) : std::expected<std::string, error>{"{}"};
  if (!details) {
    return std::unexpected(details.error());
  }
  // A code this version doesn't know is still an error; `internal` is the closest reading of it.
  return failure{.code_         = parse_status(*code).value_or(status::internal),
                 .message_      = std::move(*message),
                 .details_json_ = std::move(*details)};
}

struct parsed_frame {
  json::document document_;
  std::string    type_;
};

auto parse_frame(std::string_view body) -> std::expected<parsed_frame, error> {
  auto document = json::document::parse(body);
  if (!document) {
    return std::unexpected(malformed(std::format("frame is not JSON: {}", document.error().message())));
  }
  if (document->root().type() != json::value_type::object) {
    return std::unexpected(malformed("frame is not a JSON object"));
  }
  auto type = read<std::string>(document->root(), "type");
  if (!type) {
    return std::unexpected(type.error());
  }
  return parsed_frame{.document_ = std::move(*document), .type_ = std::move(*type)};
}

auto unexpected_type(std::string_view type) -> error {
  return error{error_code::unexpected, std::format("unexpected message type \"{}\"", type)};
}

} // namespace

// ---------------------------------------------------------------------------
// framing

auto encode_frame(std::string_view body) -> std::expected<std::string, error> {
  if (body.size() > max_frame_bytes_ceiling) {
    return std::unexpected(
        error{error_code::oversized, std::format("frame of {} bytes exceeds {}", body.size(), max_frame_bytes_ceiling)});
  }
  auto const length = static_cast<std::uint32_t>(body.size());
  auto       frame  = std::string{};
  frame.reserve(header_bytes + body.size());
  frame.push_back(static_cast<char>((length >> 24U) & 0xFFU));
  frame.push_back(static_cast<char>((length >> 16U) & 0xFFU));
  frame.push_back(static_cast<char>((length >> 8U) & 0xFFU));
  frame.push_back(static_cast<char>(length & 0xFFU));
  frame.append(body);
  return frame;
}

frame_reader::frame_reader(std::size_t max_frame_bytes) : _max_frame_bytes(max_frame_bytes) {
}

auto frame_reader::feed(std::string_view bytes) -> void {
  if (_offset > 0 && _offset == _buffer.size()) {
    _buffer.clear();
    _offset = 0;
  }
  _buffer.append(bytes);
}

auto frame_reader::next() -> std::expected<std::optional<std::string>, error> {
  if (_failure) {
    return std::unexpected(error{error_code::oversized, *_failure});
  }
  if (buffered() < header_bytes) {
    return std::optional<std::string>{};
  }
  auto const byte = [&](std::size_t index) {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(_buffer[_offset + index]));
  };
  auto const length = std::size_t{(byte(0) << 24U) | (byte(1) << 16U) | (byte(2) << 8U) | byte(3)};
  if (length > _max_frame_bytes) {
    _failure = std::format("frame of {} bytes exceeds {}", length, _max_frame_bytes);
    return std::unexpected(error{error_code::oversized, *_failure});
  }
  if (buffered() < header_bytes + length) {
    return std::optional<std::string>{};
  }
  auto body = _buffer.substr(_offset + header_bytes, length);
  _offset += header_bytes + length;
  if (_offset == _buffer.size()) {
    _buffer.clear();
    _offset = 0;
  } else if (_offset > 64 * 1024 && _offset * 2 > _buffer.size()) {
    _buffer.erase(0, _offset);
    _offset = 0;
  }
  return std::optional{std::move(body)};
}

auto frame_reader::buffered() const noexcept -> std::size_t {
  return _buffer.size() - _offset;
}

// ---------------------------------------------------------------------------
// names

auto to_string(status code) noexcept -> std::string_view {
  for (auto const& [value, name] : status_names) {
    if (value == code) {
      return name;
    }
  }
  return "internal";
}

auto parse_status(std::string_view name) noexcept -> std::optional<status> {
  for (auto const& [value, spelling] : status_names) {
    if (spelling == name) {
      return value;
    }
  }
  return std::nullopt;
}

auto to_string(end_reason reason) noexcept -> std::string_view {
  for (auto const& [value, name] : end_reason_names) {
    if (value == reason) {
      return name;
    }
  }
  return "terminal";
}

auto valid_scope(std::string_view scope) noexcept -> bool {
  return !scope.empty() && scope.size() <= 64 && std::ranges::all_of(scope, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
  });
}

auto negotiate(hello const& offered, std::span<std::uint32_t const> supported) -> std::optional<std::uint32_t> {
  auto chosen = std::optional<std::uint32_t>{};
  for (auto const version : offered.protocols_) {
    if (std::ranges::contains(supported, version) && (!chosen || version > *chosen)) {
      chosen = version;
    }
  }
  return chosen;
}

// ---------------------------------------------------------------------------
// messages

auto encode(client_message const& message) -> std::expected<std::string, error> {
  auto out    = json::writer{};
  auto failed = std::optional<error>{};
  out.begin_object();
  std::visit(client_encoder{.out_ = out, .failed_ = failed}, message);
  out.end_object();
  return finish(out, failed);
}

auto encode(server_message const& message) -> std::expected<std::string, error> {
  auto out    = json::writer{};
  auto failed = std::optional<error>{};
  out.begin_object();
  std::visit(server_encoder{.out_ = out, .failed_ = failed}, message);
  out.end_object();
  return finish(out, failed);
}

auto parse_client_message(std::string_view body) -> std::expected<client_message, error> {
  auto frame = parse_frame(body);
  if (!frame) {
    return std::unexpected(frame.error());
  }
  auto const root = frame->document_.root();
  if (frame->type_ == "hello") {
    auto protocols = read_versions(root, "protocols");
    auto client    = read_or<std::string>(root, "client", {});
    auto scope     = read_or<std::string>(root, "scope", "default");
    if (!protocols || !client || !scope) {
      return std::unexpected(!protocols ? protocols.error() : !client ? client.error() : scope.error());
    }
    if (!valid_scope(*scope)) {
      return std::unexpected(malformed(std::format("scope \"{}\" is not 1 to 64 of a-z, 0-9, '.', '_' and '-'", *scope)));
    }
    return hello{.protocols_ = std::move(*protocols), .client_ = std::move(*client), .scope_ = std::move(*scope)};
  }
  if (frame->type_ == "request") {
    auto id   = read<std::uint64_t>(root, "id");
    auto op   = read<std::string>(root, "op");
    auto args = root.at_key("args") ? read_json(root, "args", true) : std::expected<std::string, error>{"{}"};
    if (!id || !op || !args) {
      return std::unexpected(!id ? id.error() : !op ? op.error() : args.error());
    }
    return request{.id_ = *id, .op_ = std::move(*op), .args_json_ = std::move(*args)};
  }
  if (frame->type_ == "cancel") {
    auto id = read<std::uint64_t>(root, "id");
    if (!id) {
      return std::unexpected(id.error());
    }
    return cancel{.id_ = *id};
  }
  return std::unexpected(unexpected_type(frame->type_));
}

auto parse_server_message(std::string_view body) -> std::expected<server_message, error> {
  auto frame = parse_frame(body);
  if (!frame) {
    return std::unexpected(frame.error());
  }
  auto const root = frame->document_.root();
  if (frame->type_ == "welcome") {
    auto protocol  = read<std::uint64_t>(root, "protocol");
    auto engine    = read_or<std::string>(root, "engine", {});
    auto principal = read<std::string>(root, "principal");
    auto ops       = field(root, "ops").and_then([](json::value value) {
      return value.get_array().transform_error([](json::error const&) { return malformed("field \"ops\" is not an array"); });
    });
    if (!protocol || !engine || !principal || !ops) {
      return std::unexpected(!protocol    ? protocol.error()
                             : !engine    ? engine.error()
                             : !principal ? principal.error()
                                          : ops.error());
    }
    auto result = welcome{.protocol_  = static_cast<std::uint32_t>(*protocol),
                          .engine_    = std::move(*engine),
                          .principal_ = std::move(*principal),
                          .ops_       = {},
                          .limits_    = {},
                          .server_    = {},
                          .contracts_ = {},
                          .schema_    = 0};
    for (auto const op : *ops) {
      auto name = op.get<std::string>();
      if (!name) {
        return std::unexpected(malformed("field \"ops\" holds a value that isn't a string"));
      }
      result.ops_.push_back(std::move(*name));
    }
    if (auto limits = root.at_key("limits")) {
      auto frame_bytes = read_or<std::uint64_t>(*limits, "max_frame_bytes", default_max_frame_bytes);
      auto in_flight   = read_or<std::uint64_t>(*limits, "max_in_flight", result.limits_.max_in_flight_);
      if (!frame_bytes || !in_flight) {
        return std::unexpected(!frame_bytes ? frame_bytes.error() : in_flight.error());
      }
      result.limits_ = {.max_frame_bytes_ = *frame_bytes, .max_in_flight_ = *in_flight};
    }
    auto server    = read_or<std::string>(root, "server", {});
    auto contracts = read_or<std::string>(root, "contracts", {});
    if (!server || !contracts) {
      return std::unexpected(!server ? server.error() : contracts.error());
    }
    result.server_    = std::move(*server);
    result.contracts_ = std::move(*contracts);
    auto schema       = read_or<std::uint64_t>(root, "schema", 0);
    if (!schema) {
      return std::unexpected(schema.error());
    }
    result.schema_ = *schema;
    return result;
  }
  if (frame->type_ == "response") {
    auto id = read<std::uint64_t>(root, "id");
    if (!id) {
      return std::unexpected(id.error());
    }
    if (auto failed = root.at_key("error")) {
      auto value = read_failure(*failed);
      if (!value) {
        return std::unexpected(value.error());
      }
      return response{.id_ = *id, .outcome_ = std::unexpected(std::move(*value))};
    }
    auto result = read_json(root, "result", false);
    if (!result) {
      return std::unexpected(result.error());
    }
    return response{.id_ = *id, .outcome_ = std::move(*result)};
  }
  if (frame->type_ == "event") {
    auto id   = read<std::uint64_t>(root, "id");
    auto data = read_json(root, "data", false);
    if (!id || !data) {
      return std::unexpected(!id ? id.error() : data.error());
    }
    return event{.id_ = *id, .data_json_ = std::move(*data)};
  }
  if (frame->type_ == "end") {
    auto id     = read<std::uint64_t>(root, "id");
    auto reason = read<std::string>(root, "reason");
    auto cursor = read_or<std::uint64_t>(root, "cursor", 0);
    if (!id || !reason || !cursor) {
      return std::unexpected(!id ? id.error() : !reason ? reason.error() : cursor.error());
    }
    auto const known = std::ranges::find(end_reason_names, *reason, &std::pair<end_reason, std::string_view>::second);
    if (known == end_reason_names.end()) {
      return std::unexpected(malformed(std::format("unknown end reason \"{}\"", *reason)));
    }
    return stream_end{.id_ = *id, .reason_ = known->first, .cursor_ = *cursor};
  }
  if (frame->type_ == "error") {
    auto value = read_failure(root);
    if (!value) {
      return std::unexpected(value.error());
    }
    auto result = connection_error{.failure_ = std::move(*value), .supported_ = {}};
    if (root.at_key("supported")) {
      auto supported = read_versions(root, "supported");
      if (!supported) {
        return std::unexpected(supported.error());
      }
      result.supported_ = std::move(*supported);
    }
    return result;
  }
  return std::unexpected(unexpected_type(frame->type_));
}

} // namespace centurion::engine::wire
