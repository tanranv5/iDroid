// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"io"
	"net"
	"os"
	"path/filepath"
	"syscall"
	"testing"
	"time"
)

func TestFirmwareFD(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "fd.sock")
	f, e := os.CreateTemp(dir, "input")
	if e != nil {
		t.Fatal(e)
	}
	defer f.Close()
	if _, e = f.WriteString("firmware"); e != nil {
		t.Fatal(e)
	}
	result := make(chan error, 1)
	go func() {
		r, e := receiveFirmwareFD(path)
		if e == nil {
			defer r.Close()
			_, e = r.Seek(0, io.SeekStart)
			if e == nil {
				b := make([]byte, 8)
				_, e = io.ReadFull(r, b)
				if e == nil && string(b) != "firmware" {
					e = io.ErrUnexpectedEOF
				}
			}
		}
		result <- e
	}()
	var c *net.UnixConn
	for i := 0; i < 100; i++ {
		c, e = net.DialUnix("unix", nil, &net.UnixAddr{Name: path, Net: "unix"})
		if e == nil {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	if e != nil {
		t.Fatal(e)
	}
	defer c.Close()
	if _, _, e = c.WriteMsgUnix([]byte{1}, syscall.UnixRights(int(f.Fd())), nil); e != nil {
		t.Fatal(e)
	}
	if e = <-result; e != nil {
		t.Fatal(e)
	}
}
