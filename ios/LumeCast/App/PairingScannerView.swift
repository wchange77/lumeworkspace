// SPDX-License-Identifier: GPL-3.0-only

import AVFoundation
import SwiftUI
import UIKit

/// Full-screen camera sheet that reads the box's pairing QR code.
/// Only `lume://pair` links are accepted; anything else shows a hint and keeps scanning.
struct PairingScannerView: View {
    let onScan: (String) -> Void

    @Environment(\.dismiss) private var dismiss
    @Environment(\.openURL) private var openURL
    @State private var access: CameraAccess = CameraAccess.current
    @State private var rejectedOther = false
    @State private var interrupted = false

    enum CameraAccess {
        case unavailable
        case notDetermined
        case denied
        case granted

        static var current: CameraAccess {
            guard AVCaptureDevice.default(for: .video) != nil else { return .unavailable }
            switch AVCaptureDevice.authorizationStatus(for: .video) {
            case .authorized: return .granted
            case .notDetermined: return .notDetermined
            default: return .denied
            }
        }
    }

    var body: some View {
        NavigationStack {
            Group {
                switch access {
                case .granted:
                    ZStack(alignment: .bottom) {
                        QRCaptureView(onCode: { text in
                            if text.lowercased().hasPrefix("lume://pair?") {
                                onScan(text)
                                dismiss()
                                return true
                            }
                            rejectedOther = true
                            return false
                        }, onStatus: { status in
                            switch status {
                            case .failed: access = .unavailable
                            case .interrupted: interrupted = true
                            case .running: interrupted = false
                            }
                        })
                        .ignoresSafeArea(edges: .bottom)
                        .accessibilityLabel(Text("Camera viewfinder"))

                        Text(hint)
                            .font(.callout)
                            .multilineTextAlignment(.center)
                            .padding(.horizontal, 16)
                            .padding(.vertical, 12)
                            .background(.regularMaterial, in: RoundedRectangle(cornerRadius: 12, style: .continuous))
                            .padding()
                            .accessibilityAddTraits(.updatesFrequently)
                    }
                    .task(id: rejectedOther) {
                        // Drop the hint once the other code has been out of view for a moment.
                        guard rejectedOther else { return }
                        try? await Task.sleep(nanoseconds: 3_000_000_000)
                        rejectedOther = false
                    }
                case .notDetermined:
                    ProgressView()
                        .task {
                            let granted = await AVCaptureDevice.requestAccess(for: .video)
                            access = granted ? .granted : .denied
                        }
                case .denied:
                    unavailableMessage(
                        title: "Camera access is off",
                        detail: "Allow camera access for LumeCast in Settings, or paste the pairing link instead.",
                        showSettings: true
                    )
                case .unavailable:
                    unavailableMessage(
                        title: "No camera available",
                        detail: "This device has no camera LumeCast can use. Paste the pairing link instead.",
                        showSettings: false
                    )
                }
            }
            .navigationTitle("Scan pairing code")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Cancel") { dismiss() }
                }
            }
        }
    }

    private var hint: LocalizedStringKey {
        if interrupted { return "The camera is in use by another app." }
        if rejectedOther { return "This QR code is not a LumeBox pairing code." }
        return "Point the camera at the QR code on the box."
    }

    private func unavailableMessage(title: LocalizedStringKey, detail: LocalizedStringKey, showSettings: Bool) -> some View {
        VStack(spacing: 12) {
            Image(systemName: "camera")
                .font(.largeTitle)
                .foregroundStyle(.secondary)
                .accessibilityHidden(true)
            Text(title)
                .font(.headline)
            Text(detail)
                .font(.callout)
                .foregroundStyle(.secondary)
                .multilineTextAlignment(.center)
            if showSettings, let url = URL(string: UIApplication.openSettingsURLString) {
                Button("Open Settings") { openURL(url) }
                    .buttonStyle(.borderedProminent)
            }
        }
        .padding(24)
        .frame(maxWidth: .infinity, maxHeight: .infinity)
    }
}

private enum CaptureStatus {
    case running
    case interrupted
    case failed
}

/// Camera preview that reports QR payloads. `onCode` returns true to stop scanning.
private struct QRCaptureView: UIViewControllerRepresentable {
    let onCode: (String) -> Bool
    let onStatus: (CaptureStatus) -> Void

    func makeUIViewController(context: Context) -> QRCaptureController {
        QRCaptureController(onCode: onCode, onStatus: onStatus)
    }

    func updateUIViewController(_ controller: QRCaptureController, context: Context) {}
}

private final class QRCaptureController: UIViewController {
    private let session = AVCaptureSession()
    private let sessionQueue = DispatchQueue(label: "org.lumeworkspace.cast.qr-session")
    private let metadataDelegate: QRMetadataDelegate
    private var previewLayer: AVCaptureVideoPreviewLayer?
    private let onStatus: (CaptureStatus) -> Void
    private var observers: [NSObjectProtocol] = []

    init(onCode: @escaping (String) -> Bool, onStatus: @escaping (CaptureStatus) -> Void) {
        metadataDelegate = QRMetadataDelegate(onCode: onCode)
        self.onStatus = onStatus
        super.init(nibName: nil, bundle: nil)
    }

    deinit {
        observers.forEach(NotificationCenter.default.removeObserver)
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) is not supported")
    }

    override func viewDidLoad() {
        super.viewDidLoad()
        view.backgroundColor = .black
        guard let device = AVCaptureDevice.default(for: .video),
              let input = try? AVCaptureDeviceInput(device: device),
              session.canAddInput(input) else { return reportFailure() }
        session.addInput(input)
        let output = AVCaptureMetadataOutput()
        guard session.canAddOutput(output) else { return reportFailure() }
        session.addOutput(output)
        output.setMetadataObjectsDelegate(metadataDelegate, queue: .main)
        if output.availableMetadataObjectTypes.contains(.qr) {
            output.metadataObjectTypes = [.qr]
        }
        let layer = AVCaptureVideoPreviewLayer(session: session)
        layer.videoGravity = .resizeAspectFill
        view.layer.addSublayer(layer)
        previewLayer = layer
        metadataDelegate.stop = { [weak self] in self?.stopSession() }
        let center = NotificationCenter.default
        observers = [
            center.addObserver(forName: AVCaptureSession.wasInterruptedNotification, object: session, queue: .main) { [weak self] _ in
                self?.onStatus(.interrupted)
            },
            center.addObserver(forName: AVCaptureSession.interruptionEndedNotification, object: session, queue: .main) { [weak self] _ in
                self?.onStatus(.running)
            },
            center.addObserver(forName: AVCaptureSession.runtimeErrorNotification, object: session, queue: .main) { [weak self] _ in
                self?.onStatus(.failed)
            },
        ]
    }

    private func reportFailure() {
        // Defer so SwiftUI is not updated while it is still building this view.
        DispatchQueue.main.async { [onStatus] in onStatus(.failed) }
    }

    override func viewDidLayoutSubviews() {
        super.viewDidLayoutSubviews()
        previewLayer?.frame = view.bounds
    }

    override func viewWillAppear(_ animated: Bool) {
        super.viewWillAppear(animated)
        let session = session
        sessionQueue.async {
            if !session.isRunning { session.startRunning() }
        }
    }

    override func viewWillDisappear(_ animated: Bool) {
        super.viewWillDisappear(animated)
        stopSession()
    }

    private func stopSession() {
        let session = session
        sessionQueue.async {
            if session.isRunning { session.stopRunning() }
        }
    }
}

private final class QRMetadataDelegate: NSObject, AVCaptureMetadataOutputObjectsDelegate {
    private let onCode: (String) -> Bool
    private var finished = false
    var stop: (() -> Void)?

    init(onCode: @escaping (String) -> Bool) {
        self.onCode = onCode
    }

    func metadataOutput(
        _ output: AVCaptureMetadataOutput,
        didOutput metadataObjects: [AVMetadataObject],
        from connection: AVCaptureConnection
    ) {
        guard !finished else { return }
        for case let code as AVMetadataMachineReadableCodeObject in metadataObjects {
            guard let text = code.stringValue else { continue }
            if onCode(text) {
                finished = true
                stop?()
                return
            }
        }
    }
}
