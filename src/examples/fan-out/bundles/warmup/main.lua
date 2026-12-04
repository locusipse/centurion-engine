-- Warms the thumbnails of a scan's images. A detached run: its own root, started by the scan, never waited on.
local input = json.decode(workflow.input())
return workflow.complete(json.encode({ thumbnails = input.images }))
