-- Run a number of slow steps, one after another. Input: {"steps": 6}.
--
-- Nothing here knows about pausing or cancelling: the engine stops
-- admitting new steps while the run is paused, and fences the step in
-- flight when it is cancelled.
local input = json.decode(workflow.input())
for step = 1, input.steps do
  workflow.activity("step-" .. step, "example.step@1", json.encode({ step = step }))
end
workflow.complete(json.encode({ steps = input.steps }))
