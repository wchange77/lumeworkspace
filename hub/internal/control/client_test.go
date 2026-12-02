// SPDX-License-Identifier: GPL-3.0-only

package control

import (
	"context"
	"errors"
	"testing"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/failover"
)

type geometrySource struct{ SourceAdapter }

func (geometrySource) TileSize() (int, int) { return 1080, 1920 }

func TestRunSourceValidatesReportedGeometryBeforeDialing(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	tile := bus.TileUpsert{TileID: 2, Kind: bus.TileKindAndroid, Label: "Phone"}
	if err := (&Client{}).RunSource(ctx, failover.NewRegistry(), tile, geometrySource{}); !errors.Is(err, context.Canceled) {
		t.Fatalf("reported geometry did not make the tile valid: %v", err)
	}
}
