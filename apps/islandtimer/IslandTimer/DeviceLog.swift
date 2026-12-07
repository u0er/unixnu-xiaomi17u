import Foundation

/// File-backed log so a host can prove what the app did without a debugger.
///
/// Path inside the app data container:
///   Library/Logs/IslandTimer.log
///
/// On the Nezha volume that is reachable through AFC / `ios_cat.py` while the
/// device runs Android, and through the app container path while iOS is up.
enum DeviceLog {
    private static let lock = NSLock()

    static let fileURL: URL = {
        let base = FileManager.default.urls(for: .libraryDirectory, in: .userDomainMask).first
            ?? URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
        let dir = base.appendingPathComponent("Logs", isDirectory: true)
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        return dir.appendingPathComponent("IslandTimer.log")
    }()

    static func write(_ message: String) {
        lock.lock()
        defer { lock.unlock() }
        let stamp = ISO8601DateFormatter().string(from: Date())
        guard let data = "[\(stamp)] \(message)\n".data(using: .utf8) else { return }
        if let handle = try? FileHandle(forWritingTo: fileURL) {
            defer { try? handle.close() }
            _ = try? handle.seekToEnd()
            try? handle.write(contentsOf: data)
        } else {
            try? data.write(to: fileURL, options: .atomic)
        }
    }
}