// swift-caller: a Swift app's two roles against the engine daemon.
//
//   swift-caller worker <socket>                 serve example.caption@1 until SIGINT or SIGTERM
//   swift-caller start <socket> <scope> <script> <input-json>
//                                                start the script as a run, follow it to its end, print its result
import CenturionClient
import Foundation

nonisolated(unsafe) var stopRequested = false

func fail(_ message: String, code: Int32 = 1) -> Never {
    FileHandle.standardError.write(Data("error: \(message)\n".utf8))
    exit(code)
}

/// A caption from a photo's name and tags: what a Swift app would compute with Vision or Core ML.
func caption(for input: Any) -> String? {
    guard let object = input as? JSONObject, let photo = object["photo"] as? String else { return nil }
    let tags = object["tags"] as? [String] ?? []
    let name = (photo as NSString).deletingPathExtension
    return tags.isEmpty ? name : "\(name): \(tags.joined(separator: ", "))"
}

func serve(socket: String) throws {
    signal(SIGINT) { _ in stopRequested = true }
    signal(SIGTERM) { _ in stopRequested = true }
    let worker = try Worker(socket: socket, name: "swift-caller", contracts: ["example.caption@1"])
    while !stopRequested {
        for attempt in try worker.claim(wait: 0.5) {
            do {
                guard let text = caption(for: attempt.input) else {
                    try worker.fail(attempt.fence, errorClass: "invalid_input", message: "the input names no photo")
                    continue
                }
                try worker.publish(attempt.fence, kind: "intent", key: "caption", content: ["photo": text])
                if try worker.heartbeat(attempt.fence) {
                    continue // run control stopped it
                }
                try worker.complete(attempt.fence, result: ["caption": text, "captioned_by": "swift"])
            } catch let error as ClientError where error.code == .fenced {
                continue // the attempt isn't this worker's any more
            }
        }
    }
}

func start(socket: String, scope: String, script: String, input: String) throws {
    guard let source = try? String(contentsOfFile: script, encoding: .utf8) else { fail("cannot read \(script)", code: 2) }
    guard let inputJSON = try? JSONSerialization.jsonObject(with: Data(input.utf8)) else {
        fail("the input is not JSON", code: 2)
    }
    let connection = try Connection(socket: socket, scope: scope)
    let started = try connection.call("run.start_script", [
        "name": "caption", "source": source, "engine_version": "lua-5.5-v5", "input": inputJSON,
        "request_key": UUID().uuidString,
    ])
    guard let run = started["run"] as? JSONObject, let runID = run["id"] as? String else {
        fail("run.start_script answered without a run")
    }
    var types: [String] = []
    let ended = try connection.follow(runID: runID) { event in types.append(event["type"] as? String ?? "") }
    let shown = try connection.call("run.get", ["run_id": runID])
    guard let settled = shown["run"] as? JSONObject else { fail("run.get answered without a run") }
    let summary: JSONObject = [
        "id": runID, "status": settled["status"] ?? "", "result": settled["result"] ?? NSNull(),
        "events": types.count, "end": ended.reason,
    ]
    let output = try JSONSerialization.data(withJSONObject: summary, options: [.sortedKeys])
    print(String(decoding: output, as: UTF8.self))
}

let arguments = CommandLine.arguments
do {
    switch (arguments.count, arguments.count > 1 ? arguments[1] : "") {
    case (3, "worker"):
        do {
            try serve(socket: arguments[2])
        } catch let error as ClientError where error.code == .unavailable || error.code == .closed {
            FileHandle.standardError.write(Data("the daemon stopped\n".utf8)) // what it held, it retries
        }
    case (6, "start"):
        try start(socket: arguments[2], scope: arguments[3], script: arguments[4], input: arguments[5])
    default:
        fail("usage: swift-caller worker <socket> | start <socket> <scope> <script> <input-json>", code: 2)
    }
} catch {
    fail("\(error)")
}
