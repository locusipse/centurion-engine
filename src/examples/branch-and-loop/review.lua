-- A draft-and-review loop. Input: {"topic": "...", "approve_at": 2, "max_rounds": 3}.
--
-- Each round asks for a draft, then a review, and branches on the verdict:
-- approved ends the loop, otherwise the reviewer's notes feed the next draft.
-- The loop is capped, so the run always ends.
--
-- Every activity needs a key that is unique within the run and the same on
-- every replay. Deriving it from the round number gives both.
local input = json.decode(workflow.input())
local max_rounds = input.max_rounds or 3

local round = 0
local draft, verdict
repeat
  round = round + 1
  draft = json.decode(workflow.activity("draft-" .. round, "example.draft@1",
    json.encode({ topic = input.topic, round = round, notes = verdict and verdict.notes })))
  verdict = json.decode(workflow.activity("review-" .. round, "example.review@1",
    json.encode({ text = draft.text, round = round, approve_at = input.approve_at })))
until verdict.approved or round >= max_rounds

if verdict.approved then
  workflow.complete(json.encode({ status = "approved", rounds = round, text = draft.text }))
else
  workflow.complete(json.encode({ status = "gave_up", rounds = round, notes = verdict.notes }))
end
