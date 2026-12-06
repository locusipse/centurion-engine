-- The workflow, on lua-5.5-v7: labels one photo with the Lua activity, retrying it if a call fails.
local photo = json.decode(workflow.input())
local labelled = workflow.activity("label", "example.label@1",
  json.encode({ photo = photo.id, albums = photo.albums }),
  { retry = { max_attempts = 3, initial_ms = 10, jitter = false } })
return workflow.complete(labelled)
