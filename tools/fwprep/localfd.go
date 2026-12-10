// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"fmt"
	"net"
	"os"
	"syscall"
	"time"
)

// The socket lives inside the app-private directory. No firmware bytes travel over it.
func receiveFirmwareFD(path string) (*os.File, error) {
	l, err := net.ListenUnix("unix", &net.UnixAddr{Name: path, Net: "unix"})
	if err != nil {
		return nil, err
	}
	defer l.Close()
	if err := os.Chmod(path, 0600); err != nil {
		return nil, err
	}
	if err := l.SetDeadline(time.Now().Add(20 * time.Second)); err != nil {
		return nil, err
	}
	c, err := l.AcceptUnix()
	if err != nil {
		return nil, err
	}
	defer c.Close()
	if err := c.SetReadDeadline(time.Now().Add(10 * time.Second)); err != nil {
		return nil, err
	}
	b, control := make([]byte, 1), make([]byte, syscall.CmsgSpace(4)*4)
	n, oobn, flags, _, err := c.ReadMsgUnix(b, control)
	if err != nil {
		return nil, err
	}
	msgs, err := syscall.ParseSocketControlMessage(control[:oobn])
	if err != nil {
		return nil, err
	}
	var fds []int
	for _, m := range msgs {
		if m.Header.Level == syscall.SOL_SOCKET && m.Header.Type == syscall.SCM_RIGHTS {
			rights, e := syscall.ParseUnixRights(&m)
			if e != nil {
				for _, fd := range fds {
					syscall.Close(fd)
				}
				return nil, e
			}
			fds = append(fds, rights...)
		}
	}
	if n != 1 || b[0] != 1 || flags&syscall.MSG_CTRUNC != 0 || len(fds) != 1 {
		for _, fd := range fds {
			syscall.Close(fd)
		}
		return nil, fmt.Errorf("invalid firmware descriptor message")
	}
	syscall.CloseOnExec(fds[0])
	return os.NewFile(uintptr(fds[0]), "local IPSW"), nil
}
