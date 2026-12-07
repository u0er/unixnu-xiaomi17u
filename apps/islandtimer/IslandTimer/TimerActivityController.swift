import ActivityKit
import Foundation

/// The entire ActivityKit client surface for the test app.
///
/// Deliberately push-free: `pushType: nil`, no APNs, no tokens, no
/// `NSSupportsLiveActivitiesFrequentUpdates`. The countdown is rendered by the
/// widget from absolute dates, so a 45-minute activity needs exactly one
/// `request` + at most a few `update`/`end` calls.
@MainActor
final class TimerActivityController: ObservableObject {
    @Published private(set) var activeActivity: Activity<TimerAttributes>?
    @Published private(set) var lastEvent: String = "idle"
    @Published private(set) var lastError: String?

    private let duration = TimerAttributes.defaultDuration

    var areActivitiesEnabled: Bool {
        ActivityAuthorizationInfo().areActivitiesEnabled
    }

    /// Re-bind after a cold launch; the activity survives the app process.
    func reattach() {
        guard let activity = Activity<TimerAttributes>.activities.first else {
            DeviceLog.write("reattach: none")
            return
        }
        activeActivity = activity
        lastEvent = "reattached \(activity.id.prefix(8))"
        DeviceLog.write("reattach id=\(activity.id) state=\(describe(activity.content.state))")
    }

    func start() async {
        guard activeActivity == nil else {
            lastEvent = "already active"
            return
        }
        guard areActivitiesEnabled else {
            lastError = "Activities disabled in Settings"
            DeviceLog.write("start rejected: activities disabled")
            return
        }

        let attributes = TimerAttributes(title: "Island 45m", totalDuration: duration)
        let state = TimerAttributes.ContentState.running(duration: duration)
        do {
            let activity = try Activity<TimerAttributes>.request(
                attributes: attributes,
                content: ActivityContent(state: state, staleDate: state.endDate),
                pushType: nil
            )
            activeActivity = activity
            lastError = nil
            lastEvent = "requested \(activity.id.prefix(8))"
            DeviceLog.write("request ok id=\(activity.id) state=\(describe(state))")
        } catch {
            lastError = String(describing: error)
            lastEvent = "request failed"
            DeviceLog.write("request failed error=\(error)")
        }
    }

    func pause() async {
        guard let activity = activeActivity else { return }
        let current = activity.content.state
        guard current.phase == .running else { return }
        let remaining = max(0, current.endDate.timeIntervalSinceNow)
        var next = current
        next.phase = .paused
        next.pausedRemaining = remaining
        await activity.update(ActivityContent(state: next, staleDate: nil))
        lastEvent = "paused at \(Int(remaining))s"
        DeviceLog.write("update pause remaining=\(Int(remaining)) state=\(describe(next))")
    }

    func resume() async {
        guard let activity = activeActivity else { return }
        let current = activity.content.state
        guard current.phase == .paused else { return }
        let remaining = max(1, current.pausedRemaining ?? duration)
        let now = Date()
        var next = current
        next.phase = .running
        next.startDate = now
        next.endDate = now.addingTimeInterval(remaining)
        next.pausedRemaining = nil
        await activity.update(ActivityContent(state: next, staleDate: next.endDate))
        lastEvent = "resumed \(Int(remaining))s"
        DeviceLog.write("update resume remaining=\(Int(remaining)) state=\(describe(next))")
    }

    /// +5 minutes, the smallest useful mutation for an update-path test.
    func extend() async {
        guard let activity = activeActivity else { return }
        let current = activity.content.state
        var next = current
        if next.phase == .paused {
            next.pausedRemaining = (next.pausedRemaining ?? 0) + 5 * 60
        } else {
            next.endDate = next.endDate.addingTimeInterval(5 * 60)
        }
        await activity.update(ActivityContent(state: next, staleDate: next.endDate))
        lastEvent = "extended +5m"
        DeviceLog.write("update extend state=\(describe(next))")
    }

    func finish() async {
        guard let activity = activeActivity else { return }
        var final = activity.content.state
        final.phase = .finished
        final.endDate = Date()
        final.pausedRemaining = 0
        await activity.end(ActivityContent(state: final, staleDate: nil),
                           dismissalPolicy: .immediate)
        DeviceLog.write("end id=\(activity.id) state=\(describe(final))")
        activeActivity = nil
        lastEvent = "ended"
    }

    private func describe(_ state: TimerAttributes.ContentState) -> String {
        let paused = state.pausedRemaining.map { String($0) } ?? "nil"
        return "phase=\(state.phase.rawValue) start=\(state.startDate.timeIntervalSince1970) "
            + "end=\(state.endDate.timeIntervalSince1970) paused=\(paused)"
    }
}