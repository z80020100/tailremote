import Darwin
import Foundation
import os
import XCTest
@testable import TailRemote

private extension TCPClient {
    /// Sends one masked WebSocket frame as a browser does.
    func sendFrame(opcode: UInt8, _ payload: [UInt8] = []) throws {
        let mask: [UInt8] = [0x12, 0x34, 0x56, 0x78]
        var frame = Data([0x80 | opcode, 0x80 | UInt8(payload.count)] + mask)
        frame.append(contentsOf: payload.enumerated().map { $1 ^ mask[$0 & 3] })
        try write(frame)
    }

    /// Reads one WebSocket frame from the host.
    func frame() throws -> (opcode: UInt8, payload: Data) {
        let head = try take(2)
        var length = Int(head[1] & 0x7F)
        if length == 126 {
            length = try take(2).reduce(0) { $0 << 8 | Int($1) }
        } else if length == 127 {
            length = try take(8).reduce(0) { $0 << 8 | Int($1) }
        }
        return (head[0] & 0x0F, try take(length))
    }

    /// Reads the next frame that is not a ping and answers each ping on the way.
    func message() throws -> Data {
        while true {
            let next = try frame()
            guard next.opcode == 0x9 else { return next.payload }
            try sendFrame(opcode: 0xA)
        }
    }
}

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

    /// Runs blocking socket calls off the main actor so that the session can serve them.
    private func offMain<T>(_ body: @escaping () throws -> T) async throws -> T {
        try await withCheckedThrowingContinuation { continuation in
            DispatchQueue.global().async { continuation.resume(with: Result(catching: body)) }
        }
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

    @MainActor
    private func startStreamSession(audio: Bool = false) async throws -> TailRTCSession {
        let session = try TailRTCSession(useSystemAudioCapture: false)
        _ = try await session.negotiateOffer(
            MediaTransportOfferOptions(sdp: nil, fps: 30, audio: audio, hostIPs: ["127.0.0.1"]), onNegotiated: nil
        )
        XCTAssertTrue(session.awaitsStream)
        try await start { @MainActor stream in await session.serveStream(stream) }
        return session
    }

    @MainActor
    func testStreamSessionCarriesMessagesOverTheSocket() async throws {
        let session = try await startStreamSession()
        defer { session.close() }
        let connected = XCTestExpectation(description: "connected")
        let received = XCTestExpectation(description: "viewer message")
        let keyframe = XCTestExpectation(description: "keyframe request")
        let disconnected = XCTestExpectation(description: "disconnected")
        session.onConnected = { connected.fulfill() }
        session.onDataChannelMessage = { data in
            XCTAssertEqual(data, Data([7, 8, 9]))
            received.fulfill()
        }
        session.onKeyframeRequest = { keyframe.fulfill() }
        session.onDisconnected = { disconnected.fulfill() }

        let client = try await offMain { try self.connect() }
        await fulfillment(of: [connected], timeout: 5)
        XCTAssertFalse(session.awaitsStream)

        XCTAssertTrue(session.sendDataChannelText("hello"))
        let text = try await offMain { try client.message() }
        XCTAssertEqual(text, Data([0x02]) + Data("hello".utf8))
        XCTAssertTrue(session.sendDataChannelBinary(Data([1, 2, 3])))
        let binary = try await offMain { try client.message() }
        XCTAssertEqual(binary, Data([0x03, 1, 2, 3]))

        try await offMain {
            try client.sendFrame(opcode: 0x2, [0x03, 7, 8, 9])
            try client.sendFrame(opcode: 0x2, [0x05])
        }
        await fulfillment(of: [received, keyframe], timeout: 5)

        client.close()
        await fulfillment(of: [disconnected], timeout: 5)
    }

    /// Plays 100 ms of sound on the host and returns the first message that the viewer gets.
    @MainActor
    private func firstMessageAfterSound(audio: Bool) async throws -> Data {
        let session = try await startStreamSession(audio: audio)
        defer { session.close() }
        let connected = XCTestExpectation(description: "connected")
        session.onConnected = { connected.fulfill() }
        let client = try await offMain { try self.connect() }
        await fulfillment(of: [connected], timeout: 5)

        let pcm = [Int16](repeating: 1000, count: 5 * AudioToolboxOpusEncoder.frameCountPerPacket * 2)
        pcm.withUnsafeBufferPointer { session.pushAudioPCM($0, hostTime: 0) }
        XCTAssertTrue(session.sendDataChannelText("after"))
        return try await offMain { try client.message() }
    }

    @MainActor
    func testStreamSessionSendsSoundToAViewerThatAskedForIt() async throws {
        let first = try await firstMessageAfterSound(audio: true)
        XCTAssertEqual(first.first, 0x04)
        XCTAssertGreaterThan(first.count, 1)
    }

    @MainActor
    func testStreamSessionSendsNoSoundToAViewerThatDidNotAskForIt() async throws {
        let first = try await firstMessageAfterSound(audio: false)
        XCTAssertEqual(first, Data([0x02]) + Data("after".utf8))
    }

    @MainActor
    func testClosingTheSessionDeliversItsLastMessageAndEndsTheSocket() async throws {
        let session = try await startStreamSession()
        defer { session.close() }
        let connected = XCTestExpectation(description: "connected")
        session.onConnected = { connected.fulfill() }
        let client = try await offMain { try self.connect() }
        await fulfillment(of: [connected], timeout: 5)

        // The backlog exceeds the socket buffers and cannot leave before the client reads.
        let backlog = Data(repeating: 0xAB, count: 200 * 1024)
        for _ in 0..<40 {
            XCTAssertTrue(session.sendDataChannelBinary(backlog))
        }
        // The host tells a replaced viewer why its session ends just before it closes the session.
        XCTAssertTrue(session.sendDataChannelText("session-replaced"))
        session.close()
        let last = try await offMain { () -> Data in
            for _ in 0..<40 {
                // A viewer acks each frame that it reads while the host closes.
                try client.sendFrame(opcode: 0x2, [0x06, 0, 0, 0, 0])
                XCTAssertEqual(try client.message().count, backlog.count + 1)
            }
            return try client.message()
        }
        XCTAssertEqual(last, Data([0x02]) + Data("session-replaced".utf8))
        let ended = try await offMain { client.readable(milliseconds: 5000) && (try? client.take(1)) == nil }
        XCTAssertTrue(ended)
    }

    @MainActor
    func testStreamSessionEndsOnlyWhenTheViewerStopsAnsweringPings() async throws {
        let session = try await startStreamSession()
        defer { session.close() }
        let disconnected = XCTestExpectation(description: "disconnected")
        let isDisconnected = OSAllocatedUnfairLock(initialState: false)
        session.onDisconnected = {
            isDisconnected.withLock { $0 = true }
            disconnected.fulfill()
        }
        let client = try await offMain { try self.connect() }

        // The host must outlive its 7.5 s inactivity timeout while pongs arrive.
        try await offMain {
            let deadline = Date().addingTimeInterval(9)
            while Date() < deadline {
                XCTAssertEqual(try client.frame().opcode, 0x9)
                try client.sendFrame(opcode: 0xA)
            }
        }
        XCTAssertFalse(isDisconnected.withLock { $0 })

        // The socket stays open and silent from here.
        await fulfillment(of: [disconnected], timeout: 12)
        client.close()
    }
}
