// The client against the engine's golden frames (src/libs/wire/testdata/golden/), as docs/protocol.md asks of a client.
import Foundation
import Testing
@testable import CenturionClient

let golden = URL(fileURLWithPath: #filePath)
    .deletingLastPathComponent().appendingPathComponent("../../../../libs/wire/testdata/golden").standardized

func goldenObject(_ name: String) throws -> JSONObject {
    try Frame.decode(Data(contentsOf: golden.appendingPathComponent("\(name).json")))
}

@Test func everyGoldenFrameDecodesToATypedObject() throws {
    let names = try FileManager.default.contentsOfDirectory(atPath: golden.path).filter { $0.hasSuffix(".json") }
    #expect(names.count >= 9)
    for name in names {
        let object = try goldenObject(String(name.dropLast(5)))
        #expect(object["type"] is String, "\(name)")
    }
}

@Test func helloRoundTripsThroughAFrame() throws {
    let hello = try goldenObject("hello")
    var reader = FrameReader()
    reader.feed(try Frame.encode(hello))
    let body = try #require(try reader.next())
    let decoded = try Frame.decode(body)
    #expect(decoded["type"] as? String == "hello")
    #expect(decoded["scope"] as? String == "app")
    #expect(decoded["protocols"] as? [Int] == [1])
}

@Test func aFrameIsABigEndianLengthThenItsBody() throws {
    let frame = try Frame.encode(["type": "cancel", "id": 7])
    let body = frame.dropFirst(4)
    #expect(Array(frame.prefix(4)) == [0, 0, 0, UInt8(body.count)])
    var reader = FrameReader()
    reader.feed(frame.prefix(3))
    #expect(try reader.next() == nil)
    reader.feed(frame.dropFirst(3))
    #expect(try reader.next() == Data(body))
}

@Test func anErrorResponseCarriesItsCode() throws {
    let response = try goldenObject("response-error")
    let error = ClientError(try #require(response["error"] as? JSONObject))
    #expect(error.code != .internalError || (response["error"] as? JSONObject)?["code"] as? String == "internal")
    #expect(ClientError(["code": "something_new", "message": "x"]).code == .internalError)
}

@Test func anOversizedFrameIsRefused() {
    var reader = FrameReader(limit: 16)
    reader.feed(Data([0, 0, 1, 0]))
    #expect(throws: ClientError.self) { try reader.next() }
}
