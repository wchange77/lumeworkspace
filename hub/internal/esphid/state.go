// SPDX-License-Identifier: GPL-3.0-only

package esphid

import (
	"encoding/binary"
	"errors"
	"math"
	"slices"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
)

var (
	ErrRollover = errors.New("esp-hid: six non-modifier keys already held")
	errUsage    = errors.New("esp-hid: unsupported input kind or usage")
	errRange    = errors.New("esp-hid: relative input delta out of range")
)

const (
	reportRelative = 2
	reportAbsolute = 3
	relMaxDelta    = 127.0
)

// State mirrors the keyboard and pointer state in lume_ehid_bridge.h.
type State struct {
	modifiers, buttons byte
	keys               [6]byte
	x, y               uint16
	absolute           bool
}

func (s *State) Translate(ev bus.InputEvent) (Frame, error) {
	if err := ev.Validate(); err != nil {
		return Frame{}, err
	}
	switch ev.Kind {
	case bus.InputKindKey:
		return s.key(ev.Code, ev.Down)
	case bus.InputKindPointerAbs:
		s.x, s.y = uint16(math.Round(ev.NX*32767)), uint16(math.Round(ev.NY*32767))
		s.absolute = true
		return s.absReport(), nil
	case bus.InputKindPointerRel:
		dx, err := checkedDelta(ev.NX)
		if err != nil {
			return Frame{}, err
		}
		dy, err := checkedDelta(ev.NY)
		if err != nil {
			return Frame{}, err
		}
		s.absolute = false
		return s.relReport(s.buttons, dx, dy, 0), nil
	case bus.InputKindWheel:
		wheel, err := checkedDelta(ev.NY)
		if err != nil {
			return Frame{}, err
		}
		if s.absolute && wheel == 0 {
			return s.absReport(), nil
		}
		buttons := s.buttons
		if s.absolute {
			buttons = 0
		}
		return s.relReport(buttons, 0, 0, wheel), nil
	case bus.InputKindMouseBtn:
		if ev.Code > 2 {
			return Frame{}, errUsage
		}
		setBit(&s.buttons, byte(1<<ev.Code), ev.Down)
		if s.absolute {
			return s.absReport(), nil
		}
		return s.relReport(s.buttons, 0, 0, 0), nil
	default:
		return Frame{}, errUsage
	}
}

func (s *State) ReleaseAll() Frame {
	*s = State{}
	return Frame{Command: CmdReleaseAll}
}

func keyUsageValid(usage uint32) bool {
	return (usage >= 0x04 && usage <= 0xa4) || (usage >= 0xb0 && usage <= 0xdd)
}

func (s *State) key(code uint32, down bool) (Frame, error) {
	switch {
	case code >= 0xe0 && code <= 0xe7:
		setBit(&s.modifiers, byte(1<<(code-0xe0)), down)
	case keyUsageValid(code):
		slot := slices.Index(s.keys[:], byte(code))
		if down && slot < 0 {
			free := slices.Index(s.keys[:], byte(0))
			if free < 0 {
				return Frame{}, ErrRollover
			}
			s.keys[free] = byte(code)
		} else if !down && slot >= 0 {
			s.keys[slot] = 0
		}
	default:
		return Frame{}, errUsage
	}
	payload := make([]byte, 8)
	payload[0] = s.modifiers
	copy(payload[2:], s.keys[:])
	return Frame{CmdKeyboard, payload}, nil
}

func (s *State) absReport() Frame {
	payload := []byte{reportAbsolute, s.buttons, 0, 0, 0, 0}
	binary.LittleEndian.PutUint16(payload[2:], s.x)
	binary.LittleEndian.PutUint16(payload[4:], s.y)
	return Frame{CmdHIDReport, payload}
}

func (s *State) relReport(buttons, dx, dy, wheel byte) Frame {
	return Frame{CmdHIDReport, []byte{reportRelative, buttons, dx, dy, wheel}}
}

func checkedDelta(v float64) (byte, error) {
	if math.IsNaN(v) || math.IsInf(v, 0) || math.Abs(v) > relMaxDelta {
		return 0, errRange
	}
	return byte(int8(math.Round(v))), nil
}

func setBit(bits *byte, mask byte, down bool) {
	if down {
		*bits |= mask
	} else {
		*bits &^= mask
	}
}
