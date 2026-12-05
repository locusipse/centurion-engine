/// @file
/// @brief The inventory and the booking activities.
module;

module centurion.engine.example.compensation.booking;

import std;
import centurion.engine.activity;
import centurion.engine.example.support;
import centurion.engine.json;
import centurion.engine.store;

namespace centurion::engine::example::compensation {
namespace {

auto json_result(json::writer& writer) -> activity::execution_result {
  auto out = writer.finish();
  return out ? support::succeeded(std::move(*out)) : support::failed("internal", std::string(out.error().message()));
}

} // namespace

auto inventory::take(std::string hold) -> void {
  auto const lock = std::scoped_lock{_mutex};
  _holds.insert(std::move(hold));
}

auto inventory::release(std::string const& hold) -> void {
  auto const lock = std::scoped_lock{_mutex};
  _holds.erase(hold);
}

auto inventory::holds() const -> std::vector<std::string> {
  auto const lock = std::scoped_lock{_mutex};
  return {_holds.begin(), _holds.end()};
}

auto activities(std::shared_ptr<inventory> stock) -> std::vector<support::function_activity> {
  auto hold = [stock](activity::activity_context const& context) {
    auto const item = support::member<std::string>(context.claim_.activity_.input_json_, "item");
    if (!item) {
      return support::failed("invalid_input", "the input needs an \"item\"");
    }
    auto name = std::format("hold-{}", *item);
    stock->take(name);
    auto writer = json::writer{};
    writer.begin_object().key("hold").value(name).end_object();
    return json_result(writer);
  };
  auto charge = [](activity::activity_context const& context) {
    auto const card   = support::member<std::string>(context.claim_.activity_.input_json_, "card").value_or("ok");
    auto       writer = json::writer{};
    if (card == "broken") {
      return support::failed("payment_unavailable", "the payment service did not answer");
    }
    if (card == "declined") {
      writer.begin_object().key("ok").value(false).key("reason").value("card declined").end_object();
    } else {
      writer.begin_object().key("ok").value(true).end_object();
    }
    return json_result(writer);
  };
  auto release = [stock](activity::activity_context const& context) {
    auto const name = support::member<std::string>(context.claim_.activity_.input_json_, "hold");
    if (!name) {
      return support::failed("invalid_input", "the input needs a \"hold\"");
    }
    stock->release(*name);
    return support::succeeded(R"({"released":true})");
  };
  // Holding and releasing are safe to repeat; a charge is not, so it says so.
  return {
      {.namespace_ = "example", .name_ = "hold", .effect_ = store::activity_effect::idempotent, .run_ = hold},
      {.namespace_ = "example", .name_ = "charge", .effect_ = store::activity_effect::at_most_once, .run_ = charge},
      {.namespace_ = "example", .name_ = "release", .effect_ = store::activity_effect::idempotent, .run_ = release},
  };
}

auto workflow_file() -> std::filesystem::path {
  return std::filesystem::path{EXAMPLE_DIR} / "book.lua";
}

auto workflow_file_v7() -> std::filesystem::path {
  return std::filesystem::path{EXAMPLE_DIR} / "book_v7.lua";
}

} // namespace centurion::engine::example::compensation
