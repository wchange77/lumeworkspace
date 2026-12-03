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
    @Published var mediaTransportMode: LumeMediaTransportMode = .hubTLS
    @Published var codec: LumePreferredCodec = .h264

    enum ErrorContext {
        case pairing
        case keychain
        case saveSettings
    }

    @Published var isPairing: Bool = false
    @Published var errorMessage: String?
    @Published var statusBanner: String?
    @Published var showLicenseSheet: Bool = false
    @Published var showUnpairConfirmation: Bool = false
    @Published var successHapticCount: Int = 0
    @Published var unpairHapticCount: Int = 0

    private let store: LumeSharedStore

    var validatedAUPort: UInt16? {
        Self.parseValidPort(auPortText)
    }

    var portValidationError: String? {
        validatedAUPort == nil ? "Enter a port between 1 and 65535." : nil
    }

    var hasRequiredPairingInputs: Bool {
        switch inputMode {
        case .uri:
            return !uriInput.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
        case .manual:
            return !manualAddress.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
                && !manualCode.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
                && !manualPin.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
        }
    }

    var canPairWithHub: Bool {
        !isPairing && hasRequiredPairingInputs && (mediaTransportMode == .hubTLS || validatedAUPort != nil)
    }

    var pairingGuidance: String? {
        guard !isPairing, !hasRequiredPairingInputs else { return nil }
        switch inputMode {
        case .uri:
            return "Paste a lume://pair link from your Hub to enable pairing."
        case .manual:
            return "Enter the Hub address, 6-digit code, and 64-character pin to enable pairing."
        }
    }

    var canSaveStreamPreferences: Bool {
        pairedConfig != nil && (mediaTransportMode == .hubTLS || validatedAUPort != nil)
    }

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
            mediaTransportMode = cfg.mediaTransportMode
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
        statusBanner = nil
        if let text = UIPasteboard.general.string?.trimmingCharacters(in: .whitespacesAndNewlines), !text.isEmpty {
            uriInput = text
            errorMessage = nil
        } else {
            errorMessage = "Clipboard is empty. Copy the lume://pair link from your Hub and try again."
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
            errorMessage = Self.userFacingErrorMessage(for: error, context: .pairing)
            return
        }

        let chosenMode = mediaTransportMode
        let validPort: UInt16
        if chosenMode == .hubTLS {
            validPort = validatedAUPort ?? LumeSharedConfig.defaultAUPort
        } else {
            guard let parsedPort = validatedAUPort else {
                errorMessage = "Enter a media port between 1 and 65535 before pairing."
                return
            }
            validPort = parsedPort
        }

        let label = LumeControlProtocol.AttachMessage.sanitizeLabel(deviceLabel)
        let chosenTransport: LumeAUTransport = (chosenMode == .directUDP) ? .udp : .tcp
        let chosenCodec = codec

        let clientIdentity: LumeSharedStore.ClientTLSIdentity
        do {
            clientIdentity = try store.loadOrCreateClientTLSIdentity()
        } catch {
            errorMessage = Self.userFacingErrorMessage(for: error, context: .keychain)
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
                    clientIdentity: clientIdentity
                )
                let tileID = LumePairedHubConfig.deriveStableTileID(deviceIDHex: result.deviceID)
                let config = try LumePairedHubConfig(
                    hubAddresses: result.hubAddresses,
                    hubPin: result.hubPin,
                    deviceID: result.deviceID,
                    deviceLabel: result.deviceLabel,
                    tileID: tileID,
                    auPort: validPort,
                    auTransport: chosenTransport,
                    mediaTransportMode: chosenMode,
                    codec: chosenCodec
                )
                try self.store.savePairedConfig(config)
                self.pairedConfig = config
                self.deviceLabel = config.deviceLabel
                self.auPortText = String(config.auPort)
                self.mediaTransportMode = config.mediaTransportMode
                self.manualPin = ""
                self.statusBanner = "Paired with Hub (TLS 1.3 mTLS verified · zero-ADB /v1/media ready)."
                self.successHapticCount += 1
            } catch {
                self.errorMessage = Self.userFacingErrorMessage(for: error, context: .pairing)
            }
        }
    }

    func saveStreamPreferences() {
        guard var cfg = pairedConfig else { return }
        let validPort: UInt16
        if mediaTransportMode == .hubTLS {
            validPort = validatedAUPort ?? cfg.auPort
        } else {
            guard let parsedPort = validatedAUPort else {
                statusBanner = nil
                errorMessage = "Enter a media port between 1 and 65535 before saving."
                return
            }
            validPort = parsedPort
        }
        cfg.auPort = validPort
        cfg.mediaTransportMode = mediaTransportMode
        cfg.auTransport = (mediaTransportMode == .directUDP) ? .udp : .tcp
        cfg.codec = codec
        cfg.deviceLabel = LumeControlProtocol.AttachMessage.sanitizeLabel(deviceLabel)
        do {
            try store.savePairedConfig(cfg)
            pairedConfig = cfg
            deviceLabel = cfg.deviceLabel
            auPortText = String(cfg.auPort)
            statusBanner = "Stream settings saved. Changes apply on your next broadcast."
            errorMessage = nil
            successHapticCount += 1
        } catch {
            statusBanner = nil
            errorMessage = Self.userFacingErrorMessage(for: error, context: .saveSettings)
        }
    }

    func unpairHub() {
        store.unpair()
        pairedConfig = nil
        telemetry = .idle
        mediaTransportMode = .hubTLS
        uriInput = ""
        manualCode = ""
        manualPin = ""
        errorMessage = nil
        statusBanner = "Unpaired from Hub and deleted this device's pairing key."
        unpairHapticCount += 1
    }

    static func parseValidPort(_ raw: String) -> UInt16? {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty,
              trimmed.unicodeScalars.allSatisfy({ $0.value >= 48 && $0.value <= 57 }),
              let value = UInt16(trimmed),
              value >= 1 else {
            return nil
        }
        return value
    }

    static func userFacingErrorMessage(for error: Error, context: ErrorContext) -> String {
        if let parseError = error as? LumePairURI.ParseError {
            switch parseError {
            case .invalidURI:
                return "Invalid pairing link. Copy the full lume://pair URI from your Hub and try again."
            case .invalidCode:
                return "Pairing code must be 6 digits. Check the code shown on your Hub."
            case .invalidPin:
                return "Hub pin must be 64 hexadecimal characters. Re-copy it from your Hub."
            case .invalidAddressCount:
                return "Enter between 1 and 8 Hub host:port addresses."
            case .invalidOrDuplicateAddress:
                return "Check the Hub address format (for example, hub.local:8443) and remove duplicates."
            }
        }
        if let storeError = error as? LumeSharedStoreError {
            switch storeError {
            case .keychainFailure:
                return "Could not access the device Keychain. Unlock your device and try again."
            case .corruptedKeyMaterial:
                return "This device's pairing key could not be read. Unpair or reinstall LumeCast to reset it."
            }
        }
        if let sessionError = error as? LumeHubSessionError {
            switch sessionError {
            case .invalidAddress:
                return "Hub address is invalid. Check the host and port and try again."
            case .tlsVerificationFailed, .pairingConfirmationMismatch:
                return "Hub security pin did not match. Start a fresh pairing window on your Hub and try again."
            case .timeout, .heartbeatTimeout:
                return "Timed out reaching the Hub. Confirm both devices are on the same network and try again."
            case .connectionFailed:
                return "Could not reach the Hub. Make sure the Hub is running on the same network."
            case .pairingDenied(let code):
                if code == 401 || code == 403 || code == 410 {
                    return "Pairing code was rejected or expired. Generate a new code on your Hub and try again."
                }
                return "Hub declined pairing (HTTP \(code)). Start a new pairing window on your Hub and try again."
            case .httpProtocolError, .upgradeRejected, .attachRejected, .controlFrameTooLarge, .protocolViolation:
                return "Unexpected response from the Hub. Confirm LumeCast and the Hub are up to date and try again."
            }
        }
        switch context {
        case .pairing:
            return "Pairing did not complete. Check the Hub address, code, and network connection, then try again."
        case .keychain:
            return "Could not prepare this device's pairing key. Unlock your device and try again."
        case .saveSettings:
            return "Could not save stream settings. Please try again."
        }
    }

    static func shortFingerprint(_ hex: String) -> String {
        guard hex.count >= 16 else { return hex }
        return "\(hex.prefix(8))…\(hex.suffix(8))"
    }
}

struct ContentView: View {
    private enum Field: Hashable {
        case uriInput
        case manualAddress
        case manualCode
        case manualPin
        case deviceLabel
        case auPort
    }

    @ObservedObject var viewModel: LumeCastViewModel
    @Environment(\.scenePhase) private var scenePhase
    @Environment(\.dynamicTypeSize) private var dynamicTypeSize
    @FocusState private var focusedField: Field?
    @State private var showAdvancedStreamOptions = false

    private var shouldPollTelemetry: Bool {
        scenePhase == .active && viewModel.pairedConfig != nil
    }

    private var isBroadcastActive: Bool {
        viewModel.telemetry.state == .streaming || viewModel.telemetry.state == .pausedHidden
    }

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
            .scrollDismissesKeyboard(.interactively)
            .navigationTitle("LumeCast")
            .toolbar {
                ToolbarItem(placement: .navigationBarTrailing) {
                    Button {
                        focusedField = nil
                        viewModel.showLicenseSheet = true
                    } label: {
                        Image(systemName: "info.circle")
                    }
                    .accessibilityLabel("About and GPL-3.0 License")
                }
                ToolbarItemGroup(placement: .keyboard) {
                    Spacer()
                    Button("Done") {
                        focusedField = nil
                    }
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
                Text("This clears the saved Hub pin and deletes this device's Keychain TLS identity key.")
            }
            .modifier(
                SensoryFeedbackModifier(
                    successTrigger: viewModel.successHapticCount,
                    unpairTrigger: viewModel.unpairHapticCount
                )
            )
            .modifier(
                OnChangeCompatModifier(value: scenePhase) { newPhase in
                    if newPhase == .active, viewModel.pairedConfig != nil {
                        viewModel.refreshTelemetry()
                    }
                }
            )
            .modifier(
                OnChangeCompatModifier(value: viewModel.inputMode) { _ in
                    focusedField = nil
                    viewModel.errorMessage = nil
                }
            )
            .modifier(
                OnChangeCompatModifier(value: showAdvancedStreamOptions) { expanded in
                    if !expanded {
                        focusedField = nil
                    }
                }
            )
            .task(id: shouldPollTelemetry) {
                guard shouldPollTelemetry else { return }
                while !Task.isCancelled {
                    do {
                        try await Task.sleep(for: .seconds(1))
                    } catch {
                        break
                    }
                    guard !Task.isCancelled else { break }
                    viewModel.refreshTelemetry()
                }
            }
        }
    }

    private var statusHeaderSection: some View {
        Section("Broadcast Status") {
            if dynamicTypeSize.isAccessibilitySize {
                VStack(alignment: .leading, spacing: 8) {
                    statusHeaderTitle
                    pairingStatusBadge
                }
            } else {
                HStack {
                    statusHeaderTitle
                    Spacer(minLength: 8)
                    pairingStatusBadge
                }
            }

            if viewModel.telemetry.state != .idle {
                LabeledContent("Visibility", value: viewModel.telemetry.visibility.rawValue)
                if viewModel.telemetry.encodedWidth > 0 && viewModel.telemetry.encodedHeight > 0 {
                    LabeledContent("Stream") {
                        Text("\(viewModel.telemetry.encodedWidth)×\(viewModel.telemetry.encodedHeight) (\(viewModel.telemetry.rotation)°) · \(viewModel.telemetry.codec.uppercased())")
                            .monospacedDigit()
                    }
                }
                LabeledContent("Send Completed") {
                    Text("\(viewModel.telemetry.framesCompleted) frames (\(viewModel.telemetry.keyFramesCompleted) IDR) · \(ByteCountFormatter.string(fromByteCount: Int64(min(viewModel.telemetry.bytesCompleted, UInt64(Int64.max))), countStyle: .binary))")
                        .monospacedDigit()
                }
                if viewModel.telemetry.framesQueued > 0
                    || viewModel.telemetry.framesDropped > 0
                    || viewModel.telemetry.framesFailed > 0
                    || viewModel.telemetry.inFlightFrames > 0 {
                    LabeledContent("Pipeline") {
                        Text("\(viewModel.telemetry.framesQueued) queued · \(viewModel.telemetry.framesDropped) dropped · \(viewModel.telemetry.framesFailed) failed · \(viewModel.telemetry.inFlightFrames) in-flight")
                            .monospacedDigit()
                    }
                }
            }

            if let lastErr = viewModel.telemetry.lastError, !lastErr.isEmpty {
                Text("Broadcast: \(lastErr)")
                    .font(.footnote)
                    .foregroundStyle(.red)
            }
            if let err = viewModel.errorMessage {
                Text(err)
                    .font(.footnote)
                    .foregroundStyle(.red)
            }
            if let banner = viewModel.statusBanner {
                Text(banner)
                    .font(.footnote)
                    .foregroundStyle(.secondary)
            }
        }
    }

    private var statusHeaderTitle: some View {
        Label(statusTitle, systemImage: statusIcon)
            .foregroundStyle(statusColor)
            .font(.headline)
    }

    private var pairingStatusBadge: some View {
        Text(viewModel.pairedConfig != nil ? "Paired" : "Unpaired")
            .font(.caption.weight(.semibold))
            .padding(.horizontal, 8)
            .padding(.vertical, 4)
            .background((viewModel.pairedConfig != nil ? Color.green : Color.secondary).opacity(0.15))
            .foregroundStyle(viewModel.pairedConfig != nil ? .green : .secondary)
            .clipShape(Capsule())
            .fixedSize(horizontal: true, vertical: false)
    }

    private var broadcastSection: some View {
        let pickerLabel = isBroadcastActive ? "Stop Screen Broadcast" : "Start Screen Broadcast"
        let pickerHint = "Opens the iOS broadcast picker for LumeCast."
        return Section("Screen Broadcast") {
            Group {
                if dynamicTypeSize.isAccessibilitySize {
                    VStack(alignment: .leading, spacing: 12) {
                        broadcastPickerControl(label: pickerLabel, hint: pickerHint)
                        broadcastCopy
                    }
                } else {
                    HStack(spacing: 16) {
                        broadcastPickerControl(label: pickerLabel, hint: pickerHint)
                        broadcastCopy
                    }
                }
            }
            .padding(.vertical, 4)
        }
    }

    private func broadcastPickerControl(label: String, hint: String) -> some View {
        ZStack {
            RoundedRectangle(cornerRadius: 14, style: .continuous)
                .fill(Color(uiColor: .tertiarySystemFill))
                .frame(width: 56, height: 56)
            BroadcastPickerRepresentable(
                showsMicrophoneButton: false,
                tintColor: isBroadcastActive ? .systemRed : .tintColor,
                controlSize: 56,
                accessibilityLabel: label,
                accessibilityHint: hint
            )
            .frame(width: 56, height: 56)
            .accessibilityLabel(label)
            .accessibilityHint(hint)
        }
    }

    private var broadcastCopy: some View {
        VStack(alignment: .leading, spacing: 4) {
            Text(isBroadcastActive ? "Broadcast Active" : "Start or Stop Broadcast")
                .font(.headline)
            Text("Tap the system broadcast icon to start or stop streaming this screen to your paired LumeWorkspace Hub. Output pauses to 0 bps whenever the tile is hidden.")
                .font(.caption)
                .foregroundStyle(.secondary)
        }
    }

    private func pairedHubSection(_ cfg: LumePairedHubConfig) -> some View {
        Section("Paired Hub (TLS 1.3 Pinned)") {
            LabeledContent("Addresses", value: cfg.hubAddresses.joined(separator: ", "))
            LabeledContent("Hub Ed25519 Pin", value: LumeCastViewModel.shortFingerprint(cfg.hubPin))
            LabeledContent("Device Key ID", value: LumeCastViewModel.shortFingerprint(cfg.deviceID))
            LabeledContent("Tile ID") {
                Text(String(cfg.tileID))
                    .monospacedDigit()
            }

            Button(role: .destructive) {
                focusedField = nil
                viewModel.showUnpairConfirmation = true
            } label: {
                Label("Unpair Hub", systemImage: "trash")
            }
        }
    }

    private var streamOptionsSection: some View {
        Section {
            DisclosureGroup("Advanced Stream Options", isExpanded: $showAdvancedStreamOptions) {
                TextField("Device Label", text: $viewModel.deviceLabel)
                    .textInputAutocapitalization(.words)
                    .submitLabel(.done)
                    .focused($focusedField, equals: .deviceLabel)
                Picker("Media Path", selection: $viewModel.mediaTransportMode) {
                    ForEach(LumeMediaTransportMode.allCases, id: \.self) { mode in
                        Text(mode.displayName).tag(mode)
                    }
                }
                if viewModel.mediaTransportMode != .hubTLS {
                    portInputRow
                }
                Picker("Video Codec", selection: $viewModel.codec) {
                    ForEach(LumePreferredCodec.allCases, id: \.self) { item in
                        Text(item.displayName).tag(item)
                    }
                }
                Button("Save Stream Settings") {
                    focusedField = nil
                    viewModel.saveStreamPreferences()
                }
                .disabled(!viewModel.canSaveStreamPreferences)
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
                    .focused($focusedField, equals: .uriInput)

                Button {
                    focusedField = nil
                    viewModel.pasteURIFromClipboard()
                } label: {
                    Label("Paste lume://pair URI", systemImage: "doc.on.clipboard")
                }
            } else {
                TextField("Hub host:port (e.g. hub.local:8443)", text: $viewModel.manualAddress)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled(true)
                    .keyboardType(.URL)
                    .submitLabel(.next)
                    .focused($focusedField, equals: .manualAddress)
                    .onSubmit {
                        focusedField = .manualCode
                    }
                TextField("6-digit one-time pairing code", text: $viewModel.manualCode)
                    .keyboardType(.numberPad)
                    .textContentType(.oneTimeCode)
                    .font(.body.monospaced())
                    .focused($focusedField, equals: .manualCode)
                TextField("64-hex Hub Ed25519 SPKI pin", text: $viewModel.manualPin, axis: .vertical)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled(true)
                    .font(.footnote.monospaced())
                    .lineLimit(2...3)
                    .focused($focusedField, equals: .manualPin)
            }

            TextField("Device Label", text: $viewModel.deviceLabel)
                .textInputAutocapitalization(.words)
                .submitLabel(.done)
                .focused($focusedField, equals: .deviceLabel)
            Picker("Video Codec", selection: $viewModel.codec) {
                ForEach(LumePreferredCodec.allCases, id: \.self) { item in
                    Text(item.displayName).tag(item)
                }
            }

            Button {
                focusedField = nil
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
            .disabled(!viewModel.canPairWithHub)

            if let guidance = viewModel.pairingGuidance {
                Text(guidance)
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            Text("One-time 6-digit pairing codes are never saved to disk. Only the Hub's public Ed25519 pin and your device-local Keychain key are retained.")
                .font(.caption)
                .foregroundStyle(.secondary)
        }
    }

    private var portInputRow: some View {
        VStack(alignment: .leading, spacing: 6) {
            if dynamicTypeSize.isAccessibilitySize {
                Text("LAU1 Media Port")
                portTextField(alignment: .leading)
            } else {
                HStack(spacing: 12) {
                    Text("LAU1 Media Port")
                    Spacer(minLength: 12)
                    portTextField(alignment: .trailing)
                }
            }
            if let portError = viewModel.portValidationError {
                Text(portError)
                    .font(.caption)
                    .foregroundStyle(.red)
            }
        }
    }

    private func portTextField(alignment: TextAlignment) -> some View {
        TextField("5000", text: $viewModel.auPortText)
            .keyboardType(.numberPad)
            .multilineTextAlignment(alignment)
            .monospacedDigit()
            .frame(minWidth: 72)
            .focused($focusedField, equals: .auPort)
            .accessibilityLabel("LAU1 Media Port")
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

private struct SensoryFeedbackModifier: ViewModifier {
    let successTrigger: Int
    let unpairTrigger: Int

    func body(content: Content) -> some View {
        if #available(iOS 17.0, *) {
            content
                .sensoryFeedback(.success, trigger: successTrigger)
                .sensoryFeedback(.warning, trigger: unpairTrigger)
        } else {
            content
        }
    }
}

private struct OnChangeCompatModifier<Value: Equatable>: ViewModifier {
    let value: Value
    let action: (Value) -> Void

    func body(content: Content) -> some View {
        if #available(iOS 17.0, *) {
            content.onChange(of: value) { _, newValue in
                action(newValue)
            }
        } else {
            content.onChange(of: value, perform: action)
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
