/// @file
/// @brief Implements the `fan-out` example's installation and start.
module centurion.engine.example.fan_out.scan;

import std;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::example::fan_out {

auto install(runtime::runtime& host) -> std::expected<void, runtime::error> {
  auto installed = runtime::install_bundles(
      host.bundles(), std::filesystem::path{EXAMPLE_DIR} / "bundles", [&host] { return host.new_identifier(); },
      runtime::utc_now());
  if (!installed) {
    return std::unexpected(installed.error());
  }
  return {};
}

auto start_scan(runtime::runtime& host, std::vector<std::string> const& galleries, int concurrency, std::string_view on_failure)
    -> std::expected<store::workflow_run, runtime::error> {
  json::writer input;
  input.begin_object();
  input.key("galleries").begin_array();
  for (auto const& gallery : galleries) {
    input.value(gallery);
  }
  input.end_array();
  input.key("concurrency").value(std::int64_t{concurrency});
  input.key("on_failure").value(on_failure);
  input.end_object();
  auto text = input.finish();
  if (!text) {
    return std::unexpected(runtime::error(runtime::error_code::invalid, "the scan input cannot be written"));
  }
  return runtime::start_bundle_run(
      host, runtime::bundle_start{
                .name_ = "scan", .input_json_ = std::move(*text), .principal_ = "local", .request_key_ = host.new_identifier()});
}

} // namespace centurion::engine::example::fan_out
