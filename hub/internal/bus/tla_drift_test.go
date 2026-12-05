// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"testing"
)

type tlaFingerprintDoc struct {
	Spec          string            `json:"spec"`
	Normalization string            `json:"normalization"`
	Functions     map[string]string `json:"functions"`
}

// Exact expected 17 Go + 9 C function keys mirrored by tools/tla/hub_slots/HubSlots.tla.
var expectedTLAFingerprintKeys = []string{
	"hub/internal/bus/slots.go:SetSlotLimitWithBaseRev",
	"hub/internal/bus/slots.go:SetAudioRoute",
	"hub/internal/bus/slots.go:submitSourceRequest",
	"hub/internal/bus/slots.go:ResolveSourceDecisionFor",
	"hub/internal/bus/slots.go:ForgetRememberedPeerWithBaseRev",
	"hub/internal/bus/slots.go:activeRemoteAndOldestLocked",
	"hub/internal/bus/slots.go:allocateSlotLocked",
	"hub/internal/bus/slots.go:compactSlotsLocked",
	"hub/internal/bus/slots.go:evictForSlotLocked",
	"hub/internal/bus/slots.go:evictTileLocked",
	"hub/internal/bus/slots.go:dispatchEvictions",
	"hub/internal/bus/server.go:NewServer",
	"hub/internal/bus/server.go:bumpStateRevLocked",
	"hub/internal/bus/server.go:checkBaseRevLocked",
	"hub/internal/bus/server.go:handleTileUpsert",
	"hub/internal/bus/gateway.go:attach",
	"hub/internal/bus/gateway.go:detach",
	"rtc/src/tile_fence.c:lume_tile_fence_init",
	"rtc/src/tile_fence.c:lume_tile_fence_mark_bus_evicted",
	"rtc/src/tile_fence.c:lume_tile_fence_mark_render_released",
	"rtc/src/tile_fence.c:lume_tile_fence_claim_destroy",
	"rtc/src/tile_fence.c:lume_tile_fence_abort_destroy",
	"rtc/src/tile_fence.c:lume_tile_fence_finish_destroy",
	"rtc/src/tile_fence.c:lume_tile_fence_try_destroy",
	"rtc/src/rtc_android.c:lume_rtc_tile_mark_bus_evicted",
	"rtc/src/rtc_android.c:lume_rtc_tile_destroy_fenced",
}

func extractBraceBlockForDrift(src string, startOffset int, allowRawBacktick bool) (string, bool) {
	n := len(src)
	i := startOffset
	depth := 0
	seenOpen := false
	for i < n {
		ch := src[i]
		var nxt byte
		if i+1 < n {
			nxt = src[i+1]
		}
		if ch == '/' && nxt == '/' {
			i += 2
			for i < n && src[i] != '\n' {
				i++
			}
			continue
		}
		if ch == '/' && nxt == '*' {
			i += 2
			for i+1 < n && !(src[i] == '*' && src[i+1] == '/') {
				i++
			}
			if i+2 <= n {
				i += 2
			} else {
				i = n
			}
			continue
		}
		if ch == '"' || ch == '\'' {
			quote := ch
			i++
			for i < n {
				if src[i] == '\\' && i+1 < n {
					i += 2
					continue
				}
				if src[i] == quote {
					i++
					break
				}
				i++
			}
			continue
		}
		if allowRawBacktick && ch == '`' {
			i++
			for i < n && src[i] != '`' {
				i++
			}
			if i < n {
				i++
			}
			continue
		}
		if ch == '{' {
			depth++
			seenOpen = true
		} else if ch == '}' {
			if seenOpen {
				depth--
				if depth == 0 {
					return src[startOffset : i+1], true
				}
			}
		} else if ch == ';' && !seenOpen {
			return "", false
		}
		i++
	}
	return "", false
}

func extractGoFunctionForDrift(src, funcName string) (string, bool) {
	norm := strings.ReplaceAll(src, "\r\n", "\n")
	pat := regexp.MustCompile(`(?m)^func\s+(?:\([^)]*\)\s+)?` + regexp.QuoteMeta(funcName) + `\s*\(`)
	loc := pat.FindStringIndex(norm)
	if loc == nil {
		return "", false
	}
	return extractBraceBlockForDrift(norm, loc[0], true)
}

func extractCFunctionForDrift(src, funcName string) (string, bool) {
	norm := strings.ReplaceAll(src, "\r\n", "\n")
	pat := regexp.MustCompile(`(?m)^[A-Za-z_][A-Za-z0-9_\s\*]*\b` + regexp.QuoteMeta(funcName) + `\s*\(`)
	locs := pat.FindAllStringIndex(norm, -1)
	for _, loc := range locs {
		prefix := norm[loc[0]:loc[1]]
		if strings.HasPrefix(prefix, " ") || strings.HasPrefix(prefix, "\t") ||
			strings.HasPrefix(prefix, "/*") || strings.HasPrefix(prefix, "*") ||
			strings.HasPrefix(prefix, "//") || strings.HasPrefix(prefix, "#") {
			continue
		}
		if body, ok := extractBraceBlockForDrift(norm, loc[0], false); ok {
			return body, true
		}
	}
	return "", false
}

func canonicalizeForTLADrift(src string, allowRawBacktick bool) string {
	norm := strings.ReplaceAll(src, "\r\n", "\n")
	n := len(norm)
	i := 0
	var lines []string
	var cur strings.Builder
	lineHasRaw := false

	flushLine := func() {
		s := cur.String()
		if lineHasRaw {
			lines = append(lines, s)
		} else {
			trimmed := strings.Trim(s, " \t")
			if trimmed != "" {
				lines = append(lines, trimmed)
			}
		}
		cur.Reset()
		lineHasRaw = false
	}

	for i < n {
		ch := norm[i]
		var nxt byte
		if i+1 < n {
			nxt = norm[i+1]
		}
		if ch == '/' && nxt == '/' {
			i += 2
			for i < n && norm[i] != '\n' {
				i++
			}
			continue
		}
		if ch == '/' && nxt == '*' {
			i += 2
			sawNL := false
			for i+1 < n && !(norm[i] == '*' && norm[i+1] == '/') {
				if norm[i] == '\n' {
					sawNL = true
				}
				i++
			}
			if i+2 <= n {
				i += 2
			} else {
				i = n
			}
			if sawNL {
				flushLine()
			} else {
				cur.WriteByte(' ')
			}
			continue
		}
		if ch == '"' || ch == '\'' {
			quote := ch
			cur.WriteByte(ch)
			i++
			for i < n {
				c := norm[i]
				cur.WriteByte(c)
				if c == '\\' && i+1 < n {
					cur.WriteByte(norm[i+1])
					i += 2
					continue
				}
				i++
				if c == quote {
					break
				}
			}
			continue
		}
		if allowRawBacktick && ch == '`' {
			lineHasRaw = true
			cur.WriteByte(ch)
			i++
			for i < n {
				c := norm[i]
				if c == '\n' {
					flushLine()
					lineHasRaw = true
					i++
					continue
				}
				cur.WriteByte(c)
				i++
				if c == '`' {
					break
				}
			}
			continue
		}
		if ch == '\n' {
			flushLine()
			i++
			continue
		}
		cur.WriteByte(ch)
		i++
	}
	if cur.Len() > 0 {
		flushLine()
	}
	return strings.Join(lines, "\n")
}

// TestTLASpecDriftGuard independently verifies the exact 17 Go + 9 C mirrored function
// key set, core surround-slot constants, and SHA-256 fingerprints against
// tools/tla/hub_slots/fingerprints.json.
func TestTLASpecDriftGuard(t *testing.T) {
	// Guard core slot constants mirrored by HubSlots.tla.
	if DefaultSurroundSlots != 3 || MaxSurroundSlots != 6 {
		t.Fatalf("surround slot constants drifted: default=%d max=%d (want 3, 6) — update HubSlots.tla", DefaultSurroundSlots, MaxSurroundSlots)
	}
	wantOrder := [MaxSurroundSlots]int{1, 2, 0, 3, 4, 5}
	if slotPreferenceOrder != wantOrder {
		t.Fatalf("slotPreferenceOrder drifted: got %v, want %v — update HubSlots.tla SlotPreferenceOrder", slotPreferenceOrder, wantOrder)
	}

	repoRoot := filepath.Clean(filepath.Join("..", "..", ".."))
	fpPath := filepath.Join(repoRoot, "tools", "tla", "hub_slots", "fingerprints.json")
	raw, err := os.ReadFile(fpPath)
	if err != nil {
		t.Fatalf("read TLA+ fingerprints %s: %v", fpPath, err)
	}
	var doc tlaFingerprintDoc
	if err := json.Unmarshal(raw, &doc); err != nil {
		t.Fatalf("parse TLA+ fingerprints: %v", err)
	}

	// Enforce exact expected 26-function key set (17 Go + 9 C): no missing, no extra keys.
	expectedSet := make(map[string]struct{}, len(expectedTLAFingerprintKeys))
	for _, k := range expectedTLAFingerprintKeys {
		expectedSet[k] = struct{}{}
		if _, ok := doc.Functions[k]; !ok {
			t.Errorf("missing expected key %q in fingerprints.json", k)
		}
	}
	for k := range doc.Functions {
		if _, ok := expectedSet[k]; !ok {
			t.Errorf("unexpected extra key %q in fingerprints.json (update expectedTLAFingerprintKeys)", k)
		}
	}

	fileCache := make(map[string]string)
	for _, key := range expectedTLAFingerprintKeys {
		recordedHash, ok := doc.Functions[key]
		if !ok {
			continue
		}
		relPath, funcName, cutOK := strings.Cut(key, ":")
		if !cutOK {
			t.Fatalf("malformed fingerprint key %q", key)
		}
		src, cached := fileCache[relPath]
		if !cached {
			data, err := os.ReadFile(filepath.Join(repoRoot, filepath.FromSlash(relPath)))
			if err != nil {
				t.Fatalf("read covered source file %s: %v", relPath, err)
			}
			src = string(data)
			fileCache[relPath] = src
		}
		var body string
		var found bool
		allowRaw := strings.HasSuffix(relPath, ".go")
		if allowRaw {
			body, found = extractGoFunctionForDrift(src, funcName)
		} else {
			body, found = extractCFunctionForDrift(src, funcName)
		}
		if !found {
			t.Errorf("covered function %s missing; update tools/tla/hub_slots/HubSlots.tla and fingerprints.json", key)
			continue
		}
		canon := canonicalizeForTLADrift(body, allowRaw)
		sum := sha256.Sum256([]byte(canon))
		actualHash := hex.EncodeToString(sum[:])
		if actualHash != recordedHash {
			t.Errorf("TLA+ drift in %s: recorded=%s actual=%s — update tools/tla/hub_slots/HubSlots.tla, run bash tools/tla/hub_slots/run.sh, then python3 tools/tla/hub_slots/test_tla_drift.py --update",
				key, recordedHash[:12], actualHash[:12])
		}
	}
}

// TestTLADriftExtractorEdgeCases mirrors test_drift_guard_edge_cases in test_tla_drift.py.
func TestTLADriftExtractorEdgeCases(t *testing.T) {
	// 1. Column-0 '}' inside a Go raw string literal must not truncate extraction.
	rawBraceA := "func Foo() string {\n\ts := `line1\n}\nline2`\n\treturn s + \"a\"\n}\n"
	rawBraceB := "func Foo() string {\n\ts := `line1\n}\nline2`\n\treturn s + \"b\"\n}\n"
	bodyA, okA := extractGoFunctionForDrift(rawBraceA, "Foo")
	bodyB, okB := extractGoFunctionForDrift(rawBraceB, "Foo")
	if !okA || !okB || !strings.Contains(bodyA, `return s + "a"`) {
		t.Fatalf("raw-string column-0 brace truncated extraction: okA=%v okB=%v bodyA=%q", okA, okB, bodyA)
	}
	if canonicalizeForTLADrift(bodyA, true) == canonicalizeForTLADrift(bodyB, true) {
		t.Fatal("raw-string function mutation was not detected")
	}

	// 2. Meaningful whitespace inside string literals must change canonical output.
	wsA := "func Bar() string {\n\treturn \"a  b\"\n}\n"
	wsB := "func Bar() string {\n\treturn \"a b\"\n}\n"
	bA, _ := extractGoFunctionForDrift(wsA, "Bar")
	bB, _ := extractGoFunctionForDrift(wsB, "Bar")
	if canonicalizeForTLADrift(bA, true) == canonicalizeForTLADrift(bB, true) {
		t.Fatal("string literal whitespace change was silently lost")
	}

	// 3. Trailing inline comments must not cause false-positive drift; URLs inside strings stay intact.
	cPlain := "func Baz() string {\n\tx := \"http://example.invalid\"\n\treturn x\n}\n"
	cComment := "func Baz() string {\n\tx := \"http://example.invalid\" // trailing note\n\treturn x /* block */\n}\n"
	pA, _ := extractGoFunctionForDrift(cPlain, "Baz")
	pB, _ := extractGoFunctionForDrift(cComment, "Baz")
	if canonicalizeForTLADrift(pA, true) != canonicalizeForTLADrift(pB, true) {
		t.Fatalf("trailing inline comment caused false-positive drift:\nA=%q\nB=%q",
			canonicalizeForTLADrift(pA, true), canonicalizeForTLADrift(pB, true))
	}
}
