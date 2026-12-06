/// @file
/// @brief Remote workers (ADR-0014, ADR-0028): the `--remote-contracts` file, and each contract registered as a proxy
/// extension whose handler waits on the hub for a worker's answer.
module centurion.engine.transport;

import std;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.store;
import :hub;

namespace centurion::engine::transport {

namespace {

auto invalid_file(std::filesystem::path const& file, std::string message) -> error {
  return error{error_code::invalid, std::format("{}: {}", file.string(), std::move(message))};
}

auto parse_effect(std::string_view name) -> std::optional<store::activity_effect> {
  for (auto const effect :
       {store::activity_effect::pure, store::activity_effect::idempotent, store::activity_effect::reconcilable,
        store::activity_effect::at_most_once, store::activity_effect::unsafe}) {
    if (store::activity_effect_name(effect) == name) {
      return effect;
    }
  }
  return std::nullopt;
}

// The proxy for one remote contract: hands each attempt to the hub and waits for a worker's answer (ADR-0028).
class proxy final : public extension::activity_handler {
  std::shared_ptr<detail::hub> _hub;
  std::string                  _contract;

public:
  proxy(std::shared_ptr<detail::hub> hub, std::string contract) : _hub(std::move(hub)), _contract(std::move(contract)) {
  }

  auto execute(async::task_scope&, activity::activity_context context) -> async::task<activity::execution_result> override {
    auto const cancellation = context.cancellation_;
    auto const offered      = _hub->offer(_contract, std::move(context));
    // Run control (pause, cancel) wakes the wait, and the hub stops the attempt.
    auto const on_stop = std::stop_callback{cancellation, [offered] { offered->wake(); }};
    while (true) {
      auto const token = offered->arm();
      auto       next  = _hub->step(offered, cancellation.stop_requested());
      if (next.outcome_) {
        co_return std::move(*next.outcome_);
      }
      co_await async::sleep_for(std::chrono::duration_cast<std::chrono::milliseconds>(next.wait_) + std::chrono::milliseconds{1},
                                token);
    }
  }
};

} // namespace

auto read_remote_contracts(std::filesystem::path const& file)
    -> std::expected<std::vector<extension::activity_descriptor>, error> {
  auto stream = std::ifstream{file, std::ios::binary};
  if (!stream) {
    return std::unexpected(invalid_file(file, "cannot read the remote contracts file"));
  }
  auto const source   = std::string{std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
  auto       document = json::document::parse(source);
  if (!document) {
    return std::unexpected(invalid_file(file, "not JSON"));
  }
  auto const version = document->at_key("schema_version").and_then([](json::value found) { return found.get<std::uint64_t>(); });
  if (!version || *version != 1) {
    return std::unexpected(invalid_file(file, "schema_version must be 1"));
  }
  auto const list = document->at_key("contracts").and_then([](json::value found) { return found.get_array(); });
  if (!list) {
    return std::unexpected(invalid_file(file, "contracts must be an array"));
  }
  auto contracts = std::vector<extension::activity_descriptor>{};
  auto index     = std::size_t{0};
  for (auto const entry : *list) {
    auto const where = [&](std::string_view what) { return invalid_file(file, std::format("contracts[{}]: {}", index, what)); };
    auto const text  = [&](std::string_view key) -> std::optional<std::string> {
      auto found = entry.at_key(key).and_then([](json::value value) { return value.get<std::string>(); });
      return found && !found->empty() ? std::optional{*found} : std::nullopt;
    };
    auto const known   = std::array<std::string_view, 10>{"namespace",
                                                          "name",
                                                          "version",
                                                          "input_schema_digest",
                                                          "result_schema_digest",
                                                          "result_nullable",
                                                          "effect",
                                                          "max_concurrent_attempts",
                                                          "capabilities",
                                                          "intent_before_effect"};
    auto       members = entry.get_object();
    if (!members) {
      return std::unexpected(where("not an object"));
    }
    for (auto const& member : *members) {
      if (!std::ranges::contains(known, member.key_)) {
        return std::unexpected(where(std::format("unknown field \"{}\"", member.key_)));
      }
    }
    auto descriptor = extension::activity_descriptor{};
    auto space      = text("namespace");
    auto name       = text("name");
    auto input      = text("input_schema_digest");
    auto result     = text("result_schema_digest");
    auto effect     = text("effect").and_then(parse_effect);
    auto contract   = entry.at_key("version").and_then([](json::value value) { return value.get<std::uint64_t>(); });
    if (!space || !name || !input || !result) {
      return std::unexpected(where("namespace, name, input_schema_digest and result_schema_digest are non-empty strings"));
    }
    auto const digest = [](std::string const& text) {
      return text.size() == 64 &&
             std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
    };
    if (!digest(*input) || !digest(*result)) {
      return std::unexpected(where("a schema digest is a SHA-256, 64 lowercase hexadecimal digits"));
    }
    if (!contract || *contract == 0 || *contract > std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(where("version is a positive integer"));
    }
    if (!effect) {
      return std::unexpected(where("effect is pure, idempotent, reconcilable, at_most_once or unsafe"));
    }
    descriptor.namespace_            = std::move(*space);
    descriptor.name_                 = std::move(*name);
    descriptor.contract_version_     = static_cast<std::uint32_t>(*contract);
    descriptor.input_schema_digest_  = std::move(*input);
    descriptor.result_schema_digest_ = std::move(*result);
    descriptor.effect_               = *effect;
    if (auto nullable = entry.at_key("result_nullable")) {
      auto flag = nullable->get<bool>();
      if (!flag) {
        return std::unexpected(where("result_nullable is a boolean"));
      }
      descriptor.result_nullable_ = *flag;
    }
    if (auto gated = entry.at_key("intent_before_effect")) {
      auto flag = gated->get<bool>();
      if (!flag) {
        return std::unexpected(where("intent_before_effect is a boolean"));
      }
      descriptor.intent_before_effect_ = *flag;
    }
    if (auto limit = entry.at_key("max_concurrent_attempts")) {
      auto count = limit->get<std::uint64_t>();
      if (!count || *count == 0) {
        return std::unexpected(where("max_concurrent_attempts is a positive integer"));
      }
      descriptor.max_concurrent_attempts_ = static_cast<std::size_t>(*count);
    }
    if (auto granted = entry.at_key("capabilities")) {
      auto names = granted->get_array();
      if (!names) {
        return std::unexpected(where("capabilities is an array of strings"));
      }
      for (auto const named : *names) {
        auto one = named.get<std::string>();
        if (!one || !capability::valid_name(*one)) {
          return std::unexpected(
              where("capabilities is an array of capability names: 1 to 64 characters of a-z, 0-9, '_' and '.'"));
        }
        descriptor.required_capabilities_.push_back(std::move(*one));
      }
    }
    auto const qualified = descriptor.qualified_name();
    if (std::ranges::any_of(contracts, [&](auto const& seen) { return seen.qualified_name() == qualified; })) {
      return std::unexpected(where(std::format("{} is listed twice", qualified)));
    }
    contracts.push_back(std::move(descriptor));
    ++index;
  }
  return contracts;
}

worker_hub::worker_hub(std::shared_ptr<detail::hub> hub) noexcept : _hub(std::move(hub)) {
}

auto worker_hub::create(std::vector<extension::activity_descriptor> contracts, extension::registry& extensions,
                        async::executor& executor, std::chrono::milliseconds lease_duration) -> std::expected<worker_hub, error> {
  if (lease_duration <= std::chrono::milliseconds::zero()) {
    return std::unexpected(error{error_code::invalid, "the lease duration must be positive"});
  }
  auto hub = std::make_shared<detail::hub>(std::move(contracts), lease_duration);
  for (auto const& descriptor : hub->descriptors()) {
    auto const qualified = descriptor.qualified_name();
    auto       added     = extensions.register_extension(
        descriptor, [hub, qualified] { return std::make_unique<proxy>(hub, qualified); }, executor,
        [hub, qualified] { return hub->capacity(qualified); });
    if (!added) {
      return std::unexpected(
          error{error_code::invalid, std::format("remote contract {}: {}", qualified, added.error().message())});
    }
    // The file is the daemon's acceptance: it authorizes each contract for exactly what it requires. Whether a given
    // run may use one is the run's grants' business, checked at dispatch (ADR-0030 §5).
    if (auto granted = extensions.authorize(qualified, descriptor.required_capabilities_); !granted) {
      return std::unexpected(
          error{error_code::invalid, std::format("remote contract {}: {}", qualified, granted.error().message())});
    }
  }
  return worker_hub{std::move(hub)};
}

auto worker_hub::contracts() const -> std::vector<std::string> {
  auto names = std::vector<std::string>{};
  for (auto const& descriptor : _hub->descriptors()) {
    names.push_back(descriptor.qualified_name());
  }
  return names;
}

} // namespace centurion::engine::transport
