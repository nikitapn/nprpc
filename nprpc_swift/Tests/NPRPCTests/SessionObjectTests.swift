// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

// A Swift servant handing out an object for the calling session through an
// `out object`: the persistent object activates a servant on a transient POA
// with the dispatching session's context, and the client calls it over the
// same connection. Also pins `NPRPCServant.sessionContext` to the thread
// dispatching, not to the servant: calls running at once each see their own.

import XCTest
import Foundation
@testable import NPRPC

/// Labels of the item servants that have been deallocated.
private let released = Released()
private final class Released: @unchecked Sendable {
    private let lock = NSLock()
    private var labels: Set<String> = []
    func add(_ label: String) { lock.withLock { _ = labels.insert(label) } }
    func contains(_ label: String) -> Bool { lock.withLock { labels.contains(label) } }
}

private final class ItemServant: SessionItemServant, @unchecked Sendable {
    let label: String
    init(label: String) {
        self.label = label
        super.init()
    }
    deinit { released.add(label) }
    override func name() -> String { label }
}

private final class FactoryServant: SessionFactoryServant, @unchecked Sendable {
    let sessions: Poa
    private let lock = NSLock()
    private var running = 0
    private var _mostAtOnce = 0
    /// The most `open` calls that were running at the same moment.
    var mostAtOnce: Int { lock.withLock { _mostAtOnce } }

    init(sessions: Poa) {
        self.sessions = sessions
        super.init()
    }

    override func open(name: String) throws -> NPRPCObject {
        if name == "long-failure" {
            throw TestException(message: String(repeating: "a long failure ", count: 700), code: 7)
        }
        guard let context = sessionContext else {
            throw TestException(message: "no session context", code: 1)
        }
        lock.withLock {
            running += 1
            _mostAtOnce = max(_mostAtOnce, running)
        }
        defer { lock.withLock { running -= 1 } }
        // Long enough for calls dispatched at once to overlap: a context
        // stored on the servant was cleared by whichever finished first.
        Thread.sleep(forTimeInterval: 0.02)
        guard sessionContext == context else {
            throw TestException(message: "session context changed during the call", code: 2)
        }
        let oid = try sessions.activateObject(
            ItemServant(label: name), flags: [.shm, .tcp, .privateSession], sessionContext: context)
        guard let object = NPRPCObject.fromObjectId(oid) else {
            throw TestException(message: "fromObjectId failed", code: 3)
        }
        return object
    }
}

final class SessionObjectTests: XCTestCase {
    nonisolated(unsafe) static var rpc: Rpc?
    nonisolated(unsafe) fileprivate static var servant: FactoryServant?
    /// The same object reached over two connections — two sessions, whose
    /// calls the pool runs at the same time. Calls on one session do not
    /// overlap.
    nonisolated(unsafe) static var overShm: SessionFactory?
    nonisolated(unsafe) static var overTcp: SessionFactory?

    override class func setUp() {
        super.setUp()
        do {
            let port = UInt16(23000 + getpid() % 2000)
            rpc = try RpcBuilder()
                .setLogLevel(.error)
                .withHostname("localhost")
                .withTcp(port)
                .build()
            try rpc!.startThreadPool(4)
            Thread.sleep(forTimeInterval: 0.05)

            let persistent = try rpc!.createPoa(maxObjects: 4)
            let sessions = try rpc!.createPoa(maxObjects: 64, lifetime: .transient)
            let factory = FactoryServant(sessions: sessions)
            servant = factory
            let oid = try persistent.activateObject(factory, flags: [.shm, .tcp])
            // A reference naming only TCP: a client prefers shared memory
            // whenever the reference offers it.
            var tcpOnly = oid
            tcpOnly.urls = "tcp://localhost:\(port);"
            guard let shm = NPRPCObject.fromObjectId(oid),
                  let tcp = NPRPCObject.fromObjectId(tcpOnly),
                  let overShm = narrow(shm, to: SessionFactory.self),
                  let overTcp = narrow(tcp, to: SessionFactory.self) else {
                fatalError("SessionObjectTests: no factory proxies")
            }
            XCTAssertEqual(shm.endpoint.type, .SharedMemory)
            XCTAssertEqual(tcp.endpoint.type, .Tcp)
            self.overShm = overShm
            self.overTcp = overTcp
        } catch {
            fatalError("SessionObjectTests setUp failed: \(error)")
        }
    }

    override class func tearDown() {
        overShm = nil
        overTcp = nil
        servant = nil
        rpc = nil
        super.tearDown()
    }

    func testOutObjectIsTheSessionsAndAnswers() async throws {
        for factory in [Self.overShm!, Self.overTcp!] {
            let object = try await factory.open(name: "first")
            let item = try XCTUnwrap(narrow(object, to: SessionItem.self))
            let name = try await item.name()
            XCTAssertEqual(name, "first")
        }
    }

    /// The POA holds a Swift servant for as long as the object is active,
    /// and no longer: once the session lets go of a transient object — by
    /// releasing it, as here, or by disconnecting — the servant is
    /// deallocated. (A Swift proxy does not release on deinit, so the
    /// release is explicit.)
    func testReleasedObjectReleasesTheServant() async throws {
        let object = try await Self.overTcp!.open(name: "short-lived")
        let item = try XCTUnwrap(narrow(object, to: SessionItem.self))
        let name = try await item.name()
        XCTAssertEqual(name, "short-lived")
        XCTAssertFalse(released.contains("short-lived"))

        // `item` shares `object`'s handle: one reference to give back.
        object.release()
        let deadline = Date().addingTimeInterval(3)
        while !released.contains("short-lived") && Date() < deadline {
            try await Task.sleep(nanoseconds: 20_000_000)
        }
        XCTAssertTrue(released.contains("short-lived"), "the servant outlived its last reference")
    }

    /// An exception bigger than the reply buffer's first allocation: the
    /// buffer grows while the exception is marshalled, and the header must
    /// be written into where it is afterwards. Over TCP the request's own
    /// buffer is reused for the reply, as over QUIC; the client used to read
    /// a size field holding the message's text and drop the connection.
    func testALongExceptionArrivesWhole() async throws {
        for factory in [Self.overTcp!, Self.overShm!] {
            do {
                _ = try await factory.open(name: "long-failure")
                XCTFail("no exception")
            } catch let error as TestException {
                XCTAssertEqual(error.code, 7)
                XCTAssertEqual(error.message, String(repeating: "a long failure ", count: 700))
            }
            // And the connection is still good.
            let object = try await factory.open(name: "after")
            let name = try await XCTUnwrap(narrow(object, to: SessionItem.self)).name()
            XCTAssertEqual(name, "after")
        }
    }

    func testConcurrentCallsSeeTheirOwnContext() async throws {
        let factories = [Self.overShm!, Self.overTcp!]
        let names = (0..<8).map { "item-\($0)" }
        let answers = try await withThrowingTaskGroup(of: (String, String).self) { group in
            for (index, name) in names.enumerated() {
                let factory = factories[index % 2]
                group.addTask {
                    let object = try await factory.open(name: name)
                    guard let item = narrow(object, to: SessionItem.self) else {
                        throw RuntimeError(message: "narrow failed")
                    }
                    return (name, try await item.name())
                }
            }
            var answers: [String: String] = [:]
            for try await (asked, answered) in group { answers[asked] = answered }
            return answers
        }
        XCTAssertGreaterThanOrEqual(Self.servant!.mostAtOnce, 2, "the calls never overlapped")
        XCTAssertEqual(answers.count, names.count)
        for (asked, answered) in answers { XCTAssertEqual(asked, answered) }
    }
}
