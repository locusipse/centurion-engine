-- Ingest a gallery, then start its thumbnail warm-up without waiting for it.
-- Input: {"gallery": "..."}.
--
-- The warm-up is its own run. `example.start_warmup@1` starts it with a
-- request key made from this run's id, so if the activity runs again the
-- same warm-up run comes back instead of a second one. This run completes as
-- soon as the warm-up has been started.
local input = json.decode(workflow.input())

local scanned = json.decode(workflow.activity("scan", "example.ingest@1", json.encode({ gallery = input.gallery })))
local started = json.decode(workflow.activity("start-warmup", "example.start_warmup@1",
  json.encode({ gallery = input.gallery })))

workflow.complete(json.encode({ gallery = input.gallery, images = scanned.images, warmup_run = started.run }))
