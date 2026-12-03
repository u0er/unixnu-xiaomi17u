import ActivityKit
import Foundation

/// Shared by both targets (app + widget extension).
///
/// Live Activity payload rules:
/// - `ContentState` must be `Codable` and `Hashable`; it crosses the
///   app/chronod/widget process boundary as JSON.
/// - Dates are absolute, never "remaining seconds", so the widget can run a
///   self-updating `Text(timerInterval:)` with zero app wakeups.
struct TimerAttributes: ActivityAttributes {
    struct ContentState: Codable, Hashable {
        enum Phase: String, Codable, Hashable {
            case running
            case paused
            case finished
        }

        var phase: Phase
        var startDate: Date
        var endDate: Date
        /// Only meaningful when `phase == .paused`; nil while running.
        var pausedRemaining: TimeInterval?

        static func running(now: Date = Date(),
                            duration: TimeInterval = TimerAttributes.defaultDuration) -> ContentState {
            ContentState(phase: .running,
                         startDate: now,
                         endDate: now.addingTimeInterval(duration),
                         pausedRemaining: nil)
        }
    }

    var title: String
    var totalDuration: TimeInterval

    /// The 45-minute test budget is part of the contract, not UI copy.
    static let defaultDuration: TimeInterval = 45 * 60
}