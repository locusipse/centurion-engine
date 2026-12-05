/// @file
/// @brief The scan activity and the photo sender.
module;

module centurion.engine.example.debounced_rescan.rescan;

import std;
import centurion.engine.activity;
import centurion.engine.example.support;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::example::debounced_rescan {

auto activities(std::shared_ptr<scan_log> log) -> std::vector<support::function_activity> {
  auto scan = [log](activity::activity_context const& context) {
    std::vector<int> photos;
    if (auto const input = json::document::parse(context.claim_.activity_.input_json_)) {
      if (auto const list = input->at_key("photos").and_then([](json::value const& field) { return field.get_array(); })) {
        for (auto const item : *list) {
          if (auto const photo = item.get<std::int64_t>())
            photos.push_back(static_cast<int>(*photo));
        }
      }
    }
    auto const scanned = photos.size();
    {
      std::scoped_lock lock(log->mutex_);
      log->scans_.push_back(std::move(photos));
    }
    return support::succeeded(std::format(R"({{"scanned":{}}})", scanned));
  };
  return {{.namespace_ = "example", .name_ = "scan", .effect_ = store::activity_effect::idempotent, .run_ = scan}};
}

auto send_photos(runtime::runtime& host, std::string_view run_id, std::span<int const> photos)
    -> std::expected<std::size_t, runtime::error> {
  std::size_t delivered = 0;
  for (auto const photo : photos) {
    auto sent = host.signal(runtime::signal_send{.run_id_       = std::string(run_id),
                                                 .name_         = "photos.added",
                                                 .payload_json_ = std::format(R"({{"photo":{}}})", photo),
                                                 .principal_    = "local",
                                                 .request_key_  = std::format("photo-{}", photo)});
    if (!sent)
      return std::unexpected(sent.error());
    delivered += sent->delivered_ ? 1U : 0U;
  }
  return delivered;
}

auto workflow_file() -> std::filesystem::path {
  return std::filesystem::path{EXAMPLE_DIR} / "rescan.lua";
}

} // namespace centurion::engine::example::debounced_rescan
