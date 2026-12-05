-- Debounce bursts of "photos.added" signals into one scan per burst.
-- Input: {"bursts": N, "quiet_ms": N}.
--
-- Each receive is a durable command (ADR-0022, lua-5.5-v9): signals queue in
-- the run's inbox outside its history, a receive takes the oldest, and a run
-- with nothing to take waits as `waiting_signal` with no worker or lease.
local job = json.decode(workflow.input())

local scans = {}
for burst = 1, job.bursts do
  -- Wait as long as it takes for the burst's first photo.
  local photos = { json.decode(workflow.receive("first:" .. burst, "photos.added")).photo }

  -- Then keep taking photos until the inbox stays quiet for quiet_ms: a
  -- receive with a timeout returns nil when nothing came in time.
  local index = 1
  while true do
    local more = workflow.receive("more:" .. burst .. ":" .. index, "photos.added", { timeout_ms = job.quiet_ms })
    if more == nil then
      break
    end
    photos[#photos + 1] = json.decode(more).photo
    index = index + 1
  end

  local out = json.decode(workflow.activity("scan:" .. burst, "example.scan@1",
    json.encode({ burst = burst, photos = photos })))
  scans[#scans + 1] = out.scanned
end

workflow.complete(json.encode({ scans = scans }))
