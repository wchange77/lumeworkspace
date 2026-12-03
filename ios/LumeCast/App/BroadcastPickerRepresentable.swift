// SPDX-License-Identifier: GPL-3.0-only

import ReplayKit
import SwiftUI
import UIKit

/// Native `RPSystemBroadcastPickerView` wrapper bound exclusively to the
/// `org.lumeworkspace.cast.broadcast` ReplayKit Broadcast Upload Extension.
struct BroadcastPickerRepresentable: UIViewRepresentable {
    let preferredExtension: String
    let showsMicrophoneButton: Bool

    init(
        preferredExtension: String = Bundle.main.bundleIdentifier.map { "\($0).broadcast" } ?? LumeSharedConfig.broadcastExtensionBundleID,
        showsMicrophoneButton: Bool = false
    ) {
        self.preferredExtension = preferredExtension
        self.showsMicrophoneButton = showsMicrophoneButton
    }

    func makeUIView(context: Context) -> RPSystemBroadcastPickerView {
        let picker = RPSystemBroadcastPickerView(frame: CGRect(x: 0, y: 0, width: 64, height: 64))
        picker.preferredExtension = preferredExtension
        picker.showsMicrophoneButton = showsMicrophoneButton
        picker.backgroundColor = .clear
        for subview in picker.subviews {
            if let button = subview as? UIButton {
                button.imageView?.tintColor = .white
            }
        }
        return picker
    }

    func updateUIView(_ uiView: RPSystemBroadcastPickerView, context: Context) {
        uiView.preferredExtension = preferredExtension
        uiView.showsMicrophoneButton = showsMicrophoneButton
    }
}
