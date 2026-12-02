// SPDX-License-Identifier: GPL-3.0-only

package mobile

import (
	"encoding/binary"
	"errors"
	"math"
)

type Action uint32

const (
	TouchNone Action = iota
	TouchDown
	TouchMove
	TouchUp
	TouchCancel
	TouchScroll
	TouchSystem
)

const (
	SystemBack uint32 = 1
	TypeTouch         = "mobile.touch"
	EventBytes        = 40
)

// Event is the little-endian LumeMobileTouchEvent C11 layout on ARM64/AMD64.
// Both ABI padding words are always zero on the wire.
type Event struct {
	Action   Action
	X, Y     float64
	ScrollDY float64
	System   uint32
}

var ErrEvent = errors.New("mobile: invalid touch event bytes")

func (e Event) valid() bool {
	if !finite(e.X) || !finite(e.Y) || !finite(e.ScrollDY) || e.X < 0 || e.Y < 0 ||
		e.X > math.MaxUint32 || e.Y > math.MaxUint32 {
		return false
	}
	switch e.Action {
	case TouchNone:
		return e.X == 0 && e.Y == 0 && e.ScrollDY == 0 && e.System == 0
	case TouchDown, TouchMove, TouchUp, TouchCancel:
		return e.ScrollDY == 0 && e.System == 0
	case TouchScroll:
		return e.ScrollDY != 0 && math.Abs(e.ScrollDY) <= ScrollClamp && e.System == 0
	case TouchSystem:
		return e.X == 0 && e.Y == 0 && e.ScrollDY == 0 && e.System == SystemBack
	default:
		return false
	}
}

func (e Event) MarshalBinary() ([]byte, error) {
	if !e.valid() {
		return nil, ErrEvent
	}
	var data [EventBytes]byte
	binary.LittleEndian.PutUint32(data[0:4], uint32(e.Action))
	binary.LittleEndian.PutUint64(data[8:16], math.Float64bits(e.X))
	binary.LittleEndian.PutUint64(data[16:24], math.Float64bits(e.Y))
	binary.LittleEndian.PutUint64(data[24:32], math.Float64bits(e.ScrollDY))
	binary.LittleEndian.PutUint32(data[32:36], e.System)
	return data[:], nil
}

func ParseEvent(data []byte) (Event, error) {
	if len(data) != EventBytes || binary.LittleEndian.Uint32(data[4:8]) != 0 || binary.LittleEndian.Uint32(data[36:40]) != 0 {
		return Event{}, ErrEvent
	}
	e := Event{
		Action:   Action(binary.LittleEndian.Uint32(data[0:4])),
		X:        math.Float64frombits(binary.LittleEndian.Uint64(data[8:16])),
		Y:        math.Float64frombits(binary.LittleEndian.Uint64(data[16:24])),
		ScrollDY: math.Float64frombits(binary.LittleEndian.Uint64(data[24:32])),
		System:   binary.LittleEndian.Uint32(data[32:36]),
	}
	if !e.valid() {
		return Event{}, ErrEvent
	}
	return e, nil
}
