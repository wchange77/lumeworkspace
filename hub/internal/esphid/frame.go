// SPDX-License-Identifier: GPL-3.0-only

// Package esphid implements the lume-esp-hid-v1 transport used by an
// operator-bound physical input device.
package esphid

import (
	"errors"
	"io"
)

const (
	CmdKeyboard   = 0x02
	CmdHIDReport  = 0x10
	CmdReleaseAll = 0x11
	CmdHeartbeat  = 0x25
	CmdNAK        = 0x26

	headerBytes = 5
	overhead    = headerBytes + 1
	maxPayload  = 255
)

var ErrFrame = errors.New("esp-hid: invalid frame")

type Frame struct {
	Command byte
	Payload []byte
}

func (f Frame) MarshalBinary() ([]byte, error) {
	if len(f.Payload) > maxPayload {
		return nil, ErrFrame
	}
	raw := make([]byte, overhead+len(f.Payload))
	raw[0], raw[1], raw[3], raw[4] = 0x57, 0xab, f.Command, byte(len(f.Payload))
	copy(raw[headerBytes:], f.Payload)
	raw[len(raw)-1] = sum8(raw[:len(raw)-1])
	return raw, nil
}

// Parse consumes one frame. The returned payload is backed by raw.
func Parse(raw []byte) (Frame, int, error) {
	if len(raw) < overhead {
		return Frame{}, 0, io.ErrUnexpectedEOF
	}
	if raw[0] != 0x57 || raw[1] != 0xab || raw[2] != 0 {
		return Frame{}, 0, ErrFrame
	}
	n := overhead + int(raw[4])
	if len(raw) < n {
		return Frame{}, 0, io.ErrUnexpectedEOF
	}
	if sum8(raw[:n-1]) != raw[n-1] {
		return Frame{}, 0, ErrFrame
	}
	return Frame{raw[3], raw[headerBytes : n-1]}, n, nil
}

// Read accepts fragmented frames without buffering more than one maximum frame.
func Read(r io.Reader) (Frame, error) {
	var raw [overhead + maxPayload]byte
	if _, err := io.ReadFull(r, raw[:headerBytes]); err != nil {
		return Frame{}, err
	}
	if raw[0] != 0x57 || raw[1] != 0xab || raw[2] != 0 {
		return Frame{}, ErrFrame
	}
	n := overhead + int(raw[4])
	if _, err := io.ReadFull(r, raw[headerBytes:n]); err != nil {
		return Frame{}, err
	}
	f, _, err := Parse(raw[:n])
	return f, err
}

func sum8(raw []byte) byte {
	var sum byte
	for _, v := range raw {
		sum += v
	}
	return sum
}
