// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"bufio"
	"encoding/json"
	"net"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/mobile"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

const phoneDelay = 400 * time.Millisecond

type stalledPing struct {
	started, resume chan struct{}
	done            chan bool
}

type latencyFixture struct {
	s       *Server
	phone   *sourceLink
	stall   chan stalledPing
	desktop []byte
	qos     []byte
}

func testFrame(tb testing.TB, msg any) []byte {
	tb.Helper()
	raw, err := json.Marshal(msg)
	if err != nil {
		tb.Fatal(err)
	}
	return raw
}

func desktopLatencyFixture(tb testing.TB) *latencyFixture {
	tb.Helper()
	store := pairing.NewMemoryTrustStore()
	pub, _, err := pairing.GenerateKeypair()
	if err != nil {
		tb.Fatal(err)
	}
	if err := store.Add(pairing.Device{ID: "scene", Label: "Scene", PublicKey: pub}); err != nil {
		tb.Fatal(err)
	}
	s, err := NewServer(store, Hooks{RequireSource: true})
	if err != nil {
		tb.Fatal(err)
	}
	f := &latencyFixture{s: s, stall: make(chan stalledPing, 1)}
	for i, kind := range []TileKind{TileKindDesktop, TileKindAndroid} {
		a, b := net.Pipe()
		stop, done := make(chan struct{}), make(chan struct{})
		tb.Cleanup(func() {
			close(stop)
			a.Close()
			b.Close()
			<-done
		})
		go func() {
			defer close(done)
			reader, writer := bufio.NewReader(b), bufio.NewWriter(b)
			for {
				raw, bad, err := readLineBounded(reader, MaxLineBytes)
				if err != nil || bad {
					return
				}
				var e Envelope
				if err := json.Unmarshal(raw, &e); err != nil {
					return
				}
				if e.Type == TypeAck {
					continue
				}
				if e.Type == TypeSourcePing {
					select {
					case pause := <-f.stall:
						timer := time.NewTimer(phoneDelay)
						close(pause.started)
						select {
						case <-pause.resume:
						case <-timer.C:
						case <-stop:
							timer.Stop()
							return
						}
						timer.Stop()
					default:
					}
				}
				if writeAck(writer, okAck()) != nil {
					return
				}
			}
		}()
		id := uint32(i + 1)
		link := &sourceLink{conn: a, reader: bufio.NewReader(a), writer: bufio.NewWriter(a), allowed: func() bool { return true }}
		if kind == TileKindAndroid {
			link.viewport = &mobile.Viewport{DisplayWidth: 1080, DisplayHeight: 1920, X1: 1, Y1: 1}
			f.phone = link
		}
		_ = a.SetDeadline(time.Now().Add(2 * time.Second))
		if !s.attach(link, string(kind), TileUpsert{
			V: ProtocolVersion, Type: TypeTileUpsert, TileID: id, Kind: kind,
			Label: string(kind), Width: 1920, Height: 1080, Online: true,
		}) {
			tb.Fatal("could not attach fixture")
		}
	}
	f.qos = testFrame(tb, TileQoS{
		V: ProtocolVersion, Type: TypeTileQoS, TileID: 1, Visibility: VisibilityFocus,
		TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 6000,
	})
	f.desktop = testFrame(tb, InputEvent{
		V: ProtocolVersion, Type: TypeInputEvent, TileID: 1, Kind: InputKindPointerAbs, NX: .25, NY: .75,
	})
	if ack := s.processFrame(&connSession{authenticatedID: "scene"}, f.qos); !ack.OK {
		tb.Fatalf("could not focus desktop: %+v", ack)
	}
	return f
}

func (f *latencyFixture) startPhonePing(tb testing.TB) stalledPing {
	tb.Helper()
	p := stalledPing{make(chan struct{}), make(chan struct{}), make(chan bool, 1)}
	f.stall <- p
	go func() { p.done <- f.s.pingSource(2, f.phone) }()
	select {
	case <-p.started:
	case <-time.After(2 * time.Second):
		tb.Fatal("phone ping did not reach the fixture")
	}
	return p
}

func TestSlowPhoneDoesNotBlockUnrelatedDesktop(t *testing.T) {
	f := desktopLatencyFixture(t)
	p := f.startPhonePing(t)
	type outcome struct {
		name    string
		elapsed time.Duration
		ok      bool
	}
	out := make(chan outcome, 3)
	for _, op := range []struct {
		name string
		run  func() bool
	}{
		{"desktop input", func() bool { return f.s.processFrame(&connSession{authenticatedID: "scene"}, f.desktop).OK }},
		{"desktop QoS", func() bool { return f.s.processFrame(&connSession{authenticatedID: "scene"}, f.qos).OK }},
		{"status", func() bool { tiles, _ := f.s.OperatorStatus(); return len(tiles) == 2 }},
	} {
		go func() {
			begin := time.Now()
			ok := op.run()
			out <- outcome{op.name, time.Since(begin), ok}
		}()
	}
	for i := 0; i < cap(out); i++ {
		select {
		case r := <-out:
			t.Logf("%s during %s phone ping: %s", r.name, phoneDelay, r.elapsed)
			if !r.ok || r.elapsed >= phoneDelay/2 {
				t.Errorf("%s was blocked by the phone: %v, %s", r.name, r.ok, r.elapsed)
			}
		case <-time.After(2 * time.Second):
			t.Fatal("unrelated operation did not complete")
		}
	}
	select {
	case ok := <-p.done:
		if !ok {
			t.Fatal("phone did not recover its delayed ping")
		}
	case <-time.After(time.Second):
		t.Fatal("phone ping did not exit")
	}
}

// The stalled case waits for an actual phone ping, then times only desktop input.
func BenchmarkDesktopInput(b *testing.B) {
	for _, name := range []string{"idle", "slow_phone"} {
		b.Run(name, func(b *testing.B) {
			f := desktopLatencyFixture(b)
			sess := &connSession{authenticatedID: "scene"}
			b.ResetTimer()
			for i := 0; i < b.N; i++ {
				if name == "idle" {
					if ack := f.s.processFrame(sess, f.desktop); !ack.OK {
						b.Fatalf("input failed: %+v", ack)
					}
					continue
				}
				b.StopTimer()
				p := f.startPhonePing(b)
				b.StartTimer()
				ack := f.s.processFrame(sess, f.desktop)
				b.StopTimer()
				close(p.resume)
				if !<-p.done || !ack.OK {
					b.Fatalf("slow-phone fixture failed: %+v", ack)
				}
			}
		})
	}
}
