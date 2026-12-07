import Foundation
import SwiftUI

struct ContentView: View {
    @StateObject private var controller = TimerActivityController()

    var body: some View {
        NavigationStack {
            VStack(spacing: 20) {
                TimelineView(.periodic(from: .now, by: 1)) { timeline in
                    Text(remainingText(at: timeline.date))
                        .font(.system(size: 64, weight: .semibold, design: .rounded))
                        .monospacedDigit()
                        .contentTransition(.numericText())
                }

                Text("45:00 Live Activity · Dynamic Island")
                    .font(.footnote)
                    .foregroundStyle(.secondary)

                HStack(spacing: 12) {
                    Button("Start 45:00") {
                        Task { await controller.start() }
                    }
                    .buttonStyle(.borderedProminent)
                    .disabled(controller.activeActivity != nil || !controller.areActivitiesEnabled)

                    Button("End") {
                        Task { await controller.finish() }
                    }
                    .buttonStyle(.bordered)
                    .disabled(controller.activeActivity == nil)
                }

                HStack(spacing: 12) {
                    Button("Pause") {
                        Task { await controller.pause() }
                    }
                    .disabled(controller.activeActivity == nil)

                    Button("Resume") {
                        Task { await controller.resume() }
                    }
                    .disabled(controller.activeActivity == nil)

                    Button("+5 min") {
                        Task { await controller.extend() }
                    }
                    .disabled(controller.activeActivity == nil)
                }
                .buttonStyle(.bordered)

                VStack(alignment: .leading, spacing: 6) {
                    Text(controller.lastEvent)
                    if let error = controller.lastError {
                        Text(error).foregroundStyle(.red)
                    }
                    Text("log: Library/Logs/IslandTimer.log")
                        .font(.caption2)
                        .foregroundStyle(.secondary)
                }
                .font(.caption)
                .frame(maxWidth: .infinity, alignment: .leading)
                .padding(12)
                .background(Color.black.opacity(0.06), in: RoundedRectangle(cornerRadius: 12))

                Spacer()
            }
            .padding(20)
            .navigationTitle("IslandTimer")
        }
        .task { controller.reattach() }
    }

    private func remainingText(at date: Date) -> String {
        let state = controller.activeActivity?.content.state
        let remaining: TimeInterval
        if let state {
            switch state.phase {
            case .running:
                remaining = max(0, state.endDate.timeIntervalSince(date))
            case .paused:
                remaining = max(0, state.pausedRemaining ?? 0)
            case .finished:
                remaining = 0
            }
        } else {
            remaining = TimerAttributes.defaultDuration
        }
        let total = Int(remaining.rounded(.down))
        return String(format: "%02d:%02d", total / 60, total % 60)
    }
}