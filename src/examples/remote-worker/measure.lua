-- Measure a text. Input: {"text": "...", "pause_ms": 0}.
--
-- `example.measure@1` isn't compiled into any engine binary: a remote worker
-- process serves it over the daemon's socket.
workflow.complete(workflow.activity("measure", "example.measure@1", workflow.input()))
