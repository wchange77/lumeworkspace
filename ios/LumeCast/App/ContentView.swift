// SPDX-License-Identifier: GPL-3.0-only

import CryptoKit
import SwiftUI
import UIKit

@MainActor
final class LumeCastViewModel: ObservableObject {
    enum PairInputMode: String, CaseIterable, Identifiable {
        case uri
        case manual
        var id: String { rawValue }
    }

    @Published var pairedConfig: LumePairedHubConfig?
    @Published var telemetry: LumeBroadcastTelemetry = .idle

    // Ephemeral pairing inputs — pairing code is NEVER persisted to disk.
    @Published var discoveredHubs: [DiscoveredHub] = []
    @Published var isScanningForHubs: Bool = false
    @Published private var explicitSelectedHubID: String?
    @Published var pakeCode: String = ""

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
    @Published var showScanner: Bool = false
    /// A parsed link waiting for the user to check its code against the box.
    @Published var pendingPairURI: LumePairURI?
    /// A link that arrived while another sheet was up; reviewed once that sheet has closed.
    private var deferredLink: String?
    @Published var successHapticCount: Int = 0
    @Published var unpairHapticCount: Int = 0

    private let store: LumeSharedStore
    private let discovery = LanHubDiscovery(callbackQueue: .main)
    private var scanIndicatorTask: Task<Void, Never>?

    /// Auto-selects the lone Hub when exactly 1 pairing Hub is discovered;
    /// requires explicit user selection when multiple Hubs are discovered.
    var selectedDiscoveredHub: DiscoveredHub? {
        if discoveredHubs.count == 1 {
            return discoveredHubs[0]
        }
        guard let explicitSelectedHubID else { return nil }
        return discoveredHubs.first { $0.id == explicitSelectedHubID }
    }

    var canConnectWithCode: Bool {
        !isPairing
            && selectedDiscoveredHub != nil
            && Self.sanitizedSixDigitCode(pakeCode).count == LumePairURI.codeLength
    }

    var validatedAUPort: UInt16? {
        Self.parseValidPort(auPortText)
    }

    var portValidationError: String? {
        validatedAUPort == nil ? String(localized: "Enter a port from 1 to 65535.") : nil
    }

    var hasRequiredPairingInputs: Bool {
        switch inputMode {
        case .uri:
            return !uriInput.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
        case .manual:
            return !manualAddress.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
                && !manualCode.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
        }
    }

    var canPairWithHub: Bool {
        !isPairing && hasRequiredPairingInputs && (mediaTransportMode == .hubTLS || validatedAUPort != nil)
    }

    var pairingGuidance: LocalizedStringKey? {
        guard !isPairing, !hasRequiredPairingInputs else { return nil }
        switch inputMode {
        case .uri:
            return "Paste a lume://pair link to enable Pair."
        case .manual:
            return "Enter the box address and the 6-digit code to enable Pair."
        }
    }

    var canSaveStreamPreferences: Bool {
        pairedConfig != nil && (mediaTransportMode == .hubTLS || validatedAUPort != nil)
    }

    init(store: LumeSharedStore = LumeSharedStore()) {
        self.store = store
        reloadFromStore()
    }

    deinit {
        scanIndicatorTask?.cancel()
        discovery.stop()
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

    func startDiscovery() {
        guard pairedConfig == nil else {
            stopDiscovery()
            return
        }
        scanIndicatorTask?.cancel()
        isScanningForHubs = true
        discovery.start { [weak self] hubs in
            Task { @MainActor [weak self] in
                self?.handleDiscoveredHubs(hubs)
            }
        }
        scanIndicatorTask = Task { [weak self] in
            do {
                try await Task.sleep(for: .seconds(4))
            } catch {
                return
            }
            guard let self, !Task.isCancelled else { return }
            self.isScanningForHubs = false
        }
    }

    func rescanForHubs() {
        guard pairedConfig == nil, !isPairing else { return }
        errorMessage = nil
        statusBanner = nil
        explicitSelectedHubID = nil
        discoveredHubs = []
        startDiscovery()
    }

    func stopDiscovery() {
        scanIndicatorTask?.cancel()
        scanIndicatorTask = nil
        isScanningForHubs = false
        discovery.stop()
    }

    func selectDiscoveredHub(_ hub: DiscoveredHub) {
        explicitSelectedHubID = hub.id
        errorMessage = nil
    }

    private func handleDiscoveredHubs(_ hubs: [DiscoveredHub]) {
        guard pairedConfig == nil else { return }
        discoveredHubs = hubs
        if let selectedID = explicitSelectedHubID,
           !hubs.contains(where: { $0.id == selectedID }) {
            explicitSelectedHubID = nil
        }
    }

    func pairWithDiscoveredHub() {
        guard !isPairing, pairedConfig == nil else { return }
        errorMessage = nil
        statusBanner = nil

        guard let hub = selectedDiscoveredHub else {
            errorMessage = String(localized: "Select a discovered box first.")
            return
        }
        let code = Self.sanitizedSixDigitCode(pakeCode)
        guard code.count == LumePairURI.codeLength else {
            errorMessage = String(localized: "The pairing code must be 6 digits. Check the code on the box.")
            return
        }

        pairWithCode(host: hub.host, port: hub.port, code: code, clearManualFields: false)
    }

    private func pairWithCode(host: String, port: UInt16, code: String, clearManualFields: Bool) {
        guard !isPairing, pairedConfig == nil else { return }
        errorMessage = nil
        statusBanner = nil

        let label = LumeControlProtocol.AttachMessage.sanitizeLabel(deviceLabel)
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
                self.pakeCode = ""
                if clearManualFields {
                    self.manualCode = ""
                }
                self.isPairing = false
            }
            do {
                let result = try await LumePairingClient.enrollWithCode(
                    host: host,
                    port: port,
                    code: code,
                    label: label,
                    clientIdentity: clientIdentity
                )
                let tileID = LumePairedHubConfig.deriveStableTileID(deviceIDHex: result.deviceID)
                let config = try LumePairedHubConfig(
                    hubAddresses: result.hubAddresses,
                    hubPin: result.hubPin,
                    deviceID: result.deviceID,
                    deviceLabel: result.deviceLabel,
                    tileID: tileID,
                    auPort: LumeSharedConfig.defaultAUPort,
                    auTransport: .tcp,
                    mediaTransportMode: .hubTLS,
                    codec: chosenCodec
                )
                try self.store.savePairedConfig(config)
                self.stopDiscovery()
                self.discoveredHubs = []
                self.explicitSelectedHubID = nil
                self.pairedConfig = config
                self.deviceLabel = config.deviceLabel
                self.auPortText = String(config.auPort)
                self.mediaTransportMode = config.mediaTransportMode
                if clearManualFields {
                    self.manualPin = ""
                }
                self.statusBanner = String(localized: "Paired. You can start casting now.")
                self.successHapticCount += 1
            } catch {
                self.errorMessage = Self.userFacingErrorMessage(for: error, context: .pairing)
            }
        }
    }

    static func sanitizedSixDigitCode(_ raw: String) -> String {
        let digits = raw.unicodeScalars.filter { $0.value >= 48 && $0.value <= 57 }
        return String(String.UnicodeScalarView(digits.prefix(LumePairURI.codeLength)))
    }

    /// The system Camera opens `lume://pair` links here. Any app or web page can open one too,
    /// so the user always checks the code against the box before pairing.
    func handleIncomingURL(_ url: URL) {
        let raw = url.absoluteString
        guard raw.lowercased().hasPrefix("lume://pair?") else { return }
        // SwiftUI shows one sheet at a time: close the open one, then review the link.
        if showLicenseSheet || showScanner {
            deferredLink = raw
            showLicenseSheet = false
            showScanner = false
            return
        }
        reviewPairingLink(raw)
    }

    func reviewDeferredLink() {
        guard let raw = deferredLink else { return }
        deferredLink = nil
        reviewPairingLink(raw)
    }

    func handleScannedLink(_ raw: String) {
        reviewPairingLink(raw)
    }

    /// Called by the system Paste button, so iOS does not ask for paste permission.
    /// Clipboard contents are never logged.
    func handlePastedText(_ strings: [String]) {
        statusBanner = nil
        if let text = strings.first?.trimmingCharacters(in: .whitespacesAndNewlines), !text.isEmpty {
            reviewPairingLink(text)
        } else {
            errorMessage = String(localized: "The clipboard is empty. Copy a lume://pair link first.")
        }
    }

    private func reviewPairingLink(_ raw: String) {
        statusBanner = nil
        // A link must never replace the box this iPhone is paired with.
        guard pairedConfig == nil else {
            errorMessage = String(localized: "This iPhone is already paired with a box. To pair with another box, forget this one first.")
            return
        }
        guard !isPairing else { return }
        do {
            // The link is only kept for the confirm sheet; nothing is filled in until the user confirms.
            let parsed = try LumePairURI.parse(raw)
            errorMessage = nil
            pendingPairURI = parsed
        } catch {
            pendingPairURI = nil
            errorMessage = Self.userFacingErrorMessage(for: error, context: .pairing)
        }
    }

    func confirmPendingPairing() {
        guard let parsed = pendingPairURI else { return }
        pendingPairURI = nil
        guard pairedConfig == nil else { return }
        pair(with: parsed)
    }

    func pairWithHub() {
        errorMessage = nil
        statusBanner = nil

        do {
            switch inputMode {
            case .uri:
                let parsedURI = try LumePairURI.parse(uriInput)
                pair(with: parsedURI)
            case .manual:
                switch try LumePairURI.resolveManualPairing(
                    addressInput: manualAddress,
                    codeInput: manualCode,
                    pinInput: manualPin
                ) {
                case .pinnedURI(let parsedURI):
                    pair(with: parsedURI)
                case .pake(let endpoint, let code):
                    pairWithCode(
                        host: endpoint.host,
                        port: endpoint.port,
                        code: code,
                        clearManualFields: true
                    )
                }
            }
        } catch {
            errorMessage = Self.userFacingErrorMessage(for: error, context: .pairing)
        }
    }

    private func pair(with parsedURI: LumePairURI) {
        guard !isPairing, pairedConfig == nil else { return }
        errorMessage = nil
        statusBanner = nil

        let chosenMode = mediaTransportMode
        let validPort: UInt16
        if chosenMode == .hubTLS {
            validPort = validatedAUPort ?? LumeSharedConfig.defaultAUPort
        } else {
            guard let parsedPort = validatedAUPort else {
                errorMessage = String(localized: "Enter a media port from 1 to 65535 before pairing.")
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
                self.stopDiscovery()
                self.discoveredHubs = []
                self.explicitSelectedHubID = nil
                self.pairedConfig = config
                self.deviceLabel = config.deviceLabel
                self.auPortText = String(config.auPort)
                self.mediaTransportMode = config.mediaTransportMode
                self.manualPin = ""
                self.statusBanner = String(localized: "Paired. You can start casting now.")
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
                errorMessage = String(localized: "Enter a media port from 1 to 65535 before saving.")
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
            statusBanner = String(localized: "Saved. Changes apply the next time you start casting.")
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
        pakeCode = ""
        uriInput = ""
        manualCode = ""
        manualPin = ""
        discoveredHubs = []
        explicitSelectedHubID = nil
        errorMessage = nil
        statusBanner = String(localized: "Forgot the box and deleted this iPhone's pairing key.")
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
                return String(localized: "This is not a valid pairing link. Scan the code on the box again.")
            case .invalidCode:
                return String(localized: "The pairing code must be 6 digits. Check the code on the box.")
            case .invalidPin:
                return String(localized: "The box fingerprint must be 64 hexadecimal characters.")
            case .invalidAddressCount:
                return String(localized: "Enter 1 to 8 box addresses, as host:port.")
            case .invalidOrDuplicateAddress:
                return String(localized: "Check the box address (for example, lumebox.local:8443) and remove duplicates.")
            }
        }
        if let storeError = error as? LumeSharedStoreError {
            switch storeError {
            case .keychainFailure:
                return String(localized: "Could not open the Keychain. Unlock your iPhone and try again.")
            case .corruptedKeyMaterial:
                return String(localized: "This iPhone's pairing key could not be read. Forget the box or reinstall LumeCast to reset it.")
            }
        }
        if let pakeError = error as? Spake2P256.Spake2Error {
            switch pakeError {
            case .invalidPairingCode:
                return String(localized: "The pairing code must be 6 digits. Check the code on the box.")
            case .macVerificationFailed:
                return String(localized: "The 6-digit code did not match this box. Check the code on the box and try again.")
            default:
                return String(localized: "The box sent an unexpected reply. Update LumeCast and the box, then try again.")
            }
        }
        if let sessionError = error as? LumeHubSessionError {
            switch sessionError {
            case .invalidAddress:
                return String(localized: "The box address is not valid. Check the host and port.")
            case .tlsVerificationFailed, .pairingConfirmationMismatch:
                return String(localized: "Could not verify this box's identity. Show a new pairing code on the box and try again.")
            case .pakeAuthenticationFailed:
                return String(localized: "The 6-digit code did not match this box. Check the code on the box and try again.")
            case .redirectRejected:
                return String(localized: "The box returned an unexpected redirect and pairing was stopped for safety.")
            case .timeout, .heartbeatTimeout:
                return String(localized: "The box did not answer in time. Check that the iPhone and the box are on the same network.")
            case .connectionFailed:
                return String(localized: "Could not reach the box. Check that it is on and on the same network.")
            case .pairingDenied(let code):
                if code == 429 {
                    return String(localized: "Too many pairing attempts. Wait a moment or show a new pairing code on the box.")
                }
                if code == 401 || code == 403 || code == 410 {
                    return String(localized: "The code was refused or has expired. Show a new pairing code on the box and try again.")
                }
                return String(localized: "The box declined pairing (HTTP \(code)). Show a new pairing code on the box and try again.")
            case .httpProtocolError, .upgradeRejected, .attachRejected, .controlFrameTooLarge, .protocolViolation:
                return String(localized: "The box sent an unexpected reply. Update LumeCast and the box, then try again.")
            }
        }
        switch context {
        case .pairing:
            return String(localized: "Pairing did not finish. Check the code and the network, then try again.")
        case .keychain:
            return String(localized: "Could not prepare this iPhone's pairing key. Unlock your iPhone and try again.")
        case .saveSettings:
            return String(localized: "Could not save the settings. Try again.")
        }
    }

    static func shortFingerprint(_ hex: String) -> String {
        guard hex.count >= 16 else { return hex }
        return "\(hex.prefix(8))…\(hex.suffix(8))"
    }

    /// "482913" -> "482 913", matching how the box shows the code.
    static func groupedCode(_ code: String) -> String {
        guard code.count == 6 else { return code }
        return "\(code.prefix(3)) \(code.suffix(3))"
    }
}

struct ContentView: View {
    private enum Field: Hashable {
        case pakeCode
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
    @State private var showManualPairing = false
    @State private var scannedLink: String?

    private var shouldPollTelemetry: Bool {
        scenePhase == .active && viewModel.pairedConfig != nil
    }

    private var shouldDiscoverHubs: Bool {
        scenePhase == .active && viewModel.pairedConfig == nil
    }

    private var isBroadcastActive: Bool {
        viewModel.telemetry.state == .streaming || viewModel.telemetry.state == .pausedHidden
    }

    var body: some View {
        NavigationStack {
            List {
                if let cfg = viewModel.pairedConfig {
                    broadcastSection
                    feedbackSection
                    controlBoundarySection
                    pairedHubSection(cfg)
                    streamOptionsSection
                } else {
                    pairingSection
                    feedbackSection
                    manualPairingSection
                    controlBoundarySection
                }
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
                    .accessibilityLabel(Text("About and license"))
                    .accessibilityIdentifier("about")
                }
                ToolbarItemGroup(placement: .keyboard) {
                    Spacer()
                    Button("Done") {
                        focusedField = nil
                    }
                }
            }
            .sheet(isPresented: $viewModel.showLicenseSheet, onDismiss: viewModel.reviewDeferredLink) {
                AboutLicenseSheet()
            }
            .fullScreenCover(isPresented: $viewModel.showScanner, onDismiss: {
                // Open the confirm sheet only after the camera cover has gone.
                if let link = scannedLink {
                    scannedLink = nil
                    viewModel.handleScannedLink(link)
                }
                viewModel.reviewDeferredLink()
            }) {
                PairingScannerView { link in
                    scannedLink = link
                }
            }
            .sheet(item: $viewModel.pendingPairURI) { uri in
                PairConfirmSheet(uri: uri) {
                    viewModel.confirmPendingPairing()
                }
            }
            .alert("Forget this box?", isPresented: $viewModel.showUnpairConfirmation) {
                Button("Forget", role: .destructive) {
                    viewModel.unpairHub()
                }
                Button("Cancel", role: .cancel) {}
            } message: {
                Text("This removes the box's saved fingerprint and deletes this iPhone's pairing key. You will need to pair again.")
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
                OnChangeCompatModifier(value: viewModel.pakeCode) { newValue in
                    let filtered = LumeCastViewModel.sanitizedSixDigitCode(newValue)
                    if filtered != newValue {
                        viewModel.pakeCode = filtered
                    }
                }
            )
            .modifier(
                OnChangeCompatModifier(value: showAdvancedStreamOptions) { expanded in
                    if !expanded {
                        focusedField = nil
                    }
                }
            )
            .task(id: shouldDiscoverHubs) {
                if shouldDiscoverHubs {
                    viewModel.startDiscovery()
                } else {
                    viewModel.stopDiscovery()
                }
            }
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

    // MARK: Unpaired

    private var pairingSection: some View {
        Section {
            Text("On the box, tap Show pairing code. Choose your box and enter the 6-digit code.")
                .fixedSize(horizontal: false, vertical: true)

            if viewModel.discoveredHubs.isEmpty {
                if viewModel.isScanningForHubs {
                    HStack(spacing: 10) {
                        ProgressView()
                        Text("Looking for nearby boxes…")
                            .foregroundStyle(.secondary)
                    }
                    .padding(.vertical, 2)
                } else {
                    VStack(alignment: .leading, spacing: 4) {
                        Text("No pairing box found yet.")
                            .font(.subheadline.weight(.medium))
                        Text("Make sure the box is showing a pairing code on the same Wi-Fi, then tap Rescan.")
                            .font(.footnote)
                            .foregroundStyle(.secondary)
                    }
                    .padding(.vertical, 2)
                }
            } else {
                if viewModel.discoveredHubs.count > 1 && viewModel.selectedDiscoveredHub == nil {
                    Text("Multiple boxes found. Tap the one matching the ID on screen.")
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                }
                ForEach(viewModel.discoveredHubs) { hub in
                    discoveredHubRow(hub)
                }
            }

            HStack {
                if viewModel.isScanningForHubs && !viewModel.discoveredHubs.isEmpty {
                    ProgressView()
                        .controlSize(.small)
                    Text("Scanning…")
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                }
                Spacer()
                Button {
                    focusedField = nil
                    viewModel.rescanForHubs()
                } label: {
                    Label("Rescan", systemImage: "arrow.clockwise")
                        .font(.subheadline)
                }
                .disabled(viewModel.isPairing)
                .accessibilityIdentifier("rescan-hubs")
            }

            TextField("6-digit pairing code", text: $viewModel.pakeCode)
                .keyboardType(.numberPad)
                .textContentType(.oneTimeCode)
                .font(.title3.monospacedDigit())
                .focused($focusedField, equals: .pakeCode)
                .disabled(viewModel.isPairing)
                .accessibilityIdentifier("pake-code")

            Button {
                focusedField = nil
                viewModel.pairWithDiscoveredHub()
            } label: {
                Group {
                    if viewModel.isPairing {
                        HStack(spacing: 8) {
                            ProgressView()
                            Text("Pairing…")
                        }
                    } else if dynamicTypeSize.isAccessibilitySize {
                        Text("Connect")
                    } else {
                        Label("Connect", systemImage: "lock.shield")
                    }
                }
                .multilineTextAlignment(.center)
                .fixedSize(horizontal: false, vertical: true)
                .frame(maxWidth: .infinity, minHeight: 44)
            }
            .buttonStyle(.borderedProminent)
            .disabled(!viewModel.canConnectWithCode)
            .listRowSeparator(.hidden)
            .accessibilityIdentifier("pake-connect")
        } header: {
            Text("Pair with a box")
        } footer: {
            Text("LumeCast verifies the box over TLS 1.3 using the 6-digit code. No QR scan or IP address needed, and the code is never saved.")
        }
    }

    private func discoveredHubRow(_ hub: DiscoveredHub) -> some View {
        let isSelected = viewModel.selectedDiscoveredHub?.id == hub.id
        return Button {
            focusedField = nil
            viewModel.selectDiscoveredHub(hub)
        } label: {
            HStack(spacing: 12) {
                Image(systemName: isSelected ? "checkmark.circle.fill" : "circle")
                    .foregroundStyle(isSelected ? Color.accentColor : Color.secondary)
                    .font(.title3)
                    .accessibilityHidden(true)
                VStack(alignment: .leading, spacing: 2) {
                    Text(verbatim: hub.name)
                        .font(.body.weight(.medium))
                        .foregroundStyle(.primary)
                    HStack(spacing: 6) {
                        Text("ID \(hub.pinPrefix)")
                        Text(verbatim: "·")
                        Text(verbatim: hub.formattedAddress)
                    }
                    .font(.footnote.monospaced())
                    .foregroundStyle(.secondary)
                    .lineLimit(1)
                    .minimumScaleFactor(0.75)
                }
                Spacer(minLength: 0)
            }
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .disabled(viewModel.isPairing)
        .accessibilityValue(Text(isSelected ? LocalizedStringKey("Selected") : LocalizedStringKey("Not selected")))
        .accessibilityIdentifier("discovered-hub-\(hub.pinPrefix)")
    }

    private var pasteButton: some View {
        PasteButton(payloadType: String.self) { strings in
            Task { @MainActor in
                focusedField = nil
                viewModel.handlePastedText(strings)
            }
        }
        .labelStyle(.titleAndIcon)
        .fixedSize()
        .disabled(viewModel.isPairing)
    }

    private var manualPairingSection: some View {
        Section {
            DisclosureGroup("QR code, link, or manual entry", isExpanded: $showManualPairing) {
                Button {
                    focusedField = nil
                    viewModel.errorMessage = nil
                    viewModel.showScanner = true
                } label: {
                    Group {
                        if dynamicTypeSize.isAccessibilitySize {
                            Text("Scan QR code")
                        } else {
                            Label("Scan QR code", systemImage: "qrcode.viewfinder")
                        }
                    }
                    .multilineTextAlignment(.center)
                    .fixedSize(horizontal: false, vertical: true)
                    .frame(maxWidth: .infinity, minHeight: 40)
                }
                .buttonStyle(.bordered)
                .disabled(viewModel.isPairing)
                .accessibilityIdentifier("scan-qr")

                if dynamicTypeSize.isAccessibilitySize {
                    VStack(alignment: .leading, spacing: 8) {
                        Text("Have the pairing link as text?")
                        pasteButton
                    }
                } else {
                    HStack {
                        Text("Have the pairing link as text?")
                        Spacer(minLength: 12)
                        pasteButton
                    }
                }

                Picker("Entry", selection: $viewModel.inputMode) {
                    Text("Link").tag(LumeCastViewModel.PairInputMode.uri)
                    Text("Address and code").tag(LumeCastViewModel.PairInputMode.manual)
                }
                .pickerStyle(.segmented)

                if viewModel.inputMode == .uri {
                    TextField("lume://pair link", text: $viewModel.uriInput, axis: .vertical)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled(true)
                        .font(.footnote.monospaced())
                        .lineLimit(2...4)
                        .focused($focusedField, equals: .uriInput)
                } else {
                    TextField("Box address, such as lumebox.local:8443", text: $viewModel.manualAddress)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled(true)
                        .keyboardType(.URL)
                        .submitLabel(.next)
                        .focused($focusedField, equals: .manualAddress)
                        .onSubmit {
                            focusedField = .manualCode
                        }
                    TextField("6-digit pairing code", text: $viewModel.manualCode)
                        .keyboardType(.numberPad)
                        .textContentType(.oneTimeCode)
                        .font(.body.monospaced())
                        .focused($focusedField, equals: .manualCode)
                    TextField("Box fingerprint (optional, 64 hex characters)", text: $viewModel.manualPin, axis: .vertical)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled(true)
                        .font(.footnote.monospaced())
                        .lineLimit(2...3)
                        .focused($focusedField, equals: .manualPin)
                }

                LabeledContent("Name for this iPhone") {
                    TextField("Name for this iPhone", text: $viewModel.deviceLabel)
                        .textInputAutocapitalization(.words)
                        .multilineTextAlignment(.trailing)
                        .submitLabel(.done)
                        .focused($focusedField, equals: .deviceLabel)
                }
                codecPicker

                Button {
                    focusedField = nil
                    viewModel.pairWithHub()
                } label: {
                    if viewModel.isPairing {
                        HStack {
                            ProgressView()
                            Text("Pairing…")
                        }
                    } else {
                        Label("Pair", systemImage: "lock.shield")
                    }
                }
                .disabled(!viewModel.canPairWithHub)

                if let guidance = viewModel.pairingGuidance {
                    Text(guidance)
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                }

                Text("The 6-digit code is never saved. LumeCast keeps only the box's public fingerprint and this iPhone's key in the Keychain.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)
            }
            .accessibilityIdentifier("manual-entry")
        }
    }

    // MARK: Paired

    private var broadcastSection: some View {
        let pickerLabel = isBroadcastActive ? String(localized: "Stop casting") : String(localized: "Start casting")
        let pickerHint = String(localized: "Opens the iOS screen broadcast picker.")
        return Section {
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

            if isBroadcastActive {
                if viewModel.telemetry.encodedWidth > 0 && viewModel.telemetry.encodedHeight > 0 {
                    LabeledContent("Video") {
                        Text(verbatim: "\(viewModel.telemetry.encodedWidth)×\(viewModel.telemetry.encodedHeight) · \(viewModel.telemetry.rotation)° · \(viewModel.telemetry.codec.uppercased())")
                            .monospacedDigit()
                    }
                }
                LabeledContent("Sent") {
                    Text("\(viewModel.telemetry.framesCompleted) frames · \(viewModel.telemetry.keyFramesCompleted) key frames · \(ByteCountFormatter.string(fromByteCount: Int64(min(viewModel.telemetry.bytesCompleted, UInt64(Int64.max))), countStyle: .binary))")
                        .monospacedDigit()
                }
                if viewModel.telemetry.framesQueued > 0
                    || viewModel.telemetry.framesDropped > 0
                    || viewModel.telemetry.framesFailed > 0
                    || viewModel.telemetry.inFlightFrames > 0 {
                    LabeledContent("Queue") {
                        Text("\(viewModel.telemetry.framesQueued) queued · \(viewModel.telemetry.framesDropped) dropped · \(viewModel.telemetry.framesFailed) failed · \(viewModel.telemetry.inFlightFrames) in flight")
                            .monospacedDigit()
                    }
                }
            }
            if let lastErr = viewModel.telemetry.lastError, !lastErr.isEmpty {
                Text("Details: \(lastErr)")
                    .font(.footnote)
                    .foregroundStyle(.secondary)
            }
        } header: {
            Text("Cast to the box")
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
            .accessibilityLabel(Text(label))
            .accessibilityHint(Text(hint))
        }
    }

    private var broadcastCopy: some View {
        VStack(alignment: .leading, spacing: 4) {
            Label(statusTitle, systemImage: statusIcon)
                .font(.headline)
                .foregroundStyle(statusColor)
            Text(isBroadcastActive ? LocalizedStringKey("Tap the button to stop casting.") : LocalizedStringKey("Tap the button, choose LumeCast, then Start Broadcast."))
                .font(.subheadline)
                .foregroundStyle(.secondary)
        }
    }

    private func pairedHubSection(_ cfg: LumePairedHubConfig) -> some View {
        Section {
            LabeledContent("Address", value: cfg.hubAddresses.joined(separator: ", "))
            LabeledContent("Box fingerprint", value: LumeCastViewModel.shortFingerprint(cfg.hubPin))
            LabeledContent("iPhone key", value: LumeCastViewModel.shortFingerprint(cfg.deviceID))
            LabeledContent("Screen number") {
                Text(verbatim: String(cfg.tileID))
                    .monospacedDigit()
            }

            Button(role: .destructive) {
                focusedField = nil
                viewModel.showUnpairConfirmation = true
            } label: {
                Label("Forget this box", systemImage: "trash")
            }
            .accessibilityIdentifier("forget-box")
        } header: {
            Text("Paired box")
        }
    }

    private var streamOptionsSection: some View {
        Section {
            DisclosureGroup("Advanced options", isExpanded: $showAdvancedStreamOptions) {
                LabeledContent("Name for this iPhone") {
                    TextField("Name for this iPhone", text: $viewModel.deviceLabel)
                        .textInputAutocapitalization(.words)
                        .multilineTextAlignment(.trailing)
                        .submitLabel(.done)
                        .focused($focusedField, equals: .deviceLabel)
                }
                Picker("Video path", selection: $viewModel.mediaTransportMode) {
                    ForEach(LumeMediaTransportMode.allCases, id: \.self) { mode in
                        Text(Self.transportName(mode)).tag(mode)
                    }
                }
                if viewModel.mediaTransportMode != .hubTLS {
                    portInputRow
                }
                codecPicker
                Button("Save") {
                    focusedField = nil
                    viewModel.saveStreamPreferences()
                }
                .disabled(!viewModel.canSaveStreamPreferences)
            }
        }
    }

    private var codecPicker: some View {
        Picker("Video codec", selection: $viewModel.codec) {
            ForEach(LumePreferredCodec.allCases, id: \.self) { item in
                Text(Self.codecName(item)).tag(item)
            }
        }
    }

    private var portInputRow: some View {
        VStack(alignment: .leading, spacing: 6) {
            if dynamicTypeSize.isAccessibilitySize {
                Text("Loopback media port")
                portTextField(alignment: .leading)
            } else {
                HStack(spacing: 12) {
                    Text("Loopback media port")
                    Spacer(minLength: 12)
                    portTextField(alignment: .trailing)
                }
            }
            if let portError = viewModel.portValidationError {
                Text(portError)
                    .font(.footnote)
                    .foregroundStyle(.red)
            }
        }
    }

    private func portTextField(alignment: TextAlignment) -> some View {
        TextField(text: $viewModel.auPortText) {
            Text(verbatim: "5000")
        }
        .keyboardType(.numberPad)
        .multilineTextAlignment(alignment)
        .monospacedDigit()
        .frame(minWidth: 72)
        .focused($focusedField, equals: .auPort)
        .accessibilityLabel(Text("Loopback media port"))
    }

    // MARK: Shared

    @ViewBuilder
    private var feedbackSection: some View {
        if viewModel.errorMessage != nil || viewModel.statusBanner != nil {
            Section {
                if let err = viewModel.errorMessage {
                    Label {
                        Text(err)
                    } icon: {
                        Image(systemName: "exclamationmark.triangle.fill")
                            .foregroundStyle(.red)
                    }
                }
                if let banner = viewModel.statusBanner {
                    Label {
                        Text(banner)
                    } icon: {
                        Image(systemName: "checkmark.circle.fill")
                            .foregroundStyle(.green)
                    }
                }
            }
        }
    }

    private var controlBoundarySection: some View {
        Section {
            VStack(alignment: .leading, spacing: 6) {
                Text("The box can show your iPhone but cannot tap or type on it: iOS does not allow that.")
                Text("To control the iPhone from the box, connect an ESP32 keyboard-and-mouse adapter to the iPhone and link it to this screen on the box.")
                    .foregroundStyle(.secondary)
            }
            .font(.subheadline)
            .padding(.vertical, 2)
        } header: {
            Text("Control from the box")
        }
    }

    private var statusTitle: LocalizedStringKey {
        switch viewModel.telemetry.state {
        case .idle: return "Not casting"
        case .connecting: return "Connecting to the box…"
        case .streaming: return "Casting"
        case .pausedHidden: return "Paused while this screen is out of view"
        case .error: return "Casting stopped because of an error"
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

    static func transportName(_ mode: LumeMediaTransportMode) -> LocalizedStringKey {
        switch mode {
        case .hubTLS: return "Box TLS (default)"
        case .directTCP: return "Loopback TCP (diagnostics)"
        case .directUDP: return "Loopback UDP (diagnostics)"
        }
    }

    static func codecName(_ codec: LumePreferredCodec) -> LocalizedStringKey {
        switch codec {
        case .h264: return "H.264 (default)"
        case .h265: return "H.265 / HEVC"
        }
    }
}

/// Shows the code from a scanned or pasted link so the user can match it against the box.
private struct PairConfirmSheet: View {
    let uri: LumePairURI
    let onPair: () -> Void

    @Environment(\.dismiss) private var dismiss
    @Environment(\.dynamicTypeSize) private var dynamicTypeSize

    var body: some View {
        NavigationStack {
            ScrollView {
                VStack(alignment: .leading, spacing: 16) {
                    Text("Check that the box shows this code:")
                        .font(.body)
                    Text(verbatim: LumeCastViewModel.groupedCode(uri.code))
                        .font(.system(.largeTitle, design: .monospaced).weight(.bold))
                        .monospacedDigit()
                        .accessibilityLabel(Text(verbatim: uri.code.map(String.init).joined(separator: " ")))
                    if let address = uri.addresses.first {
                        VStack(alignment: .leading, spacing: 2) {
                            Text("Box address")
                            Text(verbatim: address)
                                .monospacedDigit()
                                .lineLimit(1)
                                .minimumScaleFactor(0.5)
                        }
                        .font(.subheadline)
                        .foregroundStyle(.secondary)
                        .accessibilityElement(children: .combine)
                    }
                    Button {
                        onPair()
                        dismiss()
                    } label: {
                        Text("Pair")
                            .frame(maxWidth: .infinity, minHeight: 44)
                    }
                    .buttonStyle(.borderedProminent)
                    Text("If the code is different, cancel. The link did not come from your box.")
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                }
                .padding()
            }
            .navigationTitle("Pair with this box?")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Cancel") { dismiss() }
                }
            }
        }
        // Large text needs the full height so the Pair button is not hidden below the fold.
        .presentationDetents(dynamicTypeSize.isAccessibilitySize ? [.large] : [.medium, .large])
    }
}

extension LumePairURI: Identifiable {
    public var id: String { code + pin }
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
                    Text("LumeCast for iOS \(Self.versionName)")
                        .font(.title2.bold())
                    Text("Open-source screen casting for LumeWorkspace.")
                        .font(.subheadline)
                        .foregroundStyle(.secondary)

                    Divider()

                    Text("Security")
                        .font(.headline)
                    Text("Pairing and video use TLS 1.3 and check the box's pinned Ed25519 fingerprint; there is no unencrypted fallback. Video pauses at 0 bps while this screen is out of view on the box. The box cannot send taps or keystrokes to iOS; reverse control needs an ESP32 keyboard-and-mouse adapter linked on the box.")
                        .font(.footnote)

                    Divider()

                    Text(verbatim: "License: GPL-3.0-only")
                        .font(.headline)
                    Text("LumeCast is part of LumeWorkspace and is licensed only under the GNU General Public License, version 3 (GPL-3.0-only). It comes with ABSOLUTELY NO WARRANTY. You may redistribute and modify it under the terms of that license.\n\nSee LICENSE and THIRD_PARTY_NOTICES.md in the LumeWorkspace repository for the full license text and third-party notices.")
                        .font(.footnote)
                }
                .padding()
            }
            .navigationTitle("About and license")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .confirmationAction) {
                    Button("Done") { dismiss() }
                }
            }
        }
    }

    private static var versionName: String {
        Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? ""
    }
}
