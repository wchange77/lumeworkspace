// SPDX-License-Identifier: GPL-3.0-only

// Package mobile mirrors the mobile/bridge C11 touch machine.
package mobile

import (
	"errors"
	"math"
)

var (
	ErrInvalidArgument = errors.New("mobile: invalid argument")
	ErrOutOfRange      = errors.New("mobile: value out of range")
)

const ScrollClamp = 12.0

type Rotation uint32

type Viewport struct {
	DisplayWidth  uint32   `json:"display_width"`
	DisplayHeight uint32   `json:"display_height"`
	Rotation      Rotation `json:"rotation"`
	X0            float64  `json:"content_x0"`
	Y0            float64  `json:"content_y0"`
	X1            float64  `json:"content_x1"`
	Y1            float64  `json:"content_y1"`
}

func (v Viewport) Validate() error {
	switch v.Rotation {
	case 0, 90, 180, 270:
	default:
		return ErrInvalidArgument
	}
	if v.DisplayWidth == 0 || v.DisplayHeight == 0 ||
		!unit(v.X0) || !unit(v.X1) || !unit(v.Y0) || !unit(v.Y1) || v.X0 >= v.X1 || v.Y0 >= v.Y1 {
		return ErrInvalidArgument
	}
	return nil
}

func (v Viewport) MapPoint(nx, ny float64) (float64, float64, error) {
	if v.Validate() != nil || !finite(nx) || !finite(ny) {
		return 0, 0, ErrInvalidArgument
	}
	if !unit(nx) || !unit(ny) {
		return 0, 0, ErrOutOfRange
	}
	u := clamp01((nx - v.X0) / (v.X1 - v.X0))
	w := clamp01((ny - v.Y0) / (v.Y1 - v.Y0))
	switch v.Rotation {
	case 90:
		u, w = 1-w, u
	case 180:
		u, w = 1-u, 1-w
	case 270:
		u, w = w, 1-u
	}
	return u * float64(v.DisplayWidth-1), w * float64(v.DisplayHeight-1), nil
}

func unit(v float64) bool   { return 0 <= v && v <= 1 }
func finite(v float64) bool { return !math.IsNaN(v) && !math.IsInf(v, 0) }

func clamp01(v float64) float64 {
	if v < 0 {
		return 0
	}
	if v > 1 {
		return 1
	}
	return v
}

type Machine struct {
	viewport  Viewport
	hasCursor bool
	touchDown bool
	x, y      float64
}

func New(v Viewport) (*Machine, error) {
	if err := v.Validate(); err != nil {
		return nil, err
	}
	return &Machine{viewport: v}, nil
}

func (m *Machine) SetViewport(v Viewport) (Event, error) {
	if err := v.Validate(); err != nil {
		return Event{}, err
	}
	e := m.Cancel()
	m.viewport = v
	return e, nil
}

func (m *Machine) Pointer(nx, ny float64) (Event, error) {
	x, y, err := m.viewport.MapPoint(nx, ny)
	if err != nil {
		return Event{}, err
	}
	m.hasCursor, m.x, m.y = true, x, y
	if m.touchDown {
		return m.at(TouchMove), nil
	}
	return Event{}, nil
}

func (m *Machine) Button(code uint32, down bool) (Event, error) {
	switch code {
	case 0:
		if !m.hasCursor {
			return Event{}, ErrInvalidArgument
		}
		if m.touchDown != down {
			m.touchDown = down
			if down {
				return m.at(TouchDown), nil
			}
			return m.at(TouchUp), nil
		}
	case 1:
		if down {
			return Event{Action: TouchSystem, System: SystemBack}, nil
		}
	default:
		return Event{}, ErrOutOfRange
	}
	return Event{}, nil
}

func (m *Machine) Wheel(dy float64) (Event, error) {
	if !finite(dy) {
		return Event{}, ErrInvalidArgument
	}
	if dy == 0 {
		return Event{}, nil
	}
	e := m.at(TouchScroll)
	if !m.hasCursor {
		e.X, e.Y = float64(m.viewport.DisplayWidth/2), float64(m.viewport.DisplayHeight/2)
	}
	e.ScrollDY = min(max(dy, -ScrollClamp), ScrollClamp)
	return e, nil
}

func (m *Machine) Cancel() Event {
	if m.touchDown {
		m.touchDown = false
		return m.at(TouchCancel)
	}
	return Event{}
}

// Clear discards the old cursor as well as the stroke at a session boundary.
func (m *Machine) Clear() { *m = Machine{viewport: m.viewport} }

func (m *Machine) at(a Action) Event { return Event{Action: a, X: m.x, Y: m.y} }
