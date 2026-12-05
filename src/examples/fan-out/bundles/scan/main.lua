-- Scans a source: one `gallery` child per gallery, at most `concurrency` at once, then a detached `warmup` run
-- for the images found. The group is one durable command: this script waits on it as it would on an activity.
local spec = json.decode(workflow.input())

local items = {}
for i, name in ipairs(spec.galleries) do
  items[i] = { key = name, input = json.encode({ name = name }) }
end

local outcome = workflow.children("galleries", {
  workflow = "gallery",
  items = items,
  concurrency = spec.concurrency,
  on_failure = spec.on_failure,
})

-- The outcome counts; each result is read on demand, so a large fan-out never holds them all at once.
local images = 0
for _, item in ipairs(items) do
  local status, body = workflow.child_result("galleries", item.key)
  if status == "completed" then
    images = images + json.decode(body).images
  end
end

local failed = {}
for i, failure in ipairs(outcome.failures) do
  failed[i] = failure.key
end

-- Start and forget: the warm-up runs on its own, and this run doesn't wait for it.
local warmup = workflow.start("warmup", "warmup", json.encode({ images = images }))

return workflow.complete(json.encode({
  succeeded = outcome.succeeded,
  failed = table.concat(failed, ","),
  skipped = outcome.skipped,
  images = images,
  warmup_run = warmup,
}))
