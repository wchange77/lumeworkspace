// The command's integration tests exercise Hub's internal TileControlBus.
module github.com/wchange77/lumeworkspace/hub/desktopbridge

go 1.22

require github.com/wchange77/lumeworkspace/hub v0.0.0

require (
	github.com/Microsoft/go-winio v0.6.2 // indirect
	golang.org/x/sys v0.10.0 // indirect
)

replace github.com/wchange77/lumeworkspace/hub => ../../hub
