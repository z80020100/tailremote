import Darwin
import Foundation
import os
import XCTest
@testable import TailRemote

final class StreamSocketTests: XCTestCase {
    private let socketPath = "/api/sessions/fixture/socket"
    private var server: HostHTTPServer!
    private var task: Task<Void, Error>!
    private var port: UInt16 = 0
    private var origin: String { "http://127.0.0.1:\(port)" }

    override func tearDown() async throws {
        await server?.stop()
        task?.cancel()
        _ = await task?.result
    }

    /// Starts a server that hands each socket request to `serve`.
    private func start(_ serve: @escaping @Sendable (HTTPUpgradedStream) async -> Void) async throws {
        let path = socketPath
        let instance = HostHTTPServer(
            webRoot: FileManager.default.temporaryDirectory, port: 0,
            handler: { request in
                guard request.path == path else { return try .json(["path": request.path]) }
                return HostResponse(status: 101, headers: [:], upgrade: serve)
            },
            createUpload: { _, _, _, _, _, _ in throw CocoaError(.featureUnsupported) },
            downloadLookup: { _ in nil }
        )
        server = instance
        task = Task { try await instance.run() }
        try await instance.waitUntilListening()
        let boundPort = await instance.listeningPort
        port = try XCTUnwrap(boundPort)
    }

    private func upgradeRequest(_ fields: [String: String] = [:], dropping dropped: Set<String> = []) -> String {
        var headers = [
            "Host": "127.0.0.1:\(port)", "Origin": origin, LocalKeyStore.headerName: server.localKey,
            "Upgrade": "websocket", "Connection": "keep-alive, Upgrade",
            "Sec-WebSocket-Version": "13", "Sec-WebSocket-Key": "dGhlIHNhbXBsZSBub25jZQ=="
        ]
        for (name, value) in fields { headers[name] = value }
        for name in dropped { headers[name] = nil }
        return "GET \(socketPath) HTTP/1.1\r\n" + headers.map { "\($0.key): \($0.value)\r\n" }.joined() + "\r\n"
    }

    private func connect() throws -> TCPClient {
        let client = try TCPClient(port: port)
        try client.write(upgradeRequest())
        XCTAssertEqual(try client.response().status, 101)
        return client
    }

    func testHandshakeHandsTheConnectionToTheHandler() async throws {
        try await start { stream in
            while let data = await stream.receive() {
                guard data.withUnsafeBytes({ stream.write($0) }) else { return }
            }
        }
        let client = try TCPClient(port: port)
        // Bytes that arrive with the request belong to the upgraded stream.
        try client.write(upgradeRequest() + "early")
        let accepted = try client.response()
        XCTAssertEqual(accepted.status, 101)
        XCTAssertEqual(accepted.headers["upgrade"], "websocket")
        XCTAssertEqual(accepted.headers["connection"], "Upgrade")
        // RFC 6455 §1.3 gives this accept value for the sample key.
        XCTAssertEqual(accepted.headers["sec-websocket-accept"], "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=")
        XCTAssertNil(accepted.headers["content-length"])
        XCTAssertEqual(try client.take(5), Data("early".utf8))
        try client.write("later")
        XCTAssertEqual(try client.take(5), Data("later".utf8))
    }

    func testHandshakeRejectsOtherOriginsAndPlainRequests() async throws {
        let served = XCTestExpectation(description: "handler ran")
        served.isInverted = true
        try await start { _ in served.fulfill() }
        let client = try TCPClient(port: port)
        for request in [
            upgradeRequest(["Origin": "http://attacker.test"]),
            upgradeRequest(dropping: ["Origin"])
        ] {
            try client.write(request)
            XCTAssertEqual(try client.response().status, 403)
        }
        for request in [
            upgradeRequest(dropping: ["Upgrade"]),
            upgradeRequest(["Connection": "keep-alive"]),
            upgradeRequest(["Sec-WebSocket-Version": "8"]),
            upgradeRequest(dropping: ["Sec-WebSocket-Key"])
        ] {
            try client.write(request)
            let refused = try client.response()
            XCTAssertEqual(refused.status, 426)
            XCTAssertEqual(refused.headers["upgrade"], "websocket")
            XCTAssertEqual(refused.headers["sec-websocket-version"], "13")
        }
        // A refused handshake leaves the connection in HTTP.
        try client.write("GET /api/state HTTP/1.1\r\nHost: 127.0.0.1:\(port)\r\n\(LocalKeyStore.headerName): \(server.localKey)\r\n\r\n")
        XCTAssertEqual(try client.response().json["path"] as? String, "/api/state")
        await fulfillment(of: [served], timeout: 0.2)
    }

    func testStalledPeerClosesTheStreamAtTheQueueLimit() async throws {
        let queued = OSAllocatedUnfairLock(initialState: 0)
        let closed = XCTestExpectation(description: "write refused")
        try await start { stream in
            let chunk = [UInt8](repeating: 0x55, count: 1024 * 1024)
            while chunk.withUnsafeBytes({ stream.write($0) }) {
                queued.withLock { $0 += chunk.count }
            }
            closed.fulfill()
        }
        // The queue can only grow because the client never reads.
        let client = try connect()
        await fulfillment(of: [closed], timeout: 10)
        let total = queued.withLock { $0 }
        XCTAssertGreaterThanOrEqual(total, HTTPUpgradedStream.maxQueuedBytes)
        XCTAssertLessThan(total, HTTPUpgradedStream.maxQueuedBytes * 4)
        XCTAssertThrowsError(try { while true { _ = try client.take(65536) } }()) { error in
            XCTAssertFalse("\(error)".hasPrefix("recv: " + String(cString: strerror(EAGAIN))), "the host left the socket open")
        }
    }
}
