/// @file
/// @brief The remote worker (ADR-0014, ADR-0028): `worker.register`, then claims, heartbeats, evidence and outcomes.
module centurion.engine.client;

import std;
import centurion.engine.json;
import centurion.engine.wire;

namespace centurion::engine::client {

namespace {

// How much longer than a claim's wait a client waits for its answer.
constexpr auto claim_slack = std::chrono::seconds{10};

auto invalid_json(std::string_view what) -> error {
  return error{error_code::invalid, std::format("{} is not JSON", what)};
}

auto malformed(std::string_view op) -> error {
  return error{error_code::protocol, std::format("the daemon's {} result is malformed", op)};
}

auto write_fence(json::writer& out, fence const& held) -> void {
  out.key("activity_id").value(held.activity_id_);
  out.key("attempt_id").value(held.attempt_id_);
  out.key("lease_generation").value(held.lease_generation_);
}

// Writes @p text, which must be JSON, as a value.
auto write_json(json::writer& out, std::string_view text, std::string_view what) -> std::expected<void, error> {
  auto document = json::document::parse(text);
  if (!document) {
    return std::unexpected(invalid_json(what));
  }
  out.value(document->root());
  return {};
}

auto finish(json::writer& out) -> std::expected<std::string, error> {
  auto text = out.finish();
  if (!text) {
    return std::unexpected(error{error_code::invalid, "cannot encode the request"});
  }
  return std::move(*text);
}

auto text_of(json::value const& object, std::string_view key) -> std::optional<std::string> {
  auto found = object.at_key(key).and_then([](json::value value) { return value.get<std::string>(); });
  return found ? std::optional{std::move(*found)} : std::nullopt;
}

auto json_of(json::value const& object, std::string_view key) -> std::optional<std::string> {
  auto found = object.at_key(key).and_then([](json::value value) { return json::minify(value); });
  return found ? std::optional{std::move(*found)} : std::nullopt;
}

// `{"repeated": bool}`, the answer to evidence and outcomes.
auto repeated(std::expected<std::string, error> answer, std::string_view op) -> std::expected<bool, error> {
  if (!answer) {
    return std::unexpected(std::move(answer.error()));
  }
  auto document = json::document::parse(*answer);
  auto flag     = document ? document->at_key("repeated").and_then([](json::value value) { return value.get<bool>(); })
                           : std::expected<bool, json::error>{std::unexpected(document.error())};
  if (!flag) {
    return std::unexpected(malformed(op));
  }
  return *flag;
}

auto parse_attempt(json::value const& item) -> std::optional<attempt> {
  auto activity   = text_of(item, "activity_id");
  auto attempt_id = text_of(item, "attempt_id");
  auto generation = item.at_key("lease_generation").and_then([](json::value value) { return value.get<std::uint64_t>(); });
  auto contract   = text_of(item, "contract");
  auto run        = text_of(item, "run_id");
  auto number     = item.at_key("attempt").and_then([](json::value value) { return value.get<std::uint64_t>(); });
  auto input      = json_of(item, "input");
  auto records    = item.at_key("evidence").and_then([](json::value value) { return value.get_array(); });
  if (!activity || !attempt_id || !generation || !contract || !run || !number || !input || !records) {
    return std::nullopt;
  }
  auto claimed = attempt{
      .fence_ =
          fence{.activity_id_ = std::move(*activity), .attempt_id_ = std::move(*attempt_id), .lease_generation_ = *generation},
      .contract_   = std::move(*contract),
      .run_id_     = std::move(*run),
      .number_     = *number,
      .input_json_ = std::move(*input),
      .evidence_   = {}};
  for (auto const record : *records) {
    auto by       = text_of(record, "attempt_id");
    auto kind     = text_of(record, "kind");
    auto key      = text_of(record, "operation_key");
    auto content  = json_of(record, "content");
    auto terminal = record.at_key("terminal").and_then([](json::value value) { return value.get<bool>(); });
    if (!by || !kind || !key || !content || !terminal) {
      return std::nullopt;
    }
    claimed.evidence_.push_back(evidence_record{.attempt_id_    = std::move(*by),
                                                .kind_          = std::move(*kind),
                                                .operation_key_ = std::move(*key),
                                                .content_json_  = std::move(*content),
                                                .terminal_      = *terminal});
  }
  return claimed;
}

} // namespace

worker::worker(connection opened, std::chrono::milliseconds lease) noexcept : _connection(std::move(opened)), _lease(lease) {
}

auto worker::open(std::filesystem::path const& socket, std::string_view name, std::vector<std::string> const& contracts,
                  connect_options const& options) -> std::expected<worker, error> {
  auto opened = connection::open(socket, options);
  if (!opened) {
    return std::unexpected(std::move(opened.error()));
  }
  auto args = json::writer{};
  args.begin_object().key("worker").value(name).key("contracts").begin_array();
  for (auto const& contract : contracts) {
    args.value(contract);
  }
  args.end_array().end_object();
  auto request = finish(args);
  if (!request) {
    return std::unexpected(std::move(request.error()));
  }
  auto answer = opened->call("worker.register", *request);
  if (!answer) {
    return std::unexpected(std::move(answer.error()));
  }
  auto document = json::document::parse(*answer);
  auto lease    = document ? document->at_key("lease_ms").and_then([](json::value value) { return value.get<std::uint64_t>(); })
                           : std::expected<std::uint64_t, json::error>{std::unexpected(document.error())};
  if (!lease) {
    return std::unexpected(malformed("worker.register"));
  }
  return worker{std::move(*opened), std::chrono::milliseconds{static_cast<std::chrono::milliseconds::rep>(*lease)}};
}

auto worker::lease() const noexcept -> std::chrono::milliseconds {
  return _lease;
}

auto worker::claim(std::size_t max, std::chrono::milliseconds wait) -> std::expected<std::vector<attempt>, error> {
  auto args = json::writer{};
  args.begin_object()
      .key("max")
      .value(static_cast<std::uint64_t>(max))
      .key("wait_ms")
      .value(static_cast<std::uint64_t>(std::max<std::chrono::milliseconds::rep>(wait.count(), 0)))
      .end_object();
  auto request = finish(args);
  if (!request) {
    return std::unexpected(std::move(request.error()));
  }
  auto answer = _connection.call("activity.claim", *request, wait + claim_slack);
  if (!answer) {
    return std::unexpected(std::move(answer.error()));
  }
  auto document = json::document::parse(*answer);
  auto items    = document ? document->at_key("attempts").and_then([](json::value value) { return value.get_array(); })
                           : std::expected<json::array, json::error>{std::unexpected(document.error())};
  if (!items) {
    return std::unexpected(malformed("activity.claim"));
  }
  auto claimed = std::vector<attempt>{};
  for (auto const item : *items) {
    auto one = parse_attempt(item);
    if (!one) {
      return std::unexpected(malformed("activity.claim"));
    }
    claimed.push_back(std::move(*one));
  }
  return claimed;
}

auto worker::heartbeat(fence const& held) -> std::expected<bool, error> {
  auto args = json::writer{};
  args.begin_object();
  write_fence(args, held);
  args.end_object();
  auto request = finish(args);
  if (!request) {
    return std::unexpected(std::move(request.error()));
  }
  auto answer = _connection.call("activity.heartbeat", *request);
  if (!answer) {
    return std::unexpected(std::move(answer.error()));
  }
  auto document = json::document::parse(*answer);
  auto stop     = document ? document->at_key("stop").and_then([](json::value value) { return value.get<bool>(); })
                           : std::expected<bool, json::error>{std::unexpected(document.error())};
  if (!stop) {
    return std::unexpected(malformed("activity.heartbeat"));
  }
  return *stop;
}

auto worker::publish(fence const& held, std::string_view kind, std::string_view operation_key, std::string_view content_json,
                     bool terminal) -> std::expected<bool, error> {
  auto args = json::writer{};
  args.begin_object().key("fence").begin_object();
  write_fence(args, held);
  args.end_object().key("kind").value(kind).key("operation_key").value(operation_key).key("content");
  if (auto written = write_json(args, content_json, "the content"); !written) {
    return std::unexpected(std::move(written.error()));
  }
  args.key("terminal").value(terminal).end_object();
  auto request = finish(args);
  if (!request) {
    return std::unexpected(std::move(request.error()));
  }
  return repeated(_connection.call("activity.evidence", *request), "activity.evidence");
}

auto worker::complete(fence const& held, std::string_view result_json) -> std::expected<bool, error> {
  auto args = json::writer{};
  args.begin_object().key("fence").begin_object();
  write_fence(args, held);
  args.end_object().key("result");
  if (auto written = write_json(args, result_json, "the result"); !written) {
    return std::unexpected(std::move(written.error()));
  }
  args.end_object();
  auto request = finish(args);
  if (!request) {
    return std::unexpected(std::move(request.error()));
  }
  return repeated(_connection.call("activity.complete", *request), "activity.complete");
}

auto worker::fail(fence const& held, failure const& why) -> std::expected<bool, error> {
  auto args = json::writer{};
  args.begin_object().key("fence").begin_object();
  write_fence(args, held);
  args.end_object();
  args.key("error_class").value(why.error_class_).key("message").value(why.message_).key("retryable").value(why.retryable_);
  if (why.error_json_) {
    args.key("error");
    if (auto written = write_json(args, *why.error_json_, "the error"); !written) {
      return std::unexpected(std::move(written.error()));
    }
  }
  args.end_object();
  auto request = finish(args);
  if (!request) {
    return std::unexpected(std::move(request.error()));
  }
  return repeated(_connection.call("activity.fail", *request), "activity.fail");
}

} // namespace centurion::engine::client
