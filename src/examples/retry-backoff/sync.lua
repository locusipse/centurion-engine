-- Sync a source: fetch it, retrying a flaky service with backoff, then mirror
-- it within a deadline. Input: {"source": "...", "flaky": N, "slow": false}.
--
-- Each call's options are frozen with its command (ADR-0020, lua-5.5-v7):
-- the handler says whether a failure is transient, and the call says how
-- often and how fast to try again, and how long the whole step may take.
local job = json.decode(workflow.input())

local body, err = workflow.try_activity("fetch", "example.fetch@1",
  json.encode({ source = job.source, flaky = job.flaky }), {
    retry = { max_attempts = 4, initial_ms = 50, backoff = 2, max_ms = 1000, non_retryable = { "not_found" } },
  })
if not body then
  workflow.fail(json.encode({ code = "fetch_failed", cause = json.decode(err).code }))
end
local fetched = json.decode(body)

-- A mirror that doesn't finish in a second is skipped, not waited on.
local mirrored, mirror_err = workflow.try_activity("mirror", "example.mirror@1",
  json.encode({ bytes = fetched.bytes, slow = job.slow }), { timeout_ms = 1000 })

workflow.complete(json.encode({
  bytes = fetched.bytes,
  attempts = fetched.attempt,
  mirrored = mirrored ~= nil,
  mirror_error = mirror_err and json.decode(mirror_err).code or nil,
}))
