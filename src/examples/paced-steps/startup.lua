-- Run startup steps one gap apart, then publish at a fixed time after the
-- start. Input: {"steps": [...], "gap_ms": N, "publish_after_ms": N}.
--
-- Each wait is a durable timer (ADR-0021, lua-5.5-v8): the run sleeps as
-- `waiting_timer` with no worker or lease, survives a restart, and each sleep
-- returns the time it fired, which replay reproduces exactly.
local job = json.decode(workflow.input())

-- A zero sleep is the deterministic clock: the time this run started pacing.
local started = workflow.sleep("start", 0)

local done = {}
for index, step in ipairs(job.steps) do
  if index > 1 then
    workflow.sleep("gap:" .. step, job.gap_ms)
  end
  local out = json.decode(workflow.activity("step:" .. step, "example.step@1", json.encode({ step = step })))
  done[#done + 1] = out.step
end

-- An absolute time computed from a recorded one: already past, it fires at the next pass.
local publish_at = started + job.publish_after_ms
local published = workflow.sleep_until("publish", publish_at)

workflow.complete(json.encode({ steps = done, published_on_time = published >= publish_at }))
