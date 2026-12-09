// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"reflect"
	"testing"

	"github.com/blacktop/go-plist"
)

func TestEnsureOwnJobs(t *testing.T) {
	root := t.TempDir()
	xpc := filepath.Join(root, "System/Library/xpc")
	if err := os.MkdirAll(xpc, 0o755); err != nil {
		t.Fatal(err)
	}
	cache := filepath.Join(xpc, "launchd.plist")
	firmware := map[string]any{"Label": "com.apple.lsd", "Program": "/usr/libexec/lsd"}
	if err := writePlist(cache, map[string]any{"LaunchDaemons": map[string]any{
		"/System/Library/LaunchDaemons/com.apple.lsd.plist": firmware}}); err != nil {
		t.Fatal(err)
	}
	if err := ensureOwnJobs(root); err != nil {
		t.Fatal(err)
	}
	raw, err := os.ReadFile(cache)
	if err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	lds := doc["LaunchDaemons"].(map[string]any)
	if !reflect.DeepEqual(lds[installerJobKey], installerJob()) {
		t.Errorf("installer job = %#v", lds[installerJobKey])
	}
	if !reflect.DeepEqual(lds["/System/Library/LaunchDaemons/com.apple.lsd.plist"], firmware) {
		t.Errorf("firmware job changed: %#v", lds["/System/Library/LaunchDaemons/com.apple.lsd.plist"])
	}

	// Once there, the cache is left as it is.
	st, _ := os.Stat(cache)
	if err := os.Chtimes(cache, st.ModTime().Add(-3600e9), st.ModTime().Add(-3600e9)); err != nil {
		t.Fatal(err)
	}
	before, _ := os.Stat(cache)
	if err := ensureOwnJobs(root); err != nil {
		t.Fatal(err)
	}
	after, _ := os.Stat(cache)
	if !after.ModTime().Equal(before.ModTime()) {
		t.Error("the cache was written again")
	}
}

func TestEnsureOwnJobsNoCache(t *testing.T) {
	if err := ensureOwnJobs(t.TempDir()); err != nil {
		t.Fatal(err)
	}
}

func TestDNSJob(t *testing.T) {
	root := t.TempDir()
	cache := filepath.Join(root, "System/Library/xpc/launchd.plist")
	daemon := filepath.Join(root, "usr/libexec/idroid-dns")
	for _, file := range []string{cache, daemon} {
		if err := os.MkdirAll(filepath.Dir(file), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	const service = "com.apple.dnssd.service"
	const control = "com.apple.mDNSResponder.control"
	mdns := map[string]any{"MachServices": map[string]any{service: true, control: true}}
	if err := writePlist(cache, map[string]any{"LaunchDaemons": map[string]any{mdnsJobKey: mdns}}); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(daemon, nil, 0o755); err != nil {
		t.Fatal(err)
	}
	for _, installed := range []bool{true, true, false} {
		if !installed {
			if err := os.Remove(daemon); err != nil {
				t.Fatal(err)
			}
		}
		if err := ensureOwnJobs(root); err != nil {
			t.Fatal(err)
		}
		raw, err := os.ReadFile(cache)
		if err != nil {
			t.Fatal(err)
		}
		var doc map[string]any
		if _, err := plist.Unmarshal(raw, &doc); err != nil {
			t.Fatal(err)
		}
		jobs := doc["LaunchDaemons"].(map[string]any)
		services := jobs[mdnsJobKey].(map[string]any)["MachServices"].(map[string]any)
		job, ok := jobs[dnsJobKey].(map[string]any)
		if ok != installed || services[control] != true || (services[service] == true) == installed {
			t.Fatalf("installed=%t: DNS job %#v, mDNS services %#v", installed, job, services)
		}
		if installed && job["MachServices"].(map[string]any)[service] != true {
			t.Fatal("bridge did not claim DNS-SD")
		}
	}
}
