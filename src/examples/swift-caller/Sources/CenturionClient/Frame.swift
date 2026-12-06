// Frames (docs/protocol.md, "Frames"): a 4-byte unsigned big-endian length, then that many bytes of one JSON object.
import Foundation

/// A JSON object, as the protocol's messages are.
public typealias JSONObject = [String: Any]

/// Encodes and decodes frames and the JSON objects in them.
public enum Frame {
    /// Encodes one message as a frame.
    public static func encode(_ message: JSONObject) throws -> Data {
        let body = try JSONSerialization.data(withJSONObject: message, options: [.sortedKeys, .withoutEscapingSlashes])
        var length = UInt32(body.count).bigEndian
        var frame = Data(bytes: &length, count: 4)
        frame.append(body)
        return frame
    }

    /// Decodes a frame's body.
    public static func decode(_ body: Data) throws -> JSONObject {
        guard let object = try JSONSerialization.jsonObject(with: body) as? JSONObject else {
            throw ClientError(code: .protocolError, message: "a frame isn't a JSON object")
        }
        return object
    }
}

/// Splits a byte stream into frame bodies.
public struct FrameReader {
    private var buffer = Data()
    private let limit: Int

    public init(limit: Int = 8 << 20) {
        self.limit = limit
    }

    /// Adds bytes read from the socket.
    public mutating func feed(_ bytes: Data) {
        buffer.append(bytes)
    }

    /// The next complete frame body, or nil until more bytes come.
    public mutating func next() throws -> Data? {
        guard buffer.count >= 4 else { return nil }
        let length = buffer.prefix(4).reduce(0) { ($0 << 8) | Int($1) }
        guard length <= limit else {
            throw ClientError(code: .protocolError, message: "a frame of \(length) bytes is over the limit")
        }
        guard buffer.count >= 4 + length else { return nil }
        let body = buffer.subdata(in: buffer.startIndex + 4 ..< buffer.startIndex + 4 + length)
        buffer.removeFirst(4 + length)
        return body
    }
}
