-- Process a long list of items in chunks. Input: {"chunks": 5}.
--
-- The loop over chunks lives in ONE activity, not in this script. A script
-- loop of one activity per item would record every item in the run's history
-- and replay all of it on every evaluation, and a run admits at most 65,536
-- activity attempts. The activity checkpoints after each chunk instead, so a
-- new attempt after a crash resumes from the last checkpoint.
local input = json.decode(workflow.input())
local done = json.decode(workflow.activity("process", "example.process_chunks@1",
  json.encode({ chunks = input.chunks })))
workflow.complete(json.encode(done))
