-- example.label@1, a Lua activity (ADR-0031): names a photo's albums, and stamps when it started and finished.
-- It touches the world only through the run's capabilities: `clock.now` and `kv.get`.
local format = require("format")

-- A finished call is reused on a retry, so this keeps the time of the first attempt.
local started = capability.call("clock.now", {})

local names = {}
for _, album in ipairs(input.albums) do
  local found = capability.call("kv.get", { key = "album:" .. album })
  names[#names + 1] = found.value
end

-- `fresh` calls the clock again on a retry: the time this attempt finished.
local finished = capability.call("clock.now", {}, { fresh = true })

return { photo = input.photo, label = format.join(names), started_ms = started.ms, finished_ms = finished.ms }
