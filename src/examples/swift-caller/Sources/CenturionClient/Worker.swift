// A remote activity worker (docs/protocol.md, "Remote workers"; ADR-0014, ADR-0028).
import Foundation

/// The attempt a worker holds. Every call about the attempt carries it.
public struct Fence {
    public let activityID: String
    public let attemptID: String
    public let leaseGeneration: UInt64

    var json: JSONObject {
        ["activity_id": activityID, "attempt_id": attemptID, "lease_generation": leaseGeneration]
    }
}

/// A record an earlier attempt of the activity published.
public struct EvidenceRecord {
    public let attemptID: String
    public let kind: String
    public let operationKey: String
    public let content: Any
    public let terminal: Bool
}

/// One claimed attempt.
public struct Attempt {
    public let fence: Fence
    public let contract: String
    public let runID: String
    /// 1 for the first attempt, 2 for its first retry, and so on.
    public let number: UInt64
    public let input: Any
    /// What earlier attempts published, oldest first.
    public let evidence: [EvidenceRecord]
}

/// A connection registered to serve activity contracts. Calls go one at a time, so a worker heartbeats between steps
/// of its work, within every `lease`.
public final class Worker {
    private let connection: Connection
    /// How long the worker may go without a heartbeat before it loses an attempt.
    public let lease: TimeInterval

    /// Connects and registers for `contracts` (`worker.register`).
    public init(socket: String, name: String, contracts: [String], scope: String = "worker") throws {
        connection = try Connection(socket: socket, scope: scope, client: "swift-caller-worker/1")
        let registered = try connection.call("worker.register", ["worker": name, "contracts": contracts])
        lease = ((registered["lease_ms"] as? NSNumber)?.doubleValue ?? 30000) / 1000
    }

    /// Claims up to `max` attempts, waiting up to `wait` seconds for one (`activity.claim`).
    public func claim(max: Int = 1, wait: TimeInterval) throws -> [Attempt] {
        let result = try connection.call("activity.claim", ["max": max, "wait_ms": Int(wait * 1000)], timeout: wait + 10)
        return (result["attempts"] as? [JSONObject] ?? []).compactMap { item in
            guard let activity = item["activity_id"] as? String, let attempt = item["attempt_id"] as? String,
                  let generation = (item["lease_generation"] as? NSNumber)?.uint64Value,
                  let contract = item["contract"] as? String, let run = item["run_id"] as? String,
                  let number = (item["attempt"] as? NSNumber)?.uint64Value
            else { return nil }
            let evidence = (item["evidence"] as? [JSONObject] ?? []).map { record in
                EvidenceRecord(attemptID: record["attempt_id"] as? String ?? "", kind: record["kind"] as? String ?? "",
                               operationKey: record["operation_key"] as? String ?? "", content: record["content"] ?? NSNull(),
                               terminal: record["terminal"] as? Bool ?? false)
            }
            return Attempt(fence: Fence(activityID: activity, attemptID: attempt, leaseGeneration: generation),
                           contract: contract, runID: run, number: number, input: item["input"] ?? NSNull(),
                           evidence: evidence)
        }
    }

    /// Keeps an attempt (`activity.heartbeat`). Returns whether to stop it: a pause or cancel stopped it.
    public func heartbeat(_ fence: Fence) throws -> Bool {
        try connection.call("activity.heartbeat", fence.json)["stop"] as? Bool ?? false
    }

    /// Publishes an intent, a checkpoint or evidence for an attempt (`activity.evidence`). An intent comes first.
    @discardableResult
    public func publish(_ fence: Fence, kind: String, key: String, content: Any, terminal: Bool = false) throws -> Bool {
        try connection.call("activity.evidence", ["fence": fence.json, "kind": kind, "operation_key": key,
                                                  "content": content, "terminal": terminal])["repeated"] as? Bool ?? false
    }

    /// Completes an attempt with its result (`activity.complete`).
    @discardableResult
    public func complete(_ fence: Fence, result: Any) throws -> Bool {
        try connection.call("activity.complete", ["fence": fence.json, "result": result])["repeated"] as? Bool ?? false
    }

    /// Fails an attempt (`activity.fail`).
    @discardableResult
    public func fail(_ fence: Fence, errorClass: String, message: String, retryable: Bool = false) throws -> Bool {
        try connection.call("activity.fail", ["fence": fence.json, "error_class": errorClass, "message": message,
                                              "retryable": retryable])["repeated"] as? Bool ?? false
    }
}
