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

func extractGoFunctionForDrift(lines []string, funcName string) (string, bool) {
	pat := regexp.MustCompile(`^func\s+(?:\([^)]*\)\s+)?` + regexp.QuoteMeta(funcName) + `\s*\(`)
	start := -1
	for i, line := range lines {
		if pat.MatchString(line) {
			start = i
			break
		}
	}
	if start < 0 {
		return "", false
	}
	trimmedStart := strings.TrimRight(lines[start], "\r\n \t")
	if strings.HasSuffix(trimmedStart, "}") && strings.Contains(trimmedStart, "{") {
		return lines[start], true
	}
	for i := start + 1; i < len(lines); i++ {
		if strings.TrimRight(lines[i], "\r\n \t") == "}" {
			return strings.Join(lines[start:i+1], "\n"), true
		}
	}
	return "", false
}

func canonicalizeForTLADrift(src string) string {
	var out []string
	inBlockComment := false
	for _, raw := range strings.Split(strings.ReplaceAll(src, "\r\n", "\n"), "\n") {
		line := strings.TrimSpace(raw)
		if line == "" {
			continue
		}
		if inBlockComment {
			if idx := strings.Index(line, "*/"); idx >= 0 {
				after := strings.TrimSpace(line[idx+2:])
				inBlockComment = false
				if after != "" && !strings.HasPrefix(after, "//") {
					out = append(out, after)
				}
			}
			continue
		}
		if strings.HasPrefix(line, "//") {
			continue
		}
		if strings.HasPrefix(line, "/*") {
			if idx := strings.Index(line, "*/"); idx >= 0 {
				after := strings.TrimSpace(line[idx+2:])
				if after != "" && !strings.HasPrefix(after, "//") {
					out = append(out, after)
				}
			} else {
				inBlockComment = true
			}
			continue
		}
		out = append(out, line)
	}
	return strings.Join(out, "\n")
}

// TestTLASpecDriftGuard ensures every Go state-machine function mirrored by
// tools/tla/hub_slots/HubSlots.tla stays in sync with tools/tla/hub_slots/fingerprints.json.
// If this test fails, update HubSlots.tla, re-run bash tools/tla/hub_slots/run.sh,
// and refresh fingerprints with: python3 tools/tla/hub_slots/test_tla_drift.py --update
func TestTLASpecDriftGuard(t *testing.T) {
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
	if len(doc.Functions) == 0 {
		t.Fatal("TLA+ fingerprints.json has no covered functions")
	}

	fileCache := make(map[string][]string)
	checkedGo := 0
	for key, recordedHash := range doc.Functions {
		relPath, funcName, ok := strings.Cut(key, ":")
		if !ok {
			t.Fatalf("malformed fingerprint key %q", key)
		}
		if !strings.HasPrefix(relPath, "hub/internal/bus/") || !strings.HasSuffix(relPath, ".go") {
			continue
		}
		lines, cached := fileCache[relPath]
		if !cached {
			data, err := os.ReadFile(filepath.Join(repoRoot, filepath.FromSlash(relPath)))
			if err != nil {
				t.Fatalf("read covered Go file %s: %v", relPath, err)
			}
			lines = strings.Split(strings.ReplaceAll(string(data), "\r\n", "\n"), "\n")
			fileCache[relPath] = lines
		}
		body, found := extractGoFunctionForDrift(lines, funcName)
		if !found {
			t.Errorf("covered Go function %s missing; update tools/tla/hub_slots/HubSlots.tla and fingerprints.json", key)
			continue
		}
		canon := canonicalizeForTLADrift(body)
		sum := sha256.Sum256([]byte(canon))
		actualHash := hex.EncodeToString(sum[:])
		if actualHash != recordedHash {
			t.Errorf("TLA+ drift in %s: recorded=%s actual=%s — update tools/tla/hub_slots/HubSlots.tla, run bash tools/tla/hub_slots/run.sh, then python3 tools/tla/hub_slots/test_tla_drift.py --update",
				key, recordedHash[:12], actualHash[:12])
		}
		checkedGo++
	}
	if checkedGo == 0 {
		t.Fatal("expected at least one hub/internal/bus Go function in fingerprints.json")
	}
}
