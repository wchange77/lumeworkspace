// SPDX-License-Identifier: GPL-3.0-only

// Package bus implements LumeWorkspace Contract 3 (TileControlBus v1)
// using newline-delimited JSON (NDJSON) over a local Unix domain socket.
package bus

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math"
	"strings"
	"unicode"
	"unicode/utf8"
)

const (
	// ProtocolVersion is the frozen Contract 3 schema version.
	ProtocolVersion = 1
	// MaxLineBytes bounds a single NDJSON message frame to prevent unbounded reads.
	MaxLineBytes = 64 * 1024

	// DefaultSurroundSlots is the default 3-screen surround capacity (Left / Center / Right).
	DefaultSurroundSlots = 3
	// MaxSurroundSlots is the upper bound on active surround source slots.
	MaxSurroundSlots = 6

	maxTileLabelLen = 128
	maxRequestIDLen = 64
	maxPeerIDLen    = 128
	maxInputTextLen = 1024
)

// Message types defined by TileControlBus v1 (v0.1 + additive v0.2/v0.3 + Contract 6).
const (
	TypeAuthChallenge    = "auth.challenge"
	TypeAuthVerify       = "auth.verify"
	TypeTileUpsert       = "tile.upsert"
	TypeTileQoS          = "tile.qos"
	TypeInputEvent       = "input.event"
	TypeInputReleaseAll  = "input.release_all"
	TypeTileWatch        = "tile.watch"
	TypeSourceAttach     = "source.attach"
	TypeSourcePing       = "source.ping"
	TypeSourceReset      = "source.reset"
	TypeSourceRequest    = "source.request"
	TypeSourceDecision   = "source.decision"
	TypeSourceEvict      = "source.evict"
	TypeAudioRoute       = "audio.route"
	TypeBoxAction        = "box.action"
	TypeStateSnapshot    = "state.snapshot"
	TypeAdapterHeartbeat = "adapter.heartbeat"
	TypeAck              = "ack"
)

// Machine-readable rejection codes returned in Ack responses.
const (
	ErrCodeInvalidJSON        = "invalid_json"
	ErrCodeUnsupportedVersion = "unsupported_version"
	ErrCodeUnknownType        = "unknown_type"
	ErrCodeUnauthorized       = "unauthorized"
	ErrCodeInvalidPayload     = "invalid_payload"
	ErrCodeTileNotFound       = "tile_not_found"
	ErrCodeTileOffline        = "tile_offline"
	ErrCodeTileNotFocused     = "tile_not_focused"
	ErrCodeSourceUnavailable  = "source_unavailable"
	ErrCodeRequestNotFound    = "request_not_found"
	ErrCodeTooManyRequests    = "too_many_requests"
	ErrCodeRememberForbidden  = "remember_forbidden"
	ErrCodeStaleStateRev      = "stale_state_rev"
)

// TileKind identifies the capture/streaming source class for a tile.
type TileKind string

const (
	TileKindDesktop   TileKind = "desktop"
	TileKindAndroid   TileKind = "android"
	TileKindIOS       TileKind = "ios"
	TileKindMiracast  TileKind = "miracast"
	TileKindLocal     TileKind = "local"
	TileKindScrcpy    TileKind = "scrcpy"
	TileKindStream    TileKind = "stream"
	TileKindDLNA      TileKind = "dlna"
	TileKindMoonlight TileKind = "moonlight"
	TileKindCapture   TileKind = "capture"
	TileKindRDP       TileKind = "rdp"
	TileKindVNC       TileKind = "vnc"
)

// Valid reports whether k is a Contract 3 tile source kind.
func (k TileKind) Valid() bool {
	switch k {
	case TileKindDesktop, TileKindAndroid, TileKindIOS, TileKindMiracast, TileKindLocal,
		TileKindScrcpy, TileKindStream, TileKindDLNA, TileKindMoonlight, TileKindCapture,
		TileKindRDP, TileKindVNC:
		return true
	default:
		return false
	}
}

// Visibility identifies the spatial visibility tier of a tile.
type Visibility string

const (
	VisibilityFocus      Visibility = "focus"
	VisibilityPeripheral Visibility = "peripheral"
	VisibilityHidden     Visibility = "hidden"
)

// Valid reports whether v is a Contract 3 visibility tier.
func (v Visibility) Valid() bool {
	switch v {
	case VisibilityFocus, VisibilityPeripheral, VisibilityHidden:
		return true
	default:
		return false
	}
}

// InputKind identifies the input event subtype defined by Contract 3.
type InputKind string

const (
	InputKindPointerAbs InputKind = "pointer_abs"
	InputKindPointerRel InputKind = "pointer_rel"
	InputKindMouseBtn   InputKind = "mouse_btn"
	InputKindWheel      InputKind = "wheel"
	InputKindKey        InputKind = "key"
	InputKindText       InputKind = "text"
)

// Valid reports whether k is a Contract 3 input event kind.
func (k InputKind) Valid() bool {
	switch k {
	case InputKindPointerAbs, InputKindPointerRel, InputKindMouseBtn, InputKindWheel, InputKindKey, InputKindText:
		return true
	default:
		return false
	}
}

// ConsentProtocol identifies the zero-install casting/streaming protocol requesting consent.
type ConsentProtocol string

const (
	ConsentProtocolAirPlay   ConsentProtocol = "airplay"
	ConsentProtocolMiracast  ConsentProtocol = "miracast"
	ConsentProtocolDLNA      ConsentProtocol = "dlna"
	ConsentProtocolStream    ConsentProtocol = "stream"
	ConsentProtocolScrcpy    ConsentProtocol = "scrcpy"
	ConsentProtocolMoonlight ConsentProtocol = "moonlight"
)

// Valid reports whether p is a Contract 3 v0.2 consent protocol.
func (p ConsentProtocol) Valid() bool {
	switch p {
	case ConsentProtocolAirPlay, ConsentProtocolMiracast, ConsentProtocolDLNA,
		ConsentProtocolStream, ConsentProtocolScrcpy, ConsentProtocolMoonlight:
		return true
	default:
		return false
	}
}

// ConsentAction identifies the operator's decision for a pending source consent request.
type ConsentAction string

const (
	ConsentActionAllow         ConsentAction = "allow"
	ConsentActionAllowRemember ConsentAction = "allow_remember"
	ConsentActionDeny          ConsentAction = "deny"
)

// Valid reports whether a is a Contract 3 v0.2 consent decision action.
func (a ConsentAction) Valid() bool {
	switch a {
	case ConsentActionAllow, ConsentActionAllowRemember, ConsentActionDeny:
		return true
	default:
		return false
	}
}

// EvictReason identifies why an active source tile was evicted by the hub.
type EvictReason string

const (
	EvictReasonFifoCapacity  EvictReason = "fifo_capacity"
	EvictReasonOperatorClose EvictReason = "operator_close"
	EvictReasonRevoked       EvictReason = "revoked"
)

// Valid reports whether r is a Contract 3 v0.2 eviction reason.
func (r EvictReason) Valid() bool {
	switch r {
	case EvictReasonFifoCapacity, EvictReasonOperatorClose, EvictReasonRevoked:
		return true
	default:
		return false
	}
}

// AudioRouteMode identifies the multi-screen audio routing policy.
type AudioRouteMode string

const (
	AudioRouteModeFocus  AudioRouteMode = "focus"
	AudioRouteModeMixAll AudioRouteMode = "mix_all"
	AudioRouteModeLock   AudioRouteMode = "lock"
)

// Valid reports whether m is a Contract 3 v0.2 audio route mode.
func (m AudioRouteMode) Valid() bool {
	switch m {
	case AudioRouteModeFocus, AudioRouteModeMixAll, AudioRouteModeLock:
		return true
	default:
		return false
	}
}

// BoxAction identifies a logical hardware/remote navigation button event.
type BoxAction string

const (
	BoxActionNavUp         BoxAction = "nav_up"
	BoxActionNavDown       BoxAction = "nav_down"
	BoxActionNavLeft       BoxAction = "nav_left"
	BoxActionNavRight      BoxAction = "nav_right"
	BoxActionConfirm       BoxAction = "confirm"
	BoxActionBack          BoxAction = "back"
	BoxActionBackLong      BoxAction = "back_long"
	BoxActionMenuToggle    BoxAction = "menu_toggle"
	BoxActionHomeWorkspace BoxAction = "home_workspace"
	BoxActionVolumeUp      BoxAction = "volume_up"
	BoxActionVolumeDown    BoxAction = "volume_down"
	BoxActionRecenter3Dof  BoxAction = "recenter_3dof"
)

// Valid reports whether a is a Contract 3 v0.2 logical box button action.
func (a BoxAction) Valid() bool {
	switch a {
	case BoxActionNavUp, BoxActionNavDown, BoxActionNavLeft, BoxActionNavRight,
		BoxActionConfirm, BoxActionBack, BoxActionBackLong, BoxActionMenuToggle,
		BoxActionHomeWorkspace, BoxActionVolumeUp, BoxActionVolumeDown, BoxActionRecenter3Dof:
		return true
	default:
		return false
	}
}

// AuthStrength classifies the identity verification strength of an ingress source peer.
type AuthStrength string

const (
	AuthStrengthCryptographic AuthStrength = "cryptographic"
	AuthStrengthToken         AuthStrength = "token"
	AuthStrengthNone          AuthStrength = "none"
)

// Valid reports whether s is a Contract 3 v0.3 auth_strength tier.
func (s AuthStrength) Valid() bool {
	switch s {
	case AuthStrengthCryptographic, AuthStrengthToken, AuthStrengthNone:
		return true
	default:
		return false
	}
}

// AdapterState identifies the Contract 6 lifecycle health state of an isolated ingress adapter.
type AdapterState string

const (
	AdapterStateStarting AdapterState = "starting"
	AdapterStateActive   AdapterState = "active"
	AdapterStateIdle     AdapterState = "idle"
	AdapterStateDraining AdapterState = "draining"
	AdapterStateStopped  AdapterState = "stopped"
)

// Valid reports whether s is a Contract 6 adapter lifecycle state.
func (s AdapterState) Valid() bool {
	switch s {
	case AdapterStateStarting, AdapterStateActive, AdapterStateIdle, AdapterStateDraining, AdapterStateStopped:
		return true
	default:
		return false
	}
}

// Envelope carries the common version and type fields present on every NDJSON frame.
type Envelope struct {
	V    int    `json:"v"`
	Type string `json:"type"`
}

// AuthChallenge requests a single-use cryptographic challenge nonce for a paired device ID.
type AuthChallenge struct {
	V        int    `json:"v"`
	Type     string `json:"type"`
	DeviceID string `json:"device_id"`
}

// AuthVerify submits an Ed25519 signature proving possession of the paired device's private key.
type AuthVerify struct {
	V         int    `json:"v"`
	Type      string `json:"type"`
	DeviceID  string `json:"device_id"`
	Signature string `json:"signature"`
}

// TileUpsert is Contract 3 message #1 (hub <-> render/scene tile state update).
type TileUpsert struct {
	V            int      `json:"v"`
	Type         string   `json:"type"`
	TileID       uint32   `json:"tile_id"`
	Kind         TileKind `json:"kind"`
	Label        string   `json:"label"`
	Width        int      `json:"width"`
	Height       int      `json:"height"`
	Online       bool     `json:"online"`
	AudioActive  bool     `json:"audio_active"`
	SingleWindow bool     `json:"single_window"`
}

// Validate checks Contract 3 invariants for tile.upsert.
func (m TileUpsert) Validate() error {
	if m.V != ProtocolVersion {
		return fmt.Errorf("unsupported version %d", m.V)
	}
	if m.Type != TypeTileUpsert {
		return fmt.Errorf("unexpected type %q", m.Type)
	}
	if m.TileID == 0 {
		return errors.New("tile_id must be > 0")
	}
	if !m.Kind.Valid() {
		return fmt.Errorf("invalid tile kind %q", m.Kind)
	}
	if strings.TrimSpace(m.Label) == "" || len(m.Label) > maxTileLabelLen {
		return fmt.Errorf("label must be 1..%d bytes", maxTileLabelLen)
	}
	if m.Width < 0 || m.Height < 0 {
		return errors.New("width and height must be non-negative")
	}
	if m.Online && (m.Width == 0 || m.Height == 0) {
		return errors.New("online tile must have width > 0 and height > 0")
	}
	return nil
}

// TileQoS is Contract 3 message #2 (spatial visibility & QoS directive).
type TileQoS struct {
	V              int        `json:"v"`
	Type           string     `json:"type"`
	TileID         uint32     `json:"tile_id"`
	Visibility     Visibility `json:"visibility"`
	TargetFPS      int        `json:"target_fps"`
	MaxWidth       int        `json:"max_width"`
	MaxBitrateKbps int        `json:"max_bitrate_kbps"`
	BaseRev        uint64     `json:"base_rev,omitempty"`
}

// Validate checks Contract 3 invariants for tile.qos.
func (m TileQoS) Validate() error {
	if m.V != ProtocolVersion {
		return fmt.Errorf("unsupported version %d", m.V)
	}
	if m.Type != TypeTileQoS {
		return fmt.Errorf("unexpected type %q", m.Type)
	}
	if m.TileID == 0 {
		return errors.New("tile_id must be > 0")
	}
	if !m.Visibility.Valid() {
		return fmt.Errorf("invalid visibility %q", m.Visibility)
	}
	if m.TargetFPS < 0 || m.MaxWidth < 0 || m.MaxBitrateKbps < 0 {
		return errors.New("target_fps, max_width, and max_bitrate_kbps must be non-negative")
	}
	if m.Visibility != VisibilityHidden {
		if m.TargetFPS == 0 || m.MaxWidth == 0 || m.MaxBitrateKbps == 0 {
			return errors.New("visible tiles require target_fps > 0, max_width > 0, and max_bitrate_kbps > 0")
		}
	}
	return nil
}

// InputEvent is Contract 3 message #3 (input event envelope).
type InputEvent struct {
	V      int       `json:"v"`
	Type   string    `json:"type"`
	TileID uint32    `json:"tile_id"`
	Kind   InputKind `json:"kind"`
	NX     float64   `json:"nx"`
	NY     float64   `json:"ny"`
	Code   uint32    `json:"code"`
	Down   bool      `json:"down"`
	Text   string    `json:"text,omitempty"`
}

// Validate checks Contract 3 invariants for input.event.
func (m InputEvent) Validate() error {
	if m.V != ProtocolVersion {
		return fmt.Errorf("unsupported version %d", m.V)
	}
	if m.Type != TypeInputEvent {
		return fmt.Errorf("unexpected type %q", m.Type)
	}
	if m.TileID == 0 {
		return errors.New("tile_id must be > 0")
	}
	if !m.Kind.Valid() {
		return fmt.Errorf("invalid input kind %q", m.Kind)
	}
	if math.IsNaN(m.NX) || math.IsInf(m.NX, 0) || math.IsNaN(m.NY) || math.IsInf(m.NY, 0) {
		return errors.New("nx and ny must be finite numbers")
	}
	if m.Kind == InputKindPointerAbs && (m.NX < 0 || m.NX > 1 || m.NY < 0 || m.NY > 1) {
		return errors.New("pointer_abs coordinates nx and ny must be within [0, 1]")
	}
	if m.Kind == InputKindText {
		if m.Text == "" || len(m.Text) > maxInputTextLen {
			return fmt.Errorf("text input must be 1..%d bytes", maxInputTextLen)
		}
	}
	return nil
}

func (m InputEvent) isButton() bool { return m.Kind == InputKindKey || m.Kind == InputKindMouseBtn }

// InputReleaseAll is Contract 3 v0.2/v0.3 message #4 (explicit release of all held inputs).
// TileID == 0 targets the currently focused tile.
type InputReleaseAll struct {
	V       int    `json:"v"`
	Type    string `json:"type"`
	TileID  uint32 `json:"tile_id"`
	BaseRev uint64 `json:"base_rev,omitempty"`
}

// Validate checks Contract 3 invariants for input.release_all.
func (m InputReleaseAll) Validate() error {
	if m.V != ProtocolVersion {
		return fmt.Errorf("unsupported version %d", m.V)
	}
	if m.Type != TypeInputReleaseAll {
		return fmt.Errorf("unexpected type %q", m.Type)
	}
	return nil
}

// SourceRequest is Contract 3 v0.2/v0.3 message #6 (zero-install source consent request).
type SourceRequest struct {
	V            int             `json:"v"`
	Type         string          `json:"type"`
	ReqID        string          `json:"req_id"`
	Protocol     ConsentProtocol `json:"protocol"`
	PeerID       string          `json:"peer_id"`
	Label        string          `json:"label"`
	AuthStrength AuthStrength    `json:"auth_strength,omitempty"`
}

// EffectiveAuthStrength returns the normalized auth strength, defaulting omitted v0.2
// values safely to AuthStrengthNone (fail-closed; never elevated).
func (m SourceRequest) EffectiveAuthStrength() AuthStrength {
	if m.AuthStrength == "" {
		return AuthStrengthNone
	}
	return m.AuthStrength
}

// Validate checks Contract 3 invariants for source.request.
func (m SourceRequest) Validate() error {
	if m.V != ProtocolVersion {
		return fmt.Errorf("unsupported version %d", m.V)
	}
	if m.Type != TypeSourceRequest {
		return fmt.Errorf("unexpected type %q", m.Type)
	}
	if err := validateRequestID(m.ReqID); err != nil {
		return err
	}
	if !m.Protocol.Valid() {
		return fmt.Errorf("invalid consent protocol %q", m.Protocol)
	}
	if err := validateTextField("peer_id", m.PeerID, maxPeerIDLen); err != nil {
		return err
	}
	if err := validateTextField("label", m.Label, maxTileLabelLen); err != nil {
		return err
	}
	if m.AuthStrength != "" && !m.AuthStrength.Valid() {
		return fmt.Errorf("invalid auth_strength %q", m.AuthStrength)
	}
	return nil
}

// SourceDecision is Contract 3 v0.2/v0.3 message #7 (operator consent decision).
type SourceDecision struct {
	V       int           `json:"v"`
	Type    string        `json:"type"`
	ReqID   string        `json:"req_id"`
	Action  ConsentAction `json:"action"`
	BaseRev uint64        `json:"base_rev,omitempty"`
}

// Validate checks Contract 3 invariants for source.decision.
func (m SourceDecision) Validate() error {
	if m.V != ProtocolVersion {
		return fmt.Errorf("unsupported version %d", m.V)
	}
	if m.Type != TypeSourceDecision {
		return fmt.Errorf("unexpected type %q", m.Type)
	}
	if err := validateRequestID(m.ReqID); err != nil {
		return err
	}
	if !m.Action.Valid() {
		return fmt.Errorf("invalid consent action %q", m.Action)
	}
	return nil
}

// SourceEvict is Contract 3 v0.2 message #8 (FIFO / capacity eviction notice).
type SourceEvict struct {
	V                int         `json:"v"`
	Type             string      `json:"type"`
	TileID           uint32      `json:"tile_id"`
	Reason           EvictReason `json:"reason"`
	ReplacedByTileID uint32      `json:"replaced_by_tile_id"`
}

// Validate checks Contract 3 invariants for source.evict.
func (m SourceEvict) Validate() error {
	if m.V != ProtocolVersion {
		return fmt.Errorf("unsupported version %d", m.V)
	}
	if m.Type != TypeSourceEvict {
		return fmt.Errorf("unexpected type %q", m.Type)
	}
	if m.TileID == 0 {
		return errors.New("tile_id must be > 0")
	}
	if !m.Reason.Valid() {
		return fmt.Errorf("invalid eviction reason %q", m.Reason)
	}
	if m.ReplacedByTileID != 0 && m.ReplacedByTileID == m.TileID {
		return errors.New("replaced_by_tile_id must differ from tile_id")
	}
	return nil
}

// AudioRoute is Contract 3 v0.2/v0.3 message #9 (multi-screen audio routing directive).
type AudioRoute struct {
	V       int            `json:"v"`
	Type    string         `json:"type"`
	Mode    AudioRouteMode `json:"mode"`
	TileID  uint32         `json:"tile_id"`
	BaseRev uint64         `json:"base_rev,omitempty"`
}

// Validate checks Contract 3 invariants for audio.route.
func (m AudioRoute) Validate() error {
	if m.V != ProtocolVersion {
		return fmt.Errorf("unsupported version %d", m.V)
	}
	if m.Type != TypeAudioRoute {
		return fmt.Errorf("unexpected type %q", m.Type)
	}
	if !m.Mode.Valid() {
		return fmt.Errorf("invalid audio route mode %q", m.Mode)
	}
	if m.Mode == AudioRouteModeLock && m.TileID == 0 {
		return errors.New("audio route mode lock requires tile_id > 0")
	}
	if (m.Mode == AudioRouteModeFocus || m.Mode == AudioRouteModeMixAll) && m.TileID != 0 {
		return errors.New("audio route modes focus and mix_all require tile_id == 0")
	}
	return nil
}

// BoxActionEvent is Contract 3 v0.2/v0.3 message #10 (logical box button abstraction).
type BoxActionEvent struct {
	V       int       `json:"v"`
	Type    string    `json:"type"`
	Action  BoxAction `json:"action"`
	BaseRev uint64    `json:"base_rev,omitempty"`
}

// Validate checks Contract 3 invariants for box.action.
func (m BoxActionEvent) Validate() error {
	if m.V != ProtocolVersion {
		return fmt.Errorf("unsupported version %d", m.V)
	}
	if m.Type != TypeBoxAction {
		return fmt.Errorf("unexpected type %q", m.Type)
	}
	if !m.Action.Valid() {
		return fmt.Errorf("invalid box action %q", m.Action)
	}
	return nil
}

// StateSnapshot is Contract 3 v0.3 message #11 (authoritative hub state snapshot with state_rev).
type StateSnapshot struct {
	V               int             `json:"v"`
	Type            string          `json:"type"`
	StateRev        uint64          `json:"state_rev"`
	SlotLimit       int             `json:"slot_limit"`
	FocusedTileID   uint32          `json:"focused_tile_id"`
	AudioRoute      AudioRoute      `json:"audio_route"`
	Tiles           []TileUpsert    `json:"tiles"`
	PendingRequests []SourceRequest `json:"pending_requests"`
}

// Validate checks Contract 3 v0.3 invariants for state.snapshot.
func (m StateSnapshot) Validate() error {
	if m.V != ProtocolVersion {
		return fmt.Errorf("unsupported version %d", m.V)
	}
	if m.Type != TypeStateSnapshot {
		return fmt.Errorf("unexpected type %q", m.Type)
	}
	if m.StateRev == 0 {
		return errors.New("state_rev must be > 0")
	}
	if m.SlotLimit < 1 || m.SlotLimit > MaxSurroundSlots {
		return fmt.Errorf("slot_limit must be between 1 and %d", MaxSurroundSlots)
	}
	if err := m.AudioRoute.Validate(); err != nil {
		return fmt.Errorf("invalid audio_route: %w", err)
	}
	for _, tile := range m.Tiles {
		if err := tile.Validate(); err != nil {
			return fmt.Errorf("invalid tile: %w", err)
		}
	}
	for _, req := range m.PendingRequests {
		if err := req.Validate(); err != nil {
			return fmt.Errorf("invalid pending_request: %w", err)
		}
	}
	return nil
}

// AdapterHeartbeat is Contract 6 (AdapterLifecycle) health & resource heartbeat frame.
type AdapterHeartbeat struct {
	V            int          `json:"v"`
	Type         string       `json:"type"`
	Adapter      string       `json:"adapter"`
	State        AdapterState `json:"state"`
	AuthStrength AuthStrength `json:"auth_strength"`
	IdleMs       uint64       `json:"idle_ms"`
	RSSMB        uint32       `json:"rss_mb"`
	OpenFDs      uint32       `json:"open_fds"`
	ActiveTiles  uint32       `json:"active_tiles"`
}

// Validate checks Contract 6 invariants for adapter.heartbeat.
func (m AdapterHeartbeat) Validate() error {
	if m.V != ProtocolVersion {
		return fmt.Errorf("unsupported version %d", m.V)
	}
	if m.Type != TypeAdapterHeartbeat {
		return fmt.Errorf("unexpected type %q", m.Type)
	}
	if err := validateIdentifier("adapter", m.Adapter, maxRequestIDLen); err != nil {
		return err
	}
	if !m.State.Valid() {
		return fmt.Errorf("invalid adapter state %q", m.State)
	}
	if !m.AuthStrength.Valid() {
		return fmt.Errorf("invalid auth_strength %q", m.AuthStrength)
	}
	if m.ActiveTiles > MaxSurroundSlots {
		return fmt.Errorf("active_tiles %d exceeds maximum %d", m.ActiveTiles, MaxSurroundSlots)
	}
	return nil
}

func validateRequestID(id string) error {
	return validateIdentifier("req_id", id, maxRequestIDLen)
}

func validateIdentifier(name, id string, maxLen int) error {
	if len(id) == 0 || len(id) > maxLen {
		return fmt.Errorf("%s must be 1..%d printable ASCII graphic bytes", name, maxLen)
	}
	for i := 0; i < len(id); i++ {
		if id[i] < 0x21 || id[i] > 0x7e {
			return fmt.Errorf("%s must contain only printable ASCII non-space bytes", name)
		}
	}
	return nil
}

// ValidatePeerID validates a Contract 3 v0.2 consent peer_id field.
func ValidatePeerID(peerID string) error {
	return validateTextField("peer_id", peerID, maxPeerIDLen)
}

func validateTextField(name, val string, maxLen int) error {
	if len(val) == 0 || len(val) > maxLen || strings.TrimSpace(val) == "" {
		return fmt.Errorf("%s must be 1..%d bytes", name, maxLen)
	}
	if !utf8.ValidString(val) {
		return fmt.Errorf("%s must be valid UTF-8", name)
	}
	for _, r := range val {
		if unicode.IsControl(r) {
			return fmt.Errorf("%s must not contain control characters", name)
		}
	}
	return nil
}

type button struct {
	kind InputKind
	code uint32
}

// Ack is the deterministic single-line response sent for every bus request.
type Ack struct {
	V         int    `json:"v"`
	Type      string `json:"type"`
	OK        bool   `json:"ok"`
	StateRev  uint64 `json:"state_rev,omitempty"`
	ErrorCode string `json:"error_code,omitempty"`
	Error     string `json:"error,omitempty"`
	Nonce     string `json:"nonce,omitempty"`
}

// RemoteError represents a structured rejection returned by the TileControlBus server.
type RemoteError struct {
	Code     string
	Message  string
	StateRev uint64
}

func (e *RemoteError) Error() string {
	if e.Message == "" {
		return fmt.Sprintf("bus: %s", e.Code)
	}
	return fmt.Sprintf("bus: %s: %s", e.Code, e.Message)
}

// AuthSignPayload builds the canonical domain-separated transcript signed by a client
// during auth.verify.
func AuthSignPayload(deviceID, nonce string) []byte {
	return []byte("lume-bus-v1\n" + deviceID + "\n" + nonce)
}

func okAck() Ack {
	return Ack{V: ProtocolVersion, Type: TypeAck, OK: true}
}

func okAckWithRev(rev uint64) Ack {
	return Ack{V: ProtocolVersion, Type: TypeAck, OK: true, StateRev: rev}
}

func errAck(code, msg string) Ack {
	return Ack{
		V:         ProtocolVersion,
		Type:      TypeAck,
		OK:        false,
		ErrorCode: code,
		Error:     msg,
	}
}

func errAckWithRev(code, msg string, rev uint64) Ack {
	return Ack{
		V:         ProtocolVersion,
		Type:      TypeAck,
		OK:        false,
		StateRev:  rev,
		ErrorCode: code,
		Error:     msg,
	}
}

func decodeStrict(line []byte, dst any) error {
	dec := json.NewDecoder(bytes.NewReader(line))
	dec.DisallowUnknownFields()
	if err := dec.Decode(dst); err != nil {
		return err
	}
	var trailing any
	if err := dec.Decode(&trailing); err != io.EOF {
		return errors.New("unexpected trailing tokens in JSON frame")
	}
	return nil
}
