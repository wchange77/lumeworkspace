// SPDX-License-Identifier: GPL-3.0-only

import CryptoKit
import SwiftUI
import UIKit

@MainActor
final class LumeCastViewModel: ObservableObject {
    enum PairInputMode: String, CaseIterable, Identifiable {
        case uri = "Pairing URI"
        case manual = "Manual"
        var id: String { rawValue }
    }

    @Published var pairedConfig: LumePairedHubConfig?
    @Published var telemetry: LumeBroadcastTelemetry = .idle

    // Ephemeral pairing inputs — pairing code is NEVER persisted to disk.
    @Published var inputMode: PairInputMode = .uri
    @Published var uriInput: String = ""
    @Published var manualAddress: String = ""
    @Published var manualCode: String = ""
    @Published var manualPin: String = ""
    @Published var deviceLabel: String = UIDevice.current.name
    @Published var auPortText: String = String(LumeSharedConfig.defaultAUPort)
    @Published var auTransport: LumeAUTransport = .tcp
    @Published var codec: LumePreferredCodec = .h264

    @Published var isPairing: Bool = false
    @Published var errorMessage: String?
    @Published var statusBanner: String?
    @Published var showLicenseSheet: Bool = false
    @Published var showUnpairConfirmation: Bool = false

    private let store: LumeSharedStore

    init(store: LumeSharedStore = LumeSharedStore()) {
        self.store = store
        reloadFromStore()
    }

    func reloadFromStore() {
        pairedConfig = store.loadPairedConfig()
        telemetry = store.loadTelemetry()
        if let cfg = pairedConfig {
            deviceLabel = cfg.deviceLabel
            auPortText = String(cfg.auPort)
            auTransport = cfg.auTransport
            codec = cfg.codec
        }
    }

    func refreshTelemetry() {
        telemetry = store.loadTelemetry()
    }

    func handleIncomingURL(_ url: URL) {
        let raw = url.absoluteString
        guard raw.lowercased().hasPrefix("lume://pair?") else { return }
        inputMode = .uri
        uriInput = raw
        errorMessage = nil
        statusBanner = "Loaded pairing URI. Review details and tap Pair with Hub."
    }

    func pasteURIFromClipboard() {
        // Read clipboard only on explicit operator tap; never log clipboard contents.
        if let text = UIPasteboard.general.string?.trimmingCharacters(in: .whitespacesAndNewlines), !text.isEmpty {
            uriInput = text
            errorMessage = nil
        } else {
            errorMessage = "Clipboard does not contain text."
        }
    }

    func pairWithHub() {
        errorMessage = nil
        statusBanner = nil

        let parsedURI: LumePairURI
        do {
            switch inputMode {
            case .uri:
                parsedURI = try LumePairURI.parse(uriInput)
            case .manual:
                let addrs = manualAddress
                    .split(separator: ",")
                    .map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
                    .filter { !$0.isEmpty }
                parsedURI = try LumePairURI(
                    code: manualCode.trimmingCharacters(in: .whitespacesAndNewlines),
                    pin: manualPin.trimmingCharacters(in: .whitespacesAndNewlines),
                    addresses: addrs
                )
            }
        } catch {
            errorMessage = "\(error)"
            return
        }

        let portVal = UInt16(auPortText.trimmingCharacters(in: .whitespacesAndNewlines)) ?? LumeSharedConfig.defaultAUPort
        let label = LumeControlProtocol.AttachMessage.sanitizeLabel(deviceLabel)
        let chosenTransport = auTransport
        let chosenCodec = codec

        let privateKey: Curve25519.Signing.PrivateKey
        do {
            privateKey = try store.loadOrCreateEd25519PrivateKey()
        } catch {
            errorMessage = "Unable to initialize device Keychain identity: \(error)"
            return
        }

        isPairing = true
        Task { [weak self] in
            guard let self else { return }
            defer {
                // Wipe one-time 6-digit pairing code from UI memory immediately.
                self.manualCode = ""
                self.uriInput = ""
                self.isPairing = false
            }
            do {
                let result = try await LumeHubSession.pair(
                    uri: parsedURI,
                    deviceLabel: label,
                    privateKey: privateKey
                )
                let tileID = LumePairedHubConfig.deriveStableTileID(deviceIDHex: result.deviceID)
                let config = try LumePairedHubConfig(
                    hubAddresses: result.hubAddresses,
                    hubPin: result.hubPin,
                    deviceID: result.deviceID,
                    deviceLabel: result.deviceLabel,
                    tileID: tileID,
                    auPort: portVal > 0 ? portVal : LumeSharedConfig.defaultAUPort,
                    auTransport: chosenTransport,
                    codec: chosenCodec
                )
                try self.store.savePairedConfig(config)
                self.pairedConfig = config
                self.manualPin = ""
                self.statusBanner = "Paired with Hub (TLS 1.3 Ed25519 pin verified)."
            } catch {
                self.errorMessage = "\(error)"
            }
        }
    }

    func saveStreamPreferences() {
        guard var cfg = pairedConfig else { return }
        let parsedPort = UInt16(auPortText.trimmingCharacters(in: .whitespacesAndNewlines))
        cfg.auPort = (parsedPort ?? 0) > 0 ? parsedPort! : LumeSharedConfig.defaultAUPort
        cfg.auTransport = auTransport
        cfg.codec = codec
        cfg.deviceLabel = LumeControlProtocol.AttachMessage.sanitizeLabel(deviceLabel)
        do {
            try store.savePairedConfig(cfg)
            pairedConfig = cfg
            statusBanner = "Saved stream settings to App Group."
            errorMessage = nil
        } catch {
            errorMessage = "Failed to save settings: \(error)"
        }
    }

    func unpairHub() {
        store.unpair()
        pairedConfig = nil
        telemetry = .idle
        uriInput = ""
        manualCode = ""
        manualPin = ""
        errorMessage = nil
        statusBanner = "Unpaired Hub and wiped local Ed25519 key."
    }

    static func shortFingerprint(_ hex: String) -> String {
        guard hex.count >= 16 else { return hex }
        return "\(hex.prefix(8))…\(hex.suffix(8))"
    }
}

struct ContentView: View {
    @ObservedObject var viewModel: LumeCastViewModel
    private let telemetryTimer = Timer.publish(every: 1.0, on: .main, in: .common).autoconnect()

    var body: some View {
        NavigationStack {
            List {
                statusHeaderSection
                if let cfg = viewModel.pairedConfig {
                    broadcastSection
                    pairedHubSection(cfg)
                    streamOptionsSection
                } else {
                    pairingSection
                }
                viewOnlyNoticeSection
            }
            .navigationTitle("LumeCast")
            .toolbar {
                ToolbarItem(placement: .navigationBarTrailing) {
                    Button {
                        viewModel.showLicenseSheet = true
                    } label: {
                        Image(systemName: "info.circle")
                    }
                    .accessibilityLabel("About and GPL-3.0 License")
                }
            }
            .sheet(isPresented: $viewModel.showLicenseSheet) {
                AboutLicenseSheet()
            }
            .alert("Unpair LumeWorkspace Hub?", isPresented: $viewModel.showUnpairConfirmation) {
                Button("Unpair & Rotate Key", role: .destructive) {
                    viewModel.unpairHub()
                }
                Button("Cancel", role: .cancel) {}
            } message: {
                Text("This clears the saved Hub pin and deletes this device's Ed25519 private key from Keychain.")
            }
            .onReceive(telemetryTimer) { _ in
                viewModel.refreshTelemetry()
            }
        }
    }

    private var statusHeaderSection: some View {
        Section("Broadcast Status") {
            HStack {
                Label(statusTitle, systemImage: statusIcon)
                    .foregroundColor(statusColor)
                    .font(.headline)
                Spacer()
                Text(viewModel.pairedConfig != nil ? "Paired" : "Unpaired")
                    .font(.caption.weight(.semibold))
                    .padding(.horizontal, 8)
                    .padding(.vertical, 4)
                    .background((viewModel.pairedConfig != nil ? Color.green : Color.secondary).opacity(0.15))
                    .foregroundColor(viewModel.pairedConfig != nil ? .green : .secondary)
                    .clipShape(Capsule())
            }

            if viewModel.telemetry.state != .idle {
                LabeledContent("Visibility", value: viewModel.telemetry.visibility.rawValue)
                if viewModel.telemetry.encodedWidth > 0 && viewModel.telemetry.encodedHeight > 0 {
                    LabeledContent(
                        "Stream",
                        value: "\(viewModel.telemetry.encodedWidth)×\(viewModel.telemetry.encodedHeight) (\(viewModel.telemetry.rotation)°) · \(viewModel.telemetry.codec.uppercased())"
                    )
                }
                LabeledContent(
                    "Sent",
                    value: "\(viewModel.telemetry.framesSent) frames (\(viewModel.telemetry.keyFramesSent) IDR) · \(ByteCountFormatter.string(fromByteCount: Int64(min(viewModel.telemetry.bytesSent, UInt64(Int64.max))), countStyle: .binary))"
                )
            }

            if let lastErr = viewModel.telemetry.lastError, !lastErr.isEmpty {
                Text("Extension: \(lastErr)")
                    .font(.footnote)
                    .foregroundColor(.red)
            }
            if let err = viewModel.errorMessage {
                Text(err)
                    .font(.footnote)
                    .foregroundColor(.red)
            }
            if let banner = viewModel.statusBanner {
                Text(banner)
                    .font(.footnote)
                    .foregroundColor(.secondary)
            }
        }
    }

    private var broadcastSection: some View {
        Section("Screen Broadcast") {
            HStack(spacing: 16) {
                ZStack {
                    RoundedRectangle(cornerRadius: 14, style: .continuous)
                        .fill(Color.accentColor)
                        .frame(width: 56, height: 56)
                    BroadcastPickerRepresentable(showsMicrophoneButton: false)
                        .frame(width: 56, height: 56)
                }
                VStack(alignment: .leading, spacing: 4) {
                    Text("Start or Stop Broadcast")
                        .font(.headline)
                    Text("Tap the system broadcast icon to stream this screen to your paired LumeWorkspace Hub. Output pauses to 0 bps whenever the tile is hidden.")
                        .font(.caption)
                        .foregroundColor(.secondary)
                }
            }
            .padding(.vertical, 4)
        }
    }

    private func pairedHubSection(_ cfg: LumePairedHubConfig) -> some View {
        Section("Paired Hub (TLS 1.3 Pinned)") {
            LabeledContent("Addresses", value: cfg.hubAddresses.joined(separator: ", "))
            LabeledContent("Hub Ed25519 Pin", value: LumeCastViewModel.shortFingerprint(cfg.hubPin))
            LabeledContent("Device Key ID", value: LumeCastViewModel.shortFingerprint(cfg.deviceID))
            LabeledContent("Tile ID", value: String(cfg.tileID))

            Button(role: .destructive) {
                viewModel.showUnpairConfirmation = true
            } label: {
                Label("Unpair Hub", systemImage: "trash")
            }
        }
    }

    private var streamOptionsSection: some View {
        Section("Media & Encoder Options") {
            TextField("Device Label", text: $viewModel.deviceLabel)
                .textInputAutocapitalization(.words)
            HStack {
                Text("LAU1 Media Port")
                Spacer()
                TextField("5000", text: $viewModel.auPortText)
                    .keyboardType(.numberPad)
                    .multilineTextAlignment(.trailing)
                    .frame(width: 90)
            }
            Picker("Transport", selection: $viewModel.auTransport) {
                Text("TCP (Reliable)").tag(LumeAUTransport.tcp)
                Text("UDP (Low Latency)").tag(LumeAUTransport.udp)
            }
            Picker("Video Codec", selection: $viewModel.codec) {
                ForEach(LumePreferredCodec.allCases, id: \.self) { item in
                    Text(item.displayName).tag(item)
                }
            }
            Button("Save Stream Settings") {
                viewModel.saveStreamPreferences()
            }
        }
    }

    private var pairingSection: some View {
        Section("Zero-Trust Hub Pairing") {
            Picker("Entry Mode", selection: $viewModel.inputMode) {
                ForEach(LumeCastViewModel.PairInputMode.allCases) { mode in
                    Text(mode.rawValue).tag(mode)
                }
            }
            .pickerStyle(.segmented)

            if viewModel.inputMode == .uri {
                TextField("lume://pair?code=...&pin=...&addr=hub.local:8443", text: $viewModel.uriInput, axis: .vertical)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled(true)
                    .font(.footnote.monospaced())
                    .lineLimit(2...4)

                Button {
                    viewModel.pasteURIFromClipboard()
                } label: {
                    Label("Paste lume://pair URI", systemImage: "doc.on.clipboard")
                }
            } else {
                TextField("Hub host:port (e.g. hub.local:8443)", text: $viewModel.manualAddress)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled(true)
                    .keyboardType(.URL)
                TextField("6-digit one-time pairing code", text: $viewModel.manualCode)
                    .keyboardType(.numberPad)
                    .font(.body.monospaced())
                TextField("64-hex Hub Ed25519 SPKI pin", text: $viewModel.manualPin, axis: .vertical)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled(true)
                    .font(.footnote.monospaced())
                    .lineLimit(2...3)
            }

            TextField("Device Label", text: $viewModel.deviceLabel)
                .textInputAutocapitalization(.words)
            HStack {
                Text("LAU1 Media Port")
                Spacer()
                TextField("5000", text: $viewModel.auPortText)
                    .keyboardType(.numberPad)
                    .multilineTextAlignment(.trailing)
                    .frame(width: 90)
            }
            Picker("Video Codec", selection: $viewModel.codec) {
                ForEach(LumePreferredCodec.allCases, id: \.self) { item in
                    Text(item.displayName).tag(item)
                }
            }

            Button {
                viewModel.pairWithHub()
            } label: {
                if viewModel.isPairing {
                    HStack {
                        ProgressView()
                        Text("Verifying TLS 1.3 Pin & Pairing…")
                    }
                } else {
                    Label("Pair with Hub (TLS 1.3)", systemImage: "lock.shield")
                }
            }
            .disabled(viewModel.isPairing)

            Text("One-time 6-digit pairing codes are never saved to disk. Only the Hub's public Ed25519 pin and your device-local Keychain key are retained.")
                .font(.caption)
                .foregroundColor(.secondary)
        }
    }

    private var viewOnlyNoticeSection: some View {
        Section("Input Boundary") {
            HStack(alignment: .top, spacing: 12) {
                Image(systemName: "hand.raised.slash.fill")
                    .foregroundColor(.orange)
                    .font(.title3)
                VStack(alignment: .leading, spacing: 4) {
                    Text("iOS View-Only unless physical ESP-HID is bound on Hub")
                        .font(.subheadline.weight(.semibold))
                    Text("iOS/iPadOS blocks OS-wide software touch and keyboard injection. Software input events sent to this tile are strictly rejected (source_unavailable). Bind a physical ESP-HID bridge to this tile on the Hub for reverse control.")
                        .font(.caption)
                        .foregroundColor(.secondary)
                }
            }
            .padding(.vertical, 4)
        }
    }

    private var statusTitle: String {
        switch viewModel.telemetry.state {
        case .idle: return "Idle"
        case .connecting: return "Connecting to Hub…"
        case .streaming: return "Streaming Live"
        case .pausedHidden: return "Paused (Tile Hidden · 0 bps)"
        case .error: return "Broadcast Error"
        }
    }

    private var statusIcon: String {
        switch viewModel.telemetry.state {
        case .idle: return "dot.radiowaves.left.and.right"
        case .connecting: return "network"
        case .streaming: return "record.circle.fill"
        case .pausedHidden: return "pause.circle.fill"
        case .error: return "exclamationmark.triangle.fill"
        }
    }

    private var statusColor: Color {
        switch viewModel.telemetry.state {
        case .idle: return .secondary
        case .connecting: return .blue
        case .streaming: return .green
        case .pausedHidden: return .orange
        case .error: return .red
        }
    }
}

private struct AboutLicenseSheet: View {
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        NavigationStack {
            ScrollView {
                VStack(alignment: .leading, spacing: 14) {
                    Text("LumeCast for iOS")
                        .font(.title2.bold())
                    Text("Open-source ReplayKit screen broadcast companion for LumeWorkspace.")
                        .font(.subheadline)
                        .foregroundColor(.secondary)

                    Divider()

                    Group {
                        Text("Protocol & Security")
                            .font(.headline)
                        Text("• Control transport: TLS 1.3 with pinned Hub Ed25519 SPKI verification and zero plaintext fallback.\n• Contract 3 (TileControlBus NDJSON v1) with kind: \"ios\", 1.25 s heartbeat watchdog, and strict 0 bps pause when hidden.\n• Media framing: 44-byte big-endian LAU1 Annex-B access units over TCP or MTU-safe UDP with VideoToolbox hardware H.264/H.265 encoding.\n• View-Only boundary: software input events are rejected with source_unavailable; reverse control requires a Hub-bound physical ESP-HID bridge.")
                            .font(.footnote)
                    }

                    Divider()

                    Group {
                        Text("License — GPL-3.0-only")
                            .font(.headline)
                        Text("SPDX-License-Identifier: GPL-3.0-only\n\nLumeCast is part of LumeWorkspace and is licensed exclusively under the GNU General Public License, version 3 (GPL-3.0-only). This program comes with ABSOLUTELY NO WARRANTY. You are free to redistribute and/or modify it under the terms of the GNU General Public License v3.0 as published by the Free Software Foundation.\n\nSee LICENSE and THIRD_PARTY_NOTICES.md in the LumeWorkspace repository for full license text and third-party attributions.")
                            .font(.footnote)
                    }
                }
                .padding()
            }
            .navigationTitle("About & License")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .confirmationAction) {
                    Button("Done") { dismiss() }
                }
            }
        }
    }
}
