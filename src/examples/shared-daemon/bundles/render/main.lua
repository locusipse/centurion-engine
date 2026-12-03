-- Render one image. Input: {"image": "sunset"}.
--
-- Callers start this bundle from their own processes, with the stock
-- `centurion-workflow` binary, which doesn't serve `example.render@1`. The
-- daemon does: it picks the run up from the shared database and runs it.
local input = json.decode(workflow.input())
local rendered = json.decode(workflow.activity("render", "example.render@1", json.encode({ image = input.image })))
workflow.complete(json.encode(rendered))
