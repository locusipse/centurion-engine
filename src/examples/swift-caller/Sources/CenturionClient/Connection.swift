// A blocking connection to the engine daemon (docs/protocol.md): the handshake, unary calls and following a run.
import Foundation

/// The protocol's error codes (docs/protocol.md, "Messages"), plus how a connection itself can fail.
public enum ErrorCode: String, Sendable {
    case invalid, notFound = "not_found", conflict, fenced, resourceExhausted = "resource_exhausted", unavailable
    case unsupported, protocolError = "protocol", internalError = "internal", unsupportedProtocol = "unsupported_protocol"
    case connect, closed, timeout
}

/// A refusal from the daemon, or a connection failure.
public struct ClientError: Error, CustomStringConvertible {
    public let code: ErrorCode
    public let message: String

    public init(code: ErrorCode, message: String) {
        self.code = code
        self.message = message
    }

    init(_ error: JSONObject) {
        // A code this client doesn't know reads as `internal` (docs/protocol.md).
        code = ErrorCode(rawValue: error["code"] as? String ?? "") ?? .internalError
        message = error["message"] as? String ?? ""
    }

    public var description: String { "\(code.rawValue): \(message)" }
}

/// How a followed stream ended.
public struct FollowEnd {
    public let reason: String
    public let cursor: UInt64
}

/// One connection to a daemon's Unix socket. Requests go one at a time.
public final class Connection {
    private let descriptor: Int32
    private var reader = FrameReader()
    private var nextID: UInt64 = 1
    /// The daemon's `welcome`.
    public private(set) var welcome: JSONObject = [:]

    /// The principal the daemon says this connection is.
    public var principal: String { welcome["principal"] as? String ?? "" }
    /// The operations the daemon serves.
    public var operations: [String] { welcome["ops"] as? [String] ?? [] }

    /// Connects to `socket` and handshakes with `scope`.
    public init(socket: String, scope: String = "default", client: String = "swift-caller/1") throws {
        descriptor = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard descriptor >= 0 else { throw ClientError(code: .connect, message: "cannot create a socket") }
        var address = sockaddr_un()
        address.sun_family = sa_family_t(AF_UNIX)
        let path = Array(socket.utf8CString)
        guard path.count <= MemoryLayout.size(ofValue: address.sun_path) else {
            Darwin.close(descriptor)
            throw ClientError(code: .connect, message: "the socket path is too long")
        }
        withUnsafeMutableBytes(of: &address.sun_path) { raw in
            path.withUnsafeBytes { raw.copyMemory(from: $0) }
        }
        let connected = withUnsafePointer(to: &address) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.connect(descriptor, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard connected == 0 else {
            Darwin.close(descriptor)
            throw ClientError(code: .connect, message: "no daemon listens on \(socket)")
        }
        var on: Int32 = 1
        setsockopt(descriptor, SOL_SOCKET, SO_NOSIGPIPE, &on, socklen_t(MemoryLayout<Int32>.size))
        try send(["type": "hello", "protocols": [1], "client": client, "scope": scope])
        let answer = try receive(timeout: 5)
        guard answer["type"] as? String == "welcome" else {
            throw answer["type"] as? String == "error"
                ? ClientError(answer) : ClientError(code: .protocolError, message: "expected welcome")
        }
        welcome = answer
    }

    deinit {
        Darwin.close(descriptor)
    }

    /// Calls a unary operation and returns its result.
    public func call(_ op: String, _ args: JSONObject = [:], timeout: TimeInterval = 30) throws -> JSONObject {
        let id = nextID
        nextID += 1
        try send(["type": "request", "id": id, "op": op, "args": args])
        let deadline = Date().addingTimeInterval(timeout)
        while true {
            let message = try receive(timeout: deadline.timeIntervalSinceNow)
            switch message["type"] as? String {
            case "error":
                throw ClientError(message)
            case "response" where (message["id"] as? NSNumber)?.uint64Value == id:
                if let error = message["error"] as? JSONObject {
                    throw ClientError(error)
                }
                return message["result"] as? JSONObject ?? [:]
            default:
                continue // a late item of a stream this client is done with
            }
        }
    }

    /// Follows a run (`run.follow`), calling `onEvent` with each event until the stream ends.
    public func follow(runID: String, after: UInt64 = 0, untilSettled: Bool = true, timeout: TimeInterval = 600,
                       onEvent: (JSONObject) -> Void) throws -> FollowEnd {
        let id = nextID
        nextID += 1
        try send(["type": "request", "id": id, "op": "run.follow",
                  "args": ["run_id": runID, "after_sequence": after, "until_settled": untilSettled]])
        while true {
            let message = try receive(timeout: timeout)
            guard (message["id"] as? NSNumber)?.uint64Value == id || message["type"] as? String == "error" else { continue }
            switch message["type"] as? String {
            case "event":
                onEvent(message["data"] as? JSONObject ?? [:])
            case "end":
                return FollowEnd(reason: message["reason"] as? String ?? "",
                                 cursor: (message["cursor"] as? NSNumber)?.uint64Value ?? 0)
            case "response":
                throw (message["error"] as? JSONObject).map(ClientError.init)
                    ?? ClientError(code: .protocolError, message: "run.follow answered without a stream")
            case "error":
                throw ClientError(message)
            default:
                continue
            }
        }
    }

    private func send(_ message: JSONObject) throws {
        let frame = try Frame.encode(message)
        try frame.withUnsafeBytes { raw in
            var sent = 0
            while sent < raw.count {
                let wrote = Darwin.send(descriptor, raw.baseAddress! + sent, raw.count - sent, 0)
                guard wrote > 0 else { throw ClientError(code: .closed, message: "the daemon closed the connection") }
                sent += wrote
            }
        }
    }

    private func receive(timeout: TimeInterval) throws -> JSONObject {
        let deadline = Date().addingTimeInterval(timeout)
        while true {
            if let body = try reader.next() {
                return try Frame.decode(body)
            }
            let left = deadline.timeIntervalSinceNow
            guard left > 0 else { throw ClientError(code: .timeout, message: "nothing came back in time") }
            var ready = pollfd(fd: descriptor, events: Int16(POLLIN), revents: 0)
            guard poll(&ready, 1, Int32(min(left, 3600) * 1000)) > 0 else { continue }
            var buffer = [UInt8](repeating: 0, count: 65536)
            let count = read(descriptor, &buffer, buffer.count)
            guard count > 0 else { throw ClientError(code: .closed, message: "the daemon closed the connection") }
            reader.feed(Data(buffer[0 ..< count]))
        }
    }
}
