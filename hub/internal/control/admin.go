// SPDX-License-Identifier: GPL-3.0-only

package control

import (
	"bytes"
	"crypto/ed25519"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

type OwnerRequest struct {
	Action    string `json:"action"`
	DeviceID  string `json:"device_id,omitempty"`
	Label     string `json:"label,omitempty"`
	PublicKey []byte `json:"public_key,omitempty"`
}

type OwnerResponse struct {
	OK        bool      `json:"ok"`
	Error     string    `json:"error,omitempty"`
	Code      string    `json:"code,omitempty"`
	HubPin    string    `json:"hub_pin,omitempty"`
	ExpiresAt time.Time `json:"expires_at,omitempty"`
}

// Owner handles requests from the separate, OS-authorized owner socket.
func (g *Gateway) Owner(line []byte) any {
	var req OwnerRequest
	if err := readJSON(bytes.NewReader(line), &req); err != nil {
		return OwnerResponse{Error: "invalid owner request"}
	}
	resp := OwnerResponse{OK: true}
	var err error
	switch req.Action {
	case "open":
		var win pairing.Window
		win, err = g.pairs.Open()
		resp.Code, resp.HubPin, resp.ExpiresAt = win.Code, g.hub.Pin(), win.ExpiresAt
	case "close":
		g.pairs.Close()
	case "trust-local":
		err = g.store.Add(pairing.Device{
			ID: req.DeviceID, Label: req.Label, PublicKey: ed25519.PublicKey(req.PublicKey),
		})
	case "revoke":
		err = g.Revoke(req.DeviceID)
	default:
		return OwnerResponse{Error: "unknown owner action"}
	}
	if err != nil {
		return OwnerResponse{Error: err.Error()}
	}
	return resp
}
