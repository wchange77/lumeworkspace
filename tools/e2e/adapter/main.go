// SPDX-License-Identifier: GPL-3.0-only
//
// Independent OS process simulating a Contract 3 / Contract 6 ingress adapter.
// Connects to lumehub via real AF_UNIX + Ed25519 challenge-response, handles
// source.request, source.attach (tile.qos, input.event, source.reset /
// input.release_all, source.evict with monotonic nanosecond timestamps),
// Contract 6 adapter.heartbeat + on_demand idle auto-exit, and drives
// lume-e2e-media-tx over real same-host media transport.
package main

import (
	"bufio"
	"crypto/ed25519"
	"crypto/rand"
	"encoding/base64"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"os"
	"os/exec"
	"strconv"
	"strings"
	"sync"
	"time"
)

var monoEpoch = time.Now()

func monoNowNs() int64 {
	return time.Since(monoEpoch).Nanoseconds()
}

type ackMsg struct {
	V         int    `json:"v"`
	Type      string `json:"type"`
	OK        bool   `json:"ok"`
	StateRev  uint64 `json:"state_rev,omitempty"`
	ErrorCode string `json:"error_code,omitempty"`
	Error     string `json:"error,omitempty"`
	Nonce     string `json:"nonce,omitempty"`
}

type envMsg struct {
	V    int    `json:"v"`
	Type string `json:"type"`
}

type busConn struct {
	conn net.Conn
	r    *bufio.Reader
	w    *bufio.Writer
}

func dialAndAuth(sockPath, deviceID string, priv ed25519.PrivateKey) (*busConn, error) {
	conn, err := net.DialTimeout("unix", sockPath, 3*time.Second)
	if err != nil {
		return nil, err
	}
	bc := &busConn{
		conn: conn,
		r:    bufio.NewReaderSize(conn, 4096),
		w:    bufio.NewWriterSize(conn, 4096),
	}
	ack, err := bc.roundTrip(map[string]any{
		"v": 1, "type": "auth.challenge", "device_id": deviceID,
	})
	if err != nil {
		_ = conn.Close()
		return nil, err
	}
	if !ack.OK || ack.Nonce == "" {
		_ = conn.Close()
		return nil, fmt.Errorf("auth.challenge rejected: %s %s", ack.ErrorCode, ack.Error)
	}
	transcript := []byte("lume-bus-v1\n" + deviceID + "\n" + ack.Nonce)
	sig := ed25519.Sign(priv, transcript)
	vAck, err := bc.roundTrip(map[string]any{
		"v": 1, "type": "auth.verify", "device_id": deviceID,
		"signature": base64.StdEncoding.EncodeToString(sig),
	})
	if err != nil {
		_ = conn.Close()
		return nil, err
	}
	if !vAck.OK {
		_ = conn.Close()
		return nil, fmt.Errorf("auth.verify rejected: %s %s", vAck.ErrorCode, vAck.Error)
	}
	return bc, nil
}

func (b *busConn) writeJSON(v any) error {
	raw, err := json.Marshal(v)
	if err != nil {
		return err
	}
	raw = append(raw, '\n')
	if _, err := b.w.Write(raw); err != nil {
		return err
	}
	return b.w.Flush()
}

func (b *busConn) readLine() ([]byte, error) {
	line, err := b.r.ReadBytes('\n')
	if err != nil {
		return nil, err
	}
	return []byte(strings.TrimRight(string(line), "\r\n")), nil
}

func (b *busConn) roundTrip(v any) (ackMsg, error) {
	var ack ackMsg
	_ = b.conn.SetDeadline(time.Now().Add(3 * time.Second))
	defer func() { _ = b.conn.SetDeadline(time.Time{}) }()
	if err := b.writeJSON(v); err != nil {
		return ack, err
	}
	line, err := b.readLine()
	if err != nil {
		return ack, err
	}
	if err := json.Unmarshal(line, &ack); err != nil {
		return ack, err
	}
	return ack, nil
}

func (b *busConn) close() {
	if b != nil && b.conn != nil {
		_ = b.conn.Close()
	}
}

type adapterState struct {
	mu              sync.Mutex
	attached        bool
	evicted         bool
	heldKeys        map[uint32]bool
	maxHeldKeys     int
	keyEvents       int
	releaseTSNs     int64
	evictTSNs       int64
	evictTileID     uint32
	evictReason     string
	evictReplacedBy uint32
	lastQosVis      string
	attachConn      *busConn
}

type mediaTxProc struct {
	cmd    *exec.Cmd
	stdin  io.WriteCloser
	stdout *bufio.Reader
}

func startMediaTx(binPath string) (*mediaTxProc, error) {
	if binPath == "" {
		return nil, errors.New("media-tx-bin not configured")
	}
	cmd := exec.Command(binPath)
	cmd.Stderr = os.Stderr
	inPipe, err := cmd.StdinPipe()
	if err != nil {
		return nil, err
	}
	outPipe, err := cmd.StdoutPipe()
	if err != nil {
		return nil, err
	}
	if err := cmd.Start(); err != nil {
		return nil, err
	}
	r := bufio.NewReader(outPipe)
	readyLine, err := r.ReadString('\n')
	if err != nil {
		_ = cmd.Process.Kill()
		_ = cmd.Wait()
		return nil, fmt.Errorf("media-tx ready failed: %w", err)
	}
	if !strings.Contains(readyLine, `"ready":true`) {
		_ = cmd.Process.Kill()
		_ = cmd.Wait()
		return nil, fmt.Errorf("unexpected media-tx banner: %s", readyLine)
	}
	return &mediaTxProc{cmd: cmd, stdin: inPipe, stdout: r}, nil
}

func (m *mediaTxProc) call(line string) (string, error) {
	if _, err := io.WriteString(m.stdin, line+"\n"); err != nil {
		return "", err
	}
	resp, err := m.stdout.ReadString('\n')
	if err != nil {
		return "", err
	}
	return strings.TrimRight(resp, "\r\n"), nil
}

func (m *mediaTxProc) close() error {
	if m == nil {
		return nil
	}
	_, _ = m.call("QUIT")
	_ = m.stdin.Close()
	return m.cmd.Wait()
}

func emitJSON(v any) {
	raw, _ := json.Marshal(v)
	fmt.Println(string(raw))
}

func main() {
	busSock := flag.String("bus-sock", "", "lumehub Unix socket path")
	deviceID := flag.String("device-id", "", "enrolled local device ID")
	adapterName := flag.String("adapter", "sim", "Contract 6 adapter name")
	protocol := flag.String("protocol", "scrcpy", "Contract 3 consent protocol")
	tileKind := flag.String("kind", "scrcpy", "Contract 3 tile kind")
	tileID := flag.Uint("tile-id", 1, "Contract 3 tile_id")
	peerID := flag.String("peer-id", "peer-1", "Contract 3 peer_id")
	label := flag.String("label", "SimSource", "tile label")
	authStrength := flag.String("auth-strength", "cryptographic", "Contract 3 v0.3 auth_strength")
	mediaTxBin := flag.String("media-tx-bin", "", "path to lume-e2e-media-tx binary")
	activation := flag.String("activation", "always_on", "always_on or on_demand")
	idleTimeoutMs := flag.Int("idle-timeout-ms", 0, "Contract 6 idle timeout in ms for on_demand exit")
	heartbeatMs := flag.Int("heartbeat-ms", 500, "Contract 6 heartbeat interval in ms")
	keyFile := flag.String("key-file", "", "optional path to persist/reuse 32-byte Ed25519 seed across restarts")
	flag.Parse()

	if *busSock == "" || *deviceID == "" {
		fmt.Fprintln(os.Stderr, "lume-e2e-adapter: -bus-sock and -device-id are required")
		os.Exit(2)
	}

	var pub ed25519.PublicKey
	var priv ed25519.PrivateKey
	var err error
	if *keyFile != "" {
		if seed, rerr := os.ReadFile(*keyFile); rerr == nil && len(seed) == ed25519.SeedSize {
			priv = ed25519.NewKeyFromSeed(seed)
			pub = priv.Public().(ed25519.PublicKey)
		} else {
			pub, priv, err = ed25519.GenerateKey(rand.Reader)
			if err != nil {
				fmt.Fprintf(os.Stderr, "lume-e2e-adapter: keygen: %v\n", err)
				os.Exit(1)
			}
			if werr := os.WriteFile(*keyFile, priv.Seed(), 0o600); werr != nil {
				fmt.Fprintf(os.Stderr, "lume-e2e-adapter: write key-file: %v\n", werr)
				os.Exit(1)
			}
		}
	} else {
		pub, priv, err = ed25519.GenerateKey(rand.Reader)
		if err != nil {
			fmt.Fprintf(os.Stderr, "lume-e2e-adapter: keygen: %v\n", err)
			os.Exit(1)
		}
	}

	emitJSON(map[string]any{
		"ready":      true,
		"pid":        os.Getpid(),
		"device_id":  *deviceID,
		"public_key": base64.StdEncoding.EncodeToString(pub),
	})

	stdin := bufio.NewScanner(os.Stdin)

	if *activation == "on_demand" && *idleTimeoutMs > 0 {
		// Wait for orchestrator START signal after pubkey enrollment.
		if !stdin.Scan() {
			os.Exit(1)
		}
		ctrl, err := dialAndAuth(*busSock, *deviceID, priv)
		if err != nil {
			fmt.Fprintf(os.Stderr, "lume-e2e-adapter(on_demand): auth failed: %v\n", err)
			os.Exit(1)
		}
		defer ctrl.close()

		sendHB := func(state string, idleMs uint64) error {
			ack, err := ctrl.roundTrip(map[string]any{
				"v":             1,
				"type":          "adapter.heartbeat",
				"adapter":       *adapterName,
				"state":         state,
				"auth_strength": *authStrength,
				"idle_ms":       idleMs,
				"rss_mb":        18,
				"open_fds":      12,
				"active_tiles":  0,
			})
			if err != nil {
				return err
			}
			if !ack.OK {
				return fmt.Errorf("heartbeat(%s) rejected: %s %s", state, ack.ErrorCode, ack.Error)
			}
			return nil
		}

		states := make([]string, 0, 8)
		if err := sendHB("starting", 0); err != nil {
			fmt.Fprintf(os.Stderr, "lume-e2e-adapter: %v\n", err)
			os.Exit(1)
		}
		states = append(states, "starting")

		idleStart := time.Now()
		interval := time.Duration(*heartbeatMs) * time.Millisecond
		if interval < 100*time.Millisecond {
			interval = 100 * time.Millisecond
		}
		for {
			elapsedMs := uint64(time.Since(idleStart).Milliseconds())
			if int(elapsedMs) >= *idleTimeoutMs {
				if err := sendHB("draining", elapsedMs); err != nil {
					fmt.Fprintf(os.Stderr, "lume-e2e-adapter: %v\n", err)
					os.Exit(1)
				}
				states = append(states, "draining")
				if err := sendHB("stopped", elapsedMs); err != nil {
					fmt.Fprintf(os.Stderr, "lume-e2e-adapter: %v\n", err)
					os.Exit(1)
				}
				states = append(states, "stopped")
				emitJSON(map[string]any{
					"exited_idle": true,
					"pid":         os.Getpid(),
					"adapter":     *adapterName,
					"idle_ms":     elapsedMs,
					"states":      states,
				})
				return
			}
			if err := sendHB("idle", elapsedMs); err != nil {
				fmt.Fprintf(os.Stderr, "lume-e2e-adapter: %v\n", err)
				os.Exit(1)
			}
			states = append(states, "idle")
			remain := time.Duration(*idleTimeoutMs)*time.Millisecond - time.Since(idleStart)
			if remain <= 0 {
				continue
			}
			if remain < interval {
				time.Sleep(remain + 5*time.Millisecond)
			} else {
				time.Sleep(interval)
			}
		}
	}

	var ctrl *busConn
	var media *mediaTxProc
	var attachWG sync.WaitGroup
	st := &adapterState{heldKeys: make(map[uint32]bool)}

	stopAttach := func() {
		st.mu.Lock()
		ac := st.attachConn
		st.attachConn = nil
		st.mu.Unlock()
		if ac != nil {
			ac.close()
		}
		attachWG.Wait()
	}

	for stdin.Scan() {
		line := strings.TrimSpace(stdin.Text())
		if line == "" {
			continue
		}
		parts := strings.Fields(line)
		cmd := parts[0]

		switch cmd {
		case "AUTH":
			if ctrl != nil {
				ctrl.close()
				ctrl = nil
			}
			c, err := dialAndAuth(*busSock, *deviceID, priv)
			if err != nil {
				emitJSON(map[string]any{"ok": false, "error": err.Error()})
				continue
			}
			ctrl = c
			emitJSON(map[string]any{"ok": true, "pid": os.Getpid()})

		case "DISCONNECT_CTRL":
			if ctrl != nil {
				ctrl.close()
				ctrl = nil
			}
			emitJSON(map[string]any{"ok": true})

		case "REQUEST":
			if ctrl == nil || len(parts) < 2 {
				emitJSON(map[string]any{"ok": false, "error": "not authenticated or missing req_id"})
				continue
			}
			req := map[string]any{
				"v":             1,
				"type":          "source.request",
				"req_id":        parts[1],
				"protocol":      *protocol,
				"peer_id":       *peerID,
				"label":         *label,
				"auth_strength": *authStrength,
			}
			ack, err := ctrl.roundTrip(req)
			if err != nil {
				emitJSON(map[string]any{"ok": false, "error": err.Error()})
				continue
			}
			emitJSON(map[string]any{
				"ok":         true,
				"ack_ok":     ack.OK,
				"state_rev":  ack.StateRev,
				"error_code": ack.ErrorCode,
				"error":      ack.Error,
			})

		case "HEARTBEAT":
			if ctrl == nil || len(parts) < 4 {
				emitJSON(map[string]any{"ok": false, "error": "bad HEARTBEAT args"})
				continue
			}
			idleVal, _ := strconv.ParseUint(parts[2], 10, 64)
			activeVal, _ := strconv.ParseUint(parts[3], 10, 32)
			ack, err := ctrl.roundTrip(map[string]any{
				"v":             1,
				"type":          "adapter.heartbeat",
				"adapter":       *adapterName,
				"state":         parts[1],
				"auth_strength": *authStrength,
				"idle_ms":       idleVal,
				"rss_mb":        20,
				"open_fds":      14,
				"active_tiles":  activeVal,
			})
			if err != nil {
				emitJSON(map[string]any{"ok": false, "error": err.Error()})
				continue
			}
			emitJSON(map[string]any{"ok": true, "ack_ok": ack.OK, "state_rev": ack.StateRev, "error_code": ack.ErrorCode})

		case "ATTACH":
			w, h := 1920, 1080
			if len(parts) >= 3 {
				if pw, err := strconv.Atoi(parts[1]); err == nil && pw > 0 {
					w = pw
				}
				if ph, err := strconv.Atoi(parts[2]); err == nil && ph > 0 {
					h = ph
				}
			}
			stopAttach()
			ac, err := dialAndAuth(*busSock, *deviceID, priv)
			if err != nil {
				emitJSON(map[string]any{"ok": false, "error": err.Error()})
				continue
			}
			attachFrame := map[string]any{
				"v":             1,
				"type":          "source.attach",
				"tile_id":       uint32(*tileID),
				"kind":          *tileKind,
				"label":         *label,
				"width":         w,
				"height":        h,
				"online":        true,
				"audio_active":  true,
				"single_window": false,
			}
			ack, err := ac.roundTrip(attachFrame)
			if err != nil || !ack.OK {
				ac.close()
				emitJSON(map[string]any{"ok": false, "error": fmt.Sprintf("source.attach failed: %v %+v", err, ack)})
				continue
			}
			st.mu.Lock()
			st.attachConn = ac
			st.attached = true
			st.evicted = false
			st.releaseTSNs = 0
			st.evictTSNs = 0
			st.maxHeldKeys = 0
			st.keyEvents = 0
			st.heldKeys = make(map[uint32]bool)
			st.mu.Unlock()

			initialQoSDone := make(chan error, 1)
			attachWG.Add(1)
			go func(conn *busConn) {
				sentInit := false
				var initErr error
				defer func() {
					if !sentInit {
						if initErr == nil {
							initErr = errors.New("attach reader exited before initial tile.qos")
						}
						initialQoSDone <- initErr
					}
					st.mu.Lock()
					st.attached = false
					st.mu.Unlock()
					conn.close()
					attachWG.Done()
				}()
				for {
					_ = conn.conn.SetReadDeadline(time.Now().Add(3 * time.Second))
					raw, err := conn.readLine()
					if err != nil {
						initErr = err
						return
					}
					var env envMsg
					if err := json.Unmarshal(raw, &env); err != nil {
						initErr = err
						return
					}
					switch env.Type {
					case "tile.qos":
						var q struct {
							Visibility string `json:"visibility"`
						}
						_ = json.Unmarshal(raw, &q)
						st.mu.Lock()
						st.lastQosVis = q.Visibility
						st.mu.Unlock()
						_ = conn.writeJSON(map[string]any{"v": 1, "type": "ack", "ok": true})
						if !sentInit {
							sentInit = true
							initialQoSDone <- nil
						}
					case "source.ping":
						_ = conn.writeJSON(map[string]any{"v": 1, "type": "ack", "ok": true})
					case "input.event":
						var ev struct {
							Kind string `json:"kind"`
							Code uint32 `json:"code"`
							Down bool   `json:"down"`
						}
						_ = json.Unmarshal(raw, &ev)
						st.mu.Lock()
						st.keyEvents++
						if ev.Kind == "key" || ev.Kind == "mouse_btn" {
							if ev.Down {
								st.heldKeys[ev.Code] = true
								if len(st.heldKeys) > st.maxHeldKeys {
									st.maxHeldKeys = len(st.heldKeys)
								}
							} else {
								delete(st.heldKeys, ev.Code)
							}
						}
						st.mu.Unlock()
						_ = conn.writeJSON(map[string]any{"v": 1, "type": "ack", "ok": true})
					case "source.reset", "input.release_all":
						ts := monoNowNs()
						st.mu.Lock()
						if st.releaseTSNs == 0 {
							st.releaseTSNs = ts
						}
						clear(st.heldKeys)
						st.mu.Unlock()
						_ = conn.writeJSON(map[string]any{"v": 1, "type": "ack", "ok": true})
					case "source.evict":
						ts := monoNowNs()
						var ev struct {
							TileID           uint32 `json:"tile_id"`
							Reason           string `json:"reason"`
							ReplacedByTileID uint32 `json:"replaced_by_tile_id"`
						}
						_ = json.Unmarshal(raw, &ev)
						st.mu.Lock()
						st.evictTSNs = ts
						st.evicted = true
						st.attached = false
						st.evictTileID = ev.TileID
						st.evictReason = ev.Reason
						st.evictReplacedBy = ev.ReplacedByTileID
						clear(st.heldKeys)
						st.mu.Unlock()
						_ = conn.writeJSON(map[string]any{"v": 1, "type": "ack", "ok": true})
						return
					default:
						_ = conn.writeJSON(map[string]any{"v": 1, "type": "ack", "ok": true})
					}
				}
			}(ac)

			if err := <-initialQoSDone; err != nil {
				emitJSON(map[string]any{"ok": false, "error": err.Error()})
				continue
			}
			emitJSON(map[string]any{"ok": true, "attached": true, "tile_id": uint32(*tileID)})

		case "STATE":
			mediaPID := 0
			if media != nil && media.cmd != nil && media.cmd.Process != nil {
				mediaPID = media.cmd.Process.Pid
			}
			st.mu.Lock()
			out := map[string]any{
				"ok":                true,
				"pid":               os.Getpid(),
				"media_pid":         mediaPID,
				"attached":          st.attached,
				"evicted":           st.evicted,
				"held_keys":         len(st.heldKeys),
				"max_held_keys":     st.maxHeldKeys,
				"key_events":        st.keyEvents,
				"release_ts_ns":     st.releaseTSNs,
				"evict_ts_ns":       st.evictTSNs,
				"evict_tile_id":     st.evictTileID,
				"evict_reason":      st.evictReason,
				"evict_replaced_by": st.evictReplacedBy,
				"last_qos_vis":      st.lastQosVis,
			}
			st.mu.Unlock()
			emitJSON(out)

		case "MEDIA_CONNECT":
			if len(parts) < 4 {
				emitJSON(map[string]any{"ok": false, "error": "bad MEDIA_CONNECT args"})
				continue
			}
			if media == nil {
				m, err := startMediaTx(*mediaTxBin)
				if err != nil {
					emitJSON(map[string]any{"ok": false, "error": err.Error()})
					continue
				}
				media = m
			}
			resp, err := media.call(fmt.Sprintf("CONNECT %s %s %s", parts[1], parts[2], parts[3]))
			if err != nil {
				emitJSON(map[string]any{"ok": false, "error": err.Error()})
				continue
			}
			fmt.Println(resp)

		case "MEDIA_CONNECT_NET":
			if len(parts) < 6 {
				emitJSON(map[string]any{"ok": false, "error": "bad MEDIA_CONNECT_NET args"})
				continue
			}
			if media == nil {
				m, err := startMediaTx(*mediaTxBin)
				if err != nil {
					emitJSON(map[string]any{"ok": false, "error": err.Error()})
					continue
				}
				media = m
			}
			cmdLine := fmt.Sprintf("CONNECT_NET %s %s %s %s %s", parts[1], parts[2], parts[3], parts[4], parts[5])
			if len(parts) >= 7 {
				cmdLine += " " + parts[6]
			}
			resp, err := media.call(cmdLine)
			if err != nil {
				emitJSON(map[string]any{"ok": false, "error": err.Error()})
				continue
			}
			fmt.Println(resp)

		case "MEDIA_SEND":
			if media == nil || len(parts) < 5 {
				emitJSON(map[string]any{"ok": false, "error": "media not connected or bad MEDIA_SEND"})
				continue
			}
			resp, err := media.call(fmt.Sprintf("SEND %s %s %s %s", parts[1], parts[2], parts[3], parts[4]))
			if err != nil {
				emitJSON(map[string]any{"ok": false, "error": err.Error()})
				continue
			}
			fmt.Println(resp)

		case "MEDIA_POLL_IDR":
			if media == nil || len(parts) < 2 {
				emitJSON(map[string]any{"ok": false, "error": "media not connected or bad MEDIA_POLL_IDR"})
				continue
			}
			resp, err := media.call(fmt.Sprintf("POLL_IDR %s", parts[1]))
			if err != nil {
				emitJSON(map[string]any{"ok": false, "error": err.Error()})
				continue
			}
			fmt.Println(resp)

		case "MEDIA_CLOSE":
			if media != nil {
				err := media.close()
				media = nil
				if err != nil {
					emitJSON(map[string]any{"ok": false, "error": err.Error()})
					continue
				}
			}
			emitJSON(map[string]any{"ok": true})

		case "QUIT":
			stopAttach()
			if ctrl != nil {
				ctrl.close()
				ctrl = nil
			}
			if media != nil {
				if err := media.close(); err != nil {
					fmt.Fprintf(os.Stderr, "lume-e2e-adapter: media-tx exit error: %v\n", err)
					os.Exit(1)
				}
				media = nil
			}
			emitJSON(map[string]any{"ok": true, "quit": true})
			return

		default:
			emitJSON(map[string]any{"ok": false, "error": "unknown command"})
		}
	}

	stopAttach()
	if ctrl != nil {
		ctrl.close()
	}
	if media != nil {
		_ = media.close()
	}
}
