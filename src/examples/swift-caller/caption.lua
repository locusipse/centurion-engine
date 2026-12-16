-- Caption a photo. Input: {"photo": "IMG_0001.HEIC", "tags": ["beach"]}.
--
-- `example.caption@1` is served by a Swift worker process over the daemon's
-- socket, as a media library's Core ML work would be.
local input = json.decode(workflow.input())
local captioned = json.decode(workflow.activity("caption", "example.caption@1", json.encode(input)))
workflow.complete(json.encode({ photo = input.photo, caption = captioned.caption, by = captioned.captioned_by }))
