import ActivityKit
import Foundation
import SwiftUI
import WidgetKit

@main
struct IslandTimerWidgetBundle: WidgetBundle {
    var body: some Widget {
        IslandTimerLiveActivity()
    }
}

struct IslandTimerLiveActivity: Widget {
    var body: some WidgetConfiguration {
        ActivityConfiguration(for: TimerAttributes.self) { context in
            LockScreenTimerView(context: context)
                .activityBackgroundTint(Color.black.opacity(0.35))
                .activitySystemActionForegroundColor(.orange)
        } dynamicIsland: { context in
            DynamicIsland {
                DynamicIslandExpandedRegion(.leading) {
                    Label("45m", systemImage: "timer")
                        .font(.caption2.weight(.semibold))
                        .foregroundStyle(.orange)
                        .padding(.leading, 4)
                }
                DynamicIslandExpandedRegion(.trailing) {
                    TimerReadout(state: context.state)
                        .font(.system(.title3, design: .rounded).weight(.semibold))
                        .monospacedDigit()
                        .padding(.trailing, 4)
                }
                DynamicIslandExpandedRegion(.bottom) {
                    HStack(spacing: 8) {
                        Text(context.attributes.title)
                            .font(.caption2)
                            .foregroundStyle(.secondary)
                        Spacer(minLength: 0)
                        Text("Live Activity · local")
                            .font(.caption2)
                            .foregroundStyle(.orange)
                    }
                    .padding(.horizontal, 4)
                }
            } compactLeading: {
                Image(systemName: "timer")
                    .foregroundStyle(.orange)
            } compactTrailing: {
                TimerReadout(state: context.state)
                    .font(.system(.caption, design: .rounded).weight(.semibold))
                    .monospacedDigit()
                    .frame(width: 46)
            } minimal: {
                Image(systemName: "timer")
                    .foregroundStyle(.orange)
            }
            .keylineTint(.orange)
            .widgetURL(URL(string: "islandtimer://timer"))
        }
    }
}

private struct LockScreenTimerView: View {
    let context: ActivityViewContext<TimerAttributes>

    var body: some View {
        HStack(spacing: 12) {
            Image(systemName: "timer")
                .font(.title2)
                .foregroundStyle(.orange)
            VStack(alignment: .leading, spacing: 2) {
                Text(context.attributes.title)
                    .font(.headline)
                TimerReadout(state: context.state)
                    .font(.system(.title2, design: .rounded).weight(.semibold))
                    .monospacedDigit()
            }
            Spacer(minLength: 0)
            Text("45 min")
                .font(.caption2)
                .foregroundStyle(.secondary)
        }
        .padding(12)
    }
}

/// Self-updating countdown. `Text(timerInterval:)` is rendered by the system;
/// the extension is not re-run every second.
private struct TimerReadout: View {
    let state: TimerAttributes.ContentState

    var body: some View {
        Group {
            switch state.phase {
            case .running:
                Text(timerInterval: range, countsDown: true)
            case .paused:
                Text(Self.format(state.pausedRemaining ?? 0))
            case .finished:
                Text("00:00")
            }
        }
    }

    private var range: ClosedRange<Date> {
        let lower = min(state.startDate, state.endDate)
        let upper = max(state.startDate, state.endDate)
        return lower...upper
    }

    private static func format(_ seconds: TimeInterval) -> String {
        let total = max(0, Int(seconds.rounded(.down)))
        return String(format: "%02d:%02d", total / 60, total % 60)
    }
}