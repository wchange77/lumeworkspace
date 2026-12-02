// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"bytes"
	"context"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"testing"
	"time"
)

const sceneFixture = "testdata/scene_qos.ndjson"

// The Go E2E always runs with the checked-in wire fixture. Select an
// installed compiler explicitly to compare it with the renderer.
func TestSceneQoSFixtureMatchesRust(t *testing.T) {
	rustc := os.Getenv("LUME_TEST_RUSTC")
	if rustc == "" {
		t.Skip("set LUME_TEST_RUSTC to an installed rustc for the renderer comparison")
	}
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Minute)
	defer cancel()
	tmp := t.TempDir()
	box := filepath.Join("..", "..", "..", "box", "crates")
	pose := filepath.Join(tmp, "liblume_pose.rlib")
	scene := filepath.Join(tmp, "liblume_scene.rlib")
	fixture := filepath.Join(tmp, "scene-qos")
	if runtime.GOOS == "windows" {
		fixture += ".exe"
	}
	build := func(args ...string) {
		t.Helper()
		args = append([]string{"--edition=2021"}, args...)
		cmd := exec.CommandContext(ctx, rustc, args...)
		cmd.WaitDelay = 2 * time.Second
		if out, err := cmd.CombinedOutput(); err != nil {
			t.Fatalf("compile renderer fixture: %v\n%s", err, out)
		}
	}
	build("--crate-type=rlib", "--crate-name=lume_pose", filepath.Join(box, "pose", "src", "lib.rs"), "-o", pose)
	build("--crate-type=rlib", "--crate-name=lume_scene", filepath.Join(box, "scene", "src", "lib.rs"), "--extern", "lume_pose="+pose, "-o", scene)
	build("testdata/scene_qos.rs", "--extern", "lume_scene="+scene, "-L", "dependency="+tmp, "-o", fixture)
	got, err := exec.CommandContext(ctx, fixture).Output()
	if err != nil {
		t.Fatal(err)
	}
	want, err := os.ReadFile(sceneFixture)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(bytes.ReplaceAll(want, []byte("\r\n"), []byte("\n")), got) {
		t.Fatalf("scene fixture no longer matches the renderer:\n%s", got)
	}
}
