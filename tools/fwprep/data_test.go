// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"testing"

	"github.com/blacktop/go-plist"
)

func TestStageSystemApps(t *testing.T) {
	root := t.TempDir()
	staged := filepath.Join(root, "private/var/staged_system_apps")
	if err := os.MkdirAll(filepath.Join(staged, "Calculator.app"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(staged, "Calculator.app/Info.plist"), []byte("calc"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Join(staged, "EmojiPoster.app"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(staged, ".DS_Store"), []byte("ignore"), 0o644); err != nil {
		t.Fatal(err)
	}
	// Pre-existing non-colliding app in /Applications must remain untouched; pre-existing
	// pruned poster proxy apps in /Applications must be moved aside into .pruned.
	if err := os.MkdirAll(filepath.Join(root, "Applications/Preferences.app"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Join(root, "Applications/PridePosterApp.app"), 0o755); err != nil {
		t.Fatal(err)
	}

	if err := stageSystemApps(root); err != nil {
		t.Fatalf("stageSystemApps: %v", err)
	}
	if b, err := os.ReadFile(filepath.Join(root, "Applications/Calculator.app/Info.plist")); err != nil || string(b) != "calc" {
		t.Fatalf("moved app missing or wrong: %q, %v", string(b), err)
	}
	if _, err := os.Stat(filepath.Join(staged, "Calculator.app")); !os.IsNotExist(err) {
		t.Fatalf("staged Calculator.app still exists: %v", err)
	}
	for _, poster := range []string{"EmojiPoster.app", "PridePosterApp.app"} {
		if _, err := os.Stat(filepath.Join(root, "Applications", poster)); !os.IsNotExist(err) {
			t.Fatalf("poster proxy %s should not be in /Applications", poster)
		}
		if _, err := os.Stat(filepath.Join(staged, ".pruned", poster)); err != nil {
			t.Fatalf("poster proxy %s missing from .pruned: %v", poster, err)
		}
	}
	if _, err := os.Stat(filepath.Join(staged, ".DS_Store")); err != nil {
		t.Fatalf("non-.app file should be left alone: %v", err)
	}
	if _, err := os.Stat(filepath.Join(root, "Applications/Preferences.app")); err != nil {
		t.Fatalf("existing /Applications app missing: %v", err)
	}

	// Second call must be a clean no-op.
	if err := stageSystemApps(root); err != nil {
		t.Fatalf("second stageSystemApps: %v", err)
	}

	// Re-staging over an existing /Applications/<App> replaces cleanly.
	if err := os.MkdirAll(filepath.Join(staged, "Calculator.app"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(staged, "Calculator.app/Info.plist"), []byte("calc2"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := stageSystemApps(root); err != nil {
		t.Fatalf("overwrite stageSystemApps: %v", err)
	}
	if b, err := os.ReadFile(filepath.Join(root, "Applications/Calculator.app/Info.plist")); err != nil || string(b) != "calc2" {
		t.Fatalf("overwritten app wrong: %q, %v", string(b), err)
	}
}

func TestMarkMigrated(t *testing.T) {
	root := t.TempDir()
	v := filepath.Join(root, "private/var")
	if err := os.MkdirAll(filepath.Join(v, "mobile/Library/Preferences"), 0o755); err != nil {
		t.Fatal(err)
	}
	sysDir := filepath.Join(root, "System/Library/CoreServices")
	if err := os.MkdirAll(sysDir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := writePlist(filepath.Join(sysDir, "SystemVersion.plist"), map[string]any{
		"ProductBuildVersion": "24B156",
		"ProductVersion":      "27.2.1",
	}); err != nil {
		t.Fatal(err)
	}

	if err := markMigrated(root, v); err != nil {
		t.Fatalf("markMigrated: %v", err)
	}
	migPath := filepath.Join(v, "mobile/Library/Preferences/com.apple.migration.plist")
	b, err := os.ReadFile(migPath)
	if err != nil {
		t.Fatalf("read migration plist: %v", err)
	}
	var got map[string]any
	if _, err := plist.Unmarshal(b, &got); err != nil {
		t.Fatalf("unmarshal migration plist: %v", err)
	}
	if got["LastSystemVersion"] != "24B156" {
		t.Fatalf("LastSystemVersion = %v, want 24B156", got["LastSystemVersion"])
	}
	res, ok := got["DMLastMigrationResults"].(map[string]any)
	if !ok || res["buildVersion"] != "24B156" || res["success"] != true {
		t.Fatalf("DMLastMigrationResults = %#v", got["DMLastMigrationResults"])
	}

	// Existing migration plist must be preserved across subsequent runs.
	if err := writePlist(migPath, map[string]any{"LastSystemVersion": "CUSTOM"}); err != nil {
		t.Fatal(err)
	}
	if err := markMigrated(root, v); err != nil {
		t.Fatalf("second markMigrated: %v", err)
	}
	b, _ = os.ReadFile(migPath)
	got = nil
	plist.Unmarshal(b, &got)
	if got["LastSystemVersion"] != "CUSTOM" {
		t.Fatalf("existing migration plist overwritten: %#v", got)
	}
}

func TestPruneLaunchdCache(t *testing.T) {
	// Guard against accidental duplicates or overlap between core keep and disabled sets.
	seen := make(map[string]bool, len(launchdDisabledLabels))
	for _, lbl := range launchdDisabledLabels {
		if seen[lbl] {
			t.Fatalf("duplicate label %q in launchdDisabledLabels", lbl)
		}
		seen[lbl] = true
		if launchdCoreKeepLabels[lbl] {
			t.Fatalf("label %q is in both launchdDisabledLabels and launchdCoreKeepLabels", lbl)
		}
	}

	seenAx := make(map[string]bool, len(launchdDisabledAppExtensions))
	for _, ax := range launchdDisabledAppExtensions {
		if seenAx[ax] {
			t.Fatalf("duplicate appex %q in launchdDisabledAppExtensions", ax)
		}
		seenAx[ax] = true
	}

	root := t.TempDir()
	// Missing launchd.plist is a clean no-op.
	if err := pruneLaunchdCache(root); err != nil {
		t.Fatalf("pruneLaunchdCache (missing): %v", err)
	}

	xpcDir := filepath.Join(root, "System/Library/xpc")
	if err := os.MkdirAll(xpcDir, 0o755); err != nil {
		t.Fatal(err)
	}
	origDoc := map[string]any{
		"VersionNumber": uint64(42),
		"AppExtensions": map[string]any{
			"/System/Library/ExtensionKit/Extensions/MercuryPosterExtension.appex": map[string]any{"_executablePath": "mercury"},
			"/System/Library/ExtensionKit/Extensions/PhotosPosterProvider.appex":   map[string]any{"_executablePath": "photos"},
		},
		"LaunchDaemons": map[string]any{
			"/System/Library/LaunchDaemons/com.apple.SpringBoard.plist": map[string]any{
				"Label":        "com.apple.SpringBoard",
				"RunAtLoad":    true,
				"KeepAlive":    true,
				"MachServices": map[string]any{"com.apple.springboard.services": true},
			},
			"/System/Library/LaunchDaemons/com.apple.coreduetd.plist": map[string]any{
				"Label":        "com.apple.coreduetd",
				"RunAtLoad":    true,
				"LaunchEvents": map[string]any{"com.apple.notifyd.matching": map[string]any{}},
				"MachServices": map[string]any{"com.apple.coreduetd": true},
			},
			"/System/Library/LaunchDaemons/com.apple.mobile.installd.plist": map[string]any{
				"Label":        "com.apple.mobile.installd",
				"Program":      "/usr/libexec/installd",
				"RunAtLoad":    true,
				"KeepAlive":    map[string]any{"SuccessfulExit": false},
				"LaunchEvents": map[string]any{"com.apple.xpc.activity": map[string]any{}},
				"MachServices": map[string]any{"com.apple.mobile.installd": true},
			},
		},
	}
	cachePath := filepath.Join(xpcDir, "launchd.plist")
	if err := writePlist(cachePath, origDoc); err != nil {
		t.Fatal(err)
	}
	origBytes, err := os.ReadFile(cachePath)
	if err != nil {
		t.Fatal(err)
	}

	if err := pruneLaunchdCache(root); err != nil {
		t.Fatalf("pruneLaunchdCache: %v", err)
	}
	// Original backup preserved byte-for-byte.
	bakBytes, err := os.ReadFile(cachePath + ".orig")
	if err != nil || string(bakBytes) != string(origBytes) {
		t.Fatalf("launchd.plist.orig mismatch: err=%v", err)
	}

	b, err := os.ReadFile(cachePath)
	if err != nil {
		t.Fatal(err)
	}
	var got map[string]any
	if _, err := plist.Unmarshal(b, &got); err != nil {
		t.Fatalf("unmarshal pruned: %v", err)
	}
	appex, ok := got["AppExtensions"].(map[string]any)
	if !ok {
		t.Fatalf("top-level AppExtensions lost: %#v", got["AppExtensions"])
	}
	if _, ok := appex["/System/Library/ExtensionKit/Extensions/MercuryPosterExtension.appex"]; !ok {
		t.Fatalf("default MercuryPosterExtension was unexpectedly removed")
	}
	if _, ok := appex["/System/Library/ExtensionKit/Extensions/PhotosPosterProvider.appex"]; ok {
		t.Fatalf("disabled PhotosPosterProvider was not removed from AppExtensions")
	}
	lds := got["LaunchDaemons"].(map[string]any)

	sb := lds["/System/Library/LaunchDaemons/com.apple.SpringBoard.plist"].(map[string]any)
	if sb["RunAtLoad"] != true || sb["KeepAlive"] != true {
		t.Fatalf("core SpringBoard modified: %#v", sb)
	}

	if _, ok := lds["/System/Library/LaunchDaemons/com.apple.coreduetd.plist"]; ok {
		t.Fatalf("coreduetd was not removed from LaunchDaemons")
	}

	inst := lds["/System/Library/LaunchDaemons/com.apple.mobile.installd.plist"].(map[string]any)
	if inst["Disabled"] == true {
		t.Fatalf("installd should stay enabled on-demand, got Disabled=true")
	}
	for _, k := range []string{"RunAtLoad", "KeepAlive", "LaunchEvents"} {
		if _, ok := inst[k]; ok {
			t.Fatalf("installd still has %s", k)
		}
	}
	if _, ok := inst["MachServices"].(map[string]any); !ok {
		t.Fatalf("installd MachServices lost: %#v", inst)
	}
	if inst["Program"] != "/usr/libexec/installd" {
		t.Fatalf("installd Program changed: %#v", inst["Program"])
	}

	// Second call with matching stamp is a clean no-op; removing stamp re-prunes from .orig.
	if err := pruneLaunchdCache(root); err != nil {
		t.Fatalf("second pruneLaunchdCache: %v", err)
	}
	os.Remove(filepath.Join(xpcDir, ".launchd.pruned"))
	if err := pruneLaunchdCache(root); err != nil {
		t.Fatalf("re-prune from .orig: %v", err)
	}
}
