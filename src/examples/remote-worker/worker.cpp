/// @file
/// @brief The remote worker's loop: claim, publish an intent, count word by word with a checkpoint and a heartbeat per
/// word, resume after an earlier attempt's last checkpoint, and complete.
module centurion.engine.example.remote_worker.worker;

import std;
import centurion.engine.client;
import centurion.engine.json;

namespace centurion::engine::example::remote_worker {

namespace {

// Claims wait at most this long, so a stop is noticed soon.
constexpr auto claim_wait = std::chrono::milliseconds{500};

auto pause_of(std::string_view input_json) -> std::chrono::milliseconds {
  auto document = json::document::parse(input_json);
  auto pause    = document ? document->at_key("pause_ms").and_then([](json::value found) { return found.get<std::uint64_t>(); })
                           : std::expected<std::uint64_t, json::error>{std::unexpected(document.error())};
  return std::chrono::milliseconds{static_cast<std::chrono::milliseconds::rep>(pause.value_or(0))};
}

// The most words an earlier attempt checkpointed: where this attempt resumes.
auto resume_point(std::vector<client::evidence_record> const& evidence) -> std::size_t {
  auto counted = std::size_t{0};
  for (auto const& record : evidence) {
    if (record.kind_ != "checkpoint") {
      continue;
    }
    auto document = json::document::parse(record.content_json_);
    if (!document) {
      continue;
    }
    if (auto words = document->at_key("counted").and_then([](json::value found) { return found.get<std::uint64_t>(); })) {
      counted = std::max(counted, static_cast<std::size_t>(*words));
    }
  }
  return counted;
}

// Runs one attempt. Returns false when the worker should stop.
auto measure(client::worker& worker, client::attempt const& claimed, std::atomic_bool const& stop, std::ostream& log) -> bool {
  auto const& held  = claimed.fence_;
  auto const  words = words_of(claimed.input_json_);
  if (!words) {
    auto failed = worker.fail(held, client::failure{.error_class_ = "invalid_input",
                                                    .message_     = "the input has no text",
                                                    .retryable_   = false,
                                                    .error_json_  = std::nullopt});
    return failed.has_value() || failed.error().code() == client::error_code::fenced;
  }
  // The intent commits before the work starts: it is what tells a later attempt that this one began.
  if (auto intended = worker.publish(held, "intent", "count", std::format(R"({{"words":{}}})", words->size())); !intended) {
    log << std::format("attempt {}: intent refused: {}\n", claimed.number_, intended.error().message());
    return intended.error().code() == client::error_code::fenced;
  }
  auto const from  = std::min(resume_point(claimed.evidence_), words->size());
  auto const pause = pause_of(claimed.input_json_);
  log << std::format("attempt {} of {}: counting {} words from word {}\n", claimed.number_, claimed.run_id_, words->size(), from);
  for (auto counted = from; counted < words->size(); ++counted) {
    if (stop.load()) {
      return false; // given up: the daemon retries it, and the retry resumes here
    }
    std::this_thread::sleep_for(pause);
    auto const beat = worker.heartbeat(held);
    if (!beat) {
      log << std::format("attempt {}: {}\n", claimed.number_, beat.error().message());
      return beat.error().code() == client::error_code::fenced; // lost it: carry on with the next claim
    }
    if (*beat) {
      log << std::format("attempt {}: stopped by run control\n", claimed.number_);
      return true;
    }
    auto const checkpoint = std::format(R"({{"counted":{}}})", counted + 1);
    if (auto saved = worker.publish(held, "checkpoint", std::format("count.{}", counted + 1), checkpoint); !saved) {
      log << std::format("attempt {}: checkpoint refused: {}\n", claimed.number_, saved.error().message());
      return saved.error().code() == client::error_code::fenced;
    }
  }
  auto const result = std::format(R"({{"words":{},"attempt":{},"resumed_from":{}}})", words->size(), claimed.number_, from);
  if (auto done = worker.complete(held, result); !done) {
    log << std::format("attempt {}: complete refused: {}\n", claimed.number_, done.error().message());
    return done.error().code() == client::error_code::fenced;
  }
  log << std::format("attempt {}: completed {}\n", claimed.number_, result);
  return true;
}

} // namespace

auto words_of(std::string_view input_json) -> std::optional<std::vector<std::string>> {
  auto document = json::document::parse(input_json);
  auto text     = document ? document->at_key("text").and_then([](json::value found) { return found.get<std::string>(); })
                           : std::expected<std::string, json::error>{std::unexpected(document.error())};
  if (!text) {
    return std::nullopt;
  }
  auto words = std::vector<std::string>{};
  for (auto const word : std::views::split(*text, ' ')) {
    if (!word.empty()) {
      words.emplace_back(word.begin(), word.end());
    }
  }
  return words;
}

auto serve(std::filesystem::path const& socket, std::atomic_bool const& stop, std::ostream& log) -> int {
  auto worker = client::worker::open(socket, "remote-worker", {std::string{contract}},
                                     client::connect_options{.scope_ = "worker", .client_ = "remote-worker"});
  if (!worker) {
    log << std::format("error: {}\n", worker.error().message());
    return 1;
  }
  log << std::format("serving {} on {}\n", contract, socket.string());
  while (!stop.load()) {
    auto claimed = worker->claim(1, claim_wait);
    if (!claimed) {
      log << std::format("error: {}\n", claimed.error().message());
      return 1;
    }
    for (auto const& attempt : *claimed) {
      if (!measure(*worker, attempt, stop, log)) {
        return 0;
      }
    }
  }
  return 0;
}

} // namespace centurion::engine::example::remote_worker
