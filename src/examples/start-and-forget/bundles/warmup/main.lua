-- Warm a gallery's thumbnails. Input: {"gallery": "..."}. Started by `ingest`,
-- which doesn't wait for it.
local input = json.decode(workflow.input())
local warmed = json.decode(workflow.activity("warm", "example.warm@1", json.encode({ gallery = input.gallery })))
workflow.complete(json.encode({ gallery = input.gallery, warmed = warmed.thumbnails }))
