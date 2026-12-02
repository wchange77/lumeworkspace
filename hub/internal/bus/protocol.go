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
)

const (
	// ProtocolVersion is the frozen Contract 3 schema version.
	ProtocolVersion = 1
	// MaxLineBytes bounds a single NDJSON message frame to prevent unbounded reads.
	MaxLineBytes = 64 * 1024

	maxTileLabelLen = 128
	maxInputTextLen = 1024
)

// Message types defined by TileControlBus v1.
const (
	TypeAuthChallenge = "auth.challenge"
	TypeAuthVerify    = "auth.verify"
	TypeTileUpsert    = "tile.upsert"
	TypeTileQoS       = "tile.qos"
	TypeInputEvent    = "input.event"
	TypeTileWatch     = "tile.watch"
	TypeSourceAttach  = "source.attach"
	TypeSourcePing    = "source.ping"
	TypeSourceReset   = "source.reset"
	TypeAck           = "ack"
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
)

// TileKind identifies the capture/streaming source class for a tile.
type TileKind string

const (
	TileKindDesktop  TileKind = "desktop"
	TileKindAndroid  TileKind = "android"
	TileKindIOS      TileKind = "ios"
	TileKindMiracast TileKind = "miracast"
	TileKindLocal    TileKind = "local"
)

// Valid reports whether k is a Contract 3 tile source kind.
func (k TileKind) Valid() bool {
	switch k {
	case TileKindDesktop, TileKindAndroid, TileKindIOS, TileKindMiracast, TileKindLocal:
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

type button struct {
	kind InputKind
	code uint32
}

// Ack is the deterministic single-line response sent for every bus request.
type Ack struct {
	V         int    `json:"v"`
	Type      string `json:"type"`
	OK        bool   `json:"ok"`
	ErrorCode string `json:"error_code,omitempty"`
	Error     string `json:"error,omitempty"`
	Nonce     string `json:"nonce,omitempty"`
}

// RemoteError represents a structured rejection returned by the TileControlBus server.
type RemoteError struct {
	Code    string
	Message string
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

func errAck(code, msg string) Ack {
	return Ack{
		V:         ProtocolVersion,
		Type:      TypeAck,
		OK:        false,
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
