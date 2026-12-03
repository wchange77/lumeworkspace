// SPDX-License-Identifier: GPL-3.0-only

import ReplayKit
import SwiftUI
import UIKit

/// Native `RPSystemBroadcastPickerView` wrapper bound exclusively to the
/// `org.lumeworkspace.cast.broadcast` ReplayKit Broadcast Upload Extension.
struct BroadcastPickerRepresentable: UIViewRepresentable {
    let preferredExtension: String
    let showsMicrophoneButton: Bool
    let tintColor: UIColor
    let controlSize: CGFloat
    let accessibilityLabelText: String
    let accessibilityHintText: String

    init(
        preferredExtension: String = Bundle.main.bundleIdentifier.map { "\($0).broadcast" } ?? LumeSharedConfig.broadcastExtensionBundleID,
        showsMicrophoneButton: Bool = false,
        tintColor: UIColor = .tintColor,
        controlSize: CGFloat = 56,
        accessibilityLabel: String = "Start or Stop Screen Broadcast",
        accessibilityHint: String = "Opens the iOS broadcast picker for LumeCast."
    ) {
        self.preferredExtension = preferredExtension
        self.showsMicrophoneButton = showsMicrophoneButton
        self.tintColor = tintColor
        self.controlSize = controlSize
        self.accessibilityLabelText = accessibilityLabel
        self.accessibilityHintText = accessibilityHint
    }

    func makeUIView(context: Context) -> RPSystemBroadcastPickerView {
        let picker = RPSystemBroadcastPickerView(
            frame: CGRect(origin: .zero, size: CGSize(width: controlSize, height: controlSize))
        )
        picker.preferredExtension = preferredExtension
        picker.showsMicrophoneButton = showsMicrophoneButton
        picker.backgroundColor = .clear
        picker.tintColor = tintColor
        picker.autoresizingMask = [.flexibleWidth, .flexibleHeight]
        picker.accessibilityLabel = accessibilityLabelText
        picker.accessibilityHint = accessibilityHintText
        return picker
    }

    func updateUIView(_ uiView: RPSystemBroadcastPickerView, context: Context) {
        uiView.preferredExtension = preferredExtension
        uiView.showsMicrophoneButton = showsMicrophoneButton
        uiView.tintColor = tintColor
        uiView.accessibilityLabel = accessibilityLabelText
        uiView.accessibilityHint = accessibilityHintText
    }

    func sizeThatFits(
        _ proposal: ProposedViewSize,
        uiView: RPSystemBroadcastPickerView,
        context: Context
    ) -> CGSize? {
        CGSize(width: controlSize, height: controlSize)
    }
}
