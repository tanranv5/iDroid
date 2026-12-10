// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/binary"
	"flag"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"sort"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
)

// The shared cache, prepared for a host that maps it itself. ikernel maps the cache at its
// unslid base (slide 0) and runs arm64e code with the pointer-authentication keys off, so a
// signed pointer is the plain pointer. This does once, in place, what the kernel and dyld
// would do at every boot:
//
//   - applies slide info v5 with slide 0: every chained rebase becomes the raw pointer
//     (regular: value_add + offset | high8 << 56; auth: value_add + offset, no signature);
//   - rewrites `mrs xN, tpidrro_el0` to `mov xN, x18` in executable mappings (Linux keeps
//     TPIDRRO_EL0 at zero; ikernel keeps the guest's thread pointer in x18, which Apple's
//     ABI leaves to the platform);
//   - rewrites the address-authentication instructions to their plain forms, and LDAPR to
//     LDAR for a host without RCpc (rewriteCode);
//   - and makes the code patches below.
//
// The rebases are not idempotent: a file is prepared once, from the firmware's own.

const (
	pageAttrNoRebase = 0xFFFF
	mrsTpidrroMask   = 0xFFFFFFE0
	mrsTpidrro       = 0xD53BD060
	movFromX18       = 0xAA1203E0
)

type codePatch struct {
	addr   uint64
	expect []uint32
	words  []uint32
}

func branch(from, to uint64) uint32 { return 0x14000000 | uint32(((to-from)>>2)&0x3FFFFFF) }

// Code patches, by unslid address (a patch already made is left; expect, where given, is
// what must be there otherwise). New ones go here; `fwprep cache -patch-only` adds them to
// a prepared cache.
var codePatches = []codePatch{
	// QuartzCore: no Metal device exists, so the window server composites in software.
	// CA::WindowServer::AccelServer::renderer() becomes a jump to Server::sw_renderer()
	// (the CPU renderer every server carries); render_update/render_surface take whatever
	// renderer() returns. (Where the GPU's host runs, ikernel undoes this at load:
	// kernel/loader.cpp.)
	{0x184301BB4, []uint32{0xD503237F}, []uint32{branch(0x184301BB4, 0x1846713D8)}},
	// CAMetalContextCreate() waits 30 s for an IOAcceleratorES service: return NULL at once.
	{0x1846BA540, nil, []uint32{0xD2800000, 0xD65F03C0}},
	// CA::OGL::Context::push_surface(): skip the sw_renderer-only slist assertion (ogl-context.cpp:1309)
	// that aborts backboardd when rendering Settings / complex surfaces on the CPU.
	{0x18434F8C0, []uint32{0xB50001E8}, []uint32{branch(0x18434F8C0, 0x18434F8FC)}},
}

var le = binary.LittleEndian

type mapping struct {
	addr, size, foff, sfoff, sfsize uint64
	initp                           uint32
}

func slideMappings(b []byte) []mapping {
	off, count := le.Uint32(b[0x138:]), le.Uint32(b[0x13c:])
	var out []mapping
	if off == 0 {
		return nil
	}
	for i := uint32(0); i < count; i++ {
		p := b[off+i*56:]
		out = append(out, mapping{addr: le.Uint64(p), size: le.Uint64(p[8:]), foff: le.Uint64(p[16:]),
			sfoff: le.Uint64(p[24:]), sfsize: le.Uint64(p[32:]), initp: le.Uint32(p[52:])})
	}
	return out
}

func plainMappings(b []byte) []mapping {
	off, count := le.Uint32(b[0x10:]), le.Uint32(b[0x14:])
	var out []mapping
	for i := uint32(0); i < count; i++ {
		p := b[off+i*32:]
		out = append(out, mapping{addr: le.Uint64(p), size: le.Uint64(p[8:]), foff: le.Uint64(p[16:]), initp: le.Uint32(p[28:])})
	}
	return out
}

func applySlideV5(b []byte, m mapping) (int, error) {
	s := b[m.sfoff:]
	version, pageSize, count := le.Uint32(s), le.Uint32(s[4:]), le.Uint32(s[8:])
	if version != 5 {
		return 0, fmt.Errorf("slide info v%d not handled (mapping at %#x)", version, m.addr)
	}
	valueAdd := le.Uint64(s[16:])
	fixed := 0
	for page := uint32(0); page < count; page++ {
		start := le.Uint16(s[24+page*2:])
		if start == pageAttrNoRebase {
			continue
		}
		loc := m.foff + uint64(page)*uint64(pageSize) + uint64(start)
		for {
			raw := le.Uint64(b[loc:])
			offset := raw & (1<<34 - 1)
			next := (raw >> 52) & 0x7FF
			var value uint64
			if raw>>63 != 0 {
				value = valueAdd + offset
			} else {
				value = (valueAdd + offset) | ((raw>>34)&0xFF)<<56
			}
			le.PutUint64(b[loc:], value)
			fixed++
			if next == 0 {
				break
			}
			loc += next * 8
		}
	}
	return fixed, nil
}

func rewriteTpidrro(b []byte, m mapping) int {
	n := 0
	for off := m.foff; off+4 <= m.foff+m.size; off += 4 {
		if w := le.Uint32(b[off:]); w&mrsTpidrroMask == mrsTpidrro {
			le.PutUint32(b[off:], movFromX18|(w&0x1F))
			n++
		}
	}
	return n
}

// With the address keys off (ikernel turns them off on a host that has them) an
// authenticated branch is the plain branch, a PAC/AUT leaves its register alone and LDRAA
// is a load from the unsigned address. A host without PAuth traps on each of them (ikernel
// then does it in software: kernel/isa_compat.cpp), and the cache has some 34 million of
// them, one in most functions' return: so they become their plain forms here, on every
// host. XPACD becomes a NOP too: the data pointers it strips were never signed (a canonical
// user address has nothing where the signature would be), and dyld4 strips one in each
// step of its loader lists (AuthenticatedValue). PACGA (a keyed hash: there is no plain
// form), LDRAA whose offset no LDR takes and FJCVTZS are left; so is code outside the
// cache (dyld itself, the programs).
// Two more are rewritten only for a host without PAuth (Options.NoPauth), where each is a
// trap and ikernel does in software exactly what the plain form does; a host with PAuth
// runs them as they are. XPACI becomes a NOP: the compiler strips a code pointer to check
// it before a tail call. And the stubs between the images lose their BRAA (rewriteStubs).
// LDAPR (RCpc, Armv8.3) becomes LDAR, whose ordering is stronger, only for a host without
// RCpc (Options.Ldar): on one that has it LDAR would be the slower. The cache has some
// 166,000 of them.
// Only instruction sections are looked at: the cache's executable mappings also hold
// strings and constants, which a pattern of 19 fixed bits would match now and then.
const (
	machMagic64    = 0xFEEDFACF
	cpuTypeArm64   = 0x0100000C
	lcSegment64    = 0x19
	lcIDDylib      = 0xD
	sectInstrPure  = 0x80000000
	sectInstrSome  = 0x00000400
	insnNop        = 0xD503201F
	insnRet        = 0xD65F03C0
	insnRetaa      = 0xD65F0BFF
	insnRetab      = 0xD65F0FFF
	insnBr         = 0xD61F0000 // BLR: | 1<<21
	authBranchMask = 0xFFDFF800
	authBranchReg  = 0xD71F0800 // BRAA/BRAB/BLRAA/BLRAB Xn, Xm
	authBranchZero = 0xD61F0800 // BRAAZ/BRABZ/BLRAAZ/BLRABZ Xn (Rm = 31)
	pacAutMask     = 0xFFFFE000
	pacAut         = 0xDAC10000 // PACIA..AUTDB Xd, Xn
	pacAutZero     = 0xDAC12000 // PACIZA..AUTDZB Xd (Rn = 31)
	xpacdMask      = 0xFFFFFFE0
	xpacd          = 0xDAC147E0 // XPACD Xd
	xpaci          = 0xDAC143E0 // XPACI Xd
	stubLoad       = 0xF9400230 // LDR X16, [X17]
	stubBranch     = 0xD71F0A11 // BRAA X16, X17
	ldraaMask      = 0xFF200400
	ldraa          = 0xF8200400 // LDRAA/LDRAB Xt, [Xn, #imm]{!}
	ldrUnsignedOff = 0xF9400000 // LDR Xt, [Xn, #imm12*8]
	ldurUnscaled   = 0xF8400000 // LDUR Xt, [Xn, #imm9]
	ldrPreIndex    = 0xF8400C00 // LDR Xt, [Xn, #imm9]!
	ldaprMask      = 0x3FFFFC00
	ldapr          = 0x38BFC000 // LDAPR{B,H} Wt/Xt, [Xn] (size in bits 31:30)
	ldar           = 0x08DFFC00 // LDAR{B,H} Wt/Xt, [Xn]
)

// plainLdapr is LDAPR's LDAR, or 0 where w is no LDAPR.
func plainLdapr(w uint32) uint32 {
	if w&ldaprMask != ldapr {
		return 0
	}
	return ldar | w&0xC00003FF
}

// plainPauth is w's plain form, or 0 where w is none of the rewritten ones.
func plainPauth(w uint32) uint32 {
	switch {
	case w == insnRetaa || w == insnRetab:
		return insnRet
	case w&authBranchMask == authBranchReg,
		w&authBranchMask == authBranchZero && w&0x1F == 0x1F:
		return insnBr | w&(1<<21) | w&(0x1F<<5)
	case w&pacAutMask == pacAut,
		w&pacAutMask == pacAutZero && (w>>5)&0x1F == 0x1F,
		w&xpacdMask == xpacd:
		return insnNop
	case w&ldraaMask == ldraa:
		rn, rt := (w>>5)&0x1F, w&0x1F
		off := (int32((w>>12)&0x1FF) - int32((w>>13)&0x200)) * 8 // S:imm9, signed, in bytes
		switch {
		case w&(1<<11) != 0: // pre-index, written back
			if rn == rt || off < -256 || off > 255 {
				return 0
			}
			return ldrPreIndex | uint32(off)&0x1FF<<12 | rn<<5 | rt
		case off >= 0:
			return ldrUnsignedOff | uint32(off/8)<<10 | rn<<5 | rt
		case off >= -256:
			return ldurUnscaled | uint32(off)&0x1FF<<12 | rn<<5 | rt
		}
	}
	return 0
}

// Images whose code checks itself: corecrypto's FIPS self-test at start-up hashes its own
// __TEXT and fails on any change to it (launchd then stops the boot).
var codeKeep = map[string]bool{"/usr/lib/system/libcorecrypto.dylib": true}

// rewriteStubs rewrites the stubs of an executable mapping that holds no image. A call
// from one image to another goes through a stub, which loads the target from the caller's
// __auth_got and ends in BRAA X16, X17; the cache moves the stubs out of the images into
// mappings of their own, with no Mach-O header and so no section to tell code from data.
// Only the stub's last two instructions together are matched (64 fixed bits).
func rewriteStubs(b []byte, m mapping) int {
	n := 0
	for off, end := m.foff, m.foff+m.size; off+8 <= end; off += 4 {
		if le.Uint32(b[off:]) == stubLoad && le.Uint32(b[off+4:]) == stubBranch {
			le.PutUint32(b[off+4:], plainPauth(stubBranch))
			n++
		}
	}
	return n
}

// rewriteCode rewrites the instruction sections of the images whose Mach-O header lies in
// the executable mapping m (an image's __TEXT, header first, is in one mapping), and for
// a host without PAuth the stubs of a mapping without any.
func rewriteCode(b []byte, m mapping, o Options) int {
	n, images := 0, 0
	end := m.foff + m.size
	for h := m.foff; h+32 <= end; h += 0x1000 {
		if le.Uint32(b[h:]) != machMagic64 || le.Uint32(b[h+4:]) != cpuTypeArm64 {
			continue
		}
		images++
		ncmds, cmdsEnd := le.Uint32(b[h+16:]), h+32+uint64(le.Uint32(b[h+20:]))
		if cmdsEnd > end {
			continue
		}
		// The load commands: (offset, cmd, size) of each that fits.
		var cmds [][3]uint64
		for i, lc := uint32(0), h+32; i < ncmds && lc+8 <= cmdsEnd; i++ {
			cmd, size := le.Uint32(b[lc:]), uint64(le.Uint32(b[lc+4:]))
			if size < 8 || lc+size > cmdsEnd {
				break
			}
			cmds = append(cmds, [3]uint64{lc, uint64(cmd), size})
			lc += size
		}
		if codeKeep[installName(b, cmds)] {
			continue
		}
		for _, c := range cmds {
			lc, size := c[0], c[2]
			if c[1] != lcSegment64 || size < 72 {
				continue
			}
			nsects := uint64(le.Uint32(b[lc+64:]))
			for s := lc + 72; s+80 <= lc+size && nsects > 0; s, nsects = s+80, nsects-1 {
				addr, ssize, flags := le.Uint64(b[s+32:]), le.Uint64(b[s+40:]), le.Uint32(b[s+64:])
				if flags&(sectInstrPure|sectInstrSome) == 0 || addr < m.addr || addr+ssize > m.addr+m.size {
					continue
				}
				from := m.foff + addr - m.addr
				for off := from; off+4 <= from+ssize; off += 4 {
					w := le.Uint32(b[off:])
					p := plainPauth(w)
					if p == 0 && o.NoPauth && w&xpacdMask == xpaci {
						p = insnNop
					}
					if p == 0 && o.Ldar {
						p = plainLdapr(w)
					}
					if p != 0 {
						le.PutUint32(b[off:], p)
						n++
					}
				}
			}
		}
	}
	if images == 0 && o.NoPauth {
		n += rewriteStubs(b, m)
	}
	return n
}

// installName is the image's LC_ID_DYLIB name, or "".
func installName(b []byte, cmds [][3]uint64) string {
	for _, c := range cmds {
		lc, size := c[0], c[2]
		if c[1] != lcIDDylib || size < 24 {
			continue
		}
		at := uint64(le.Uint32(b[lc+8:]))
		if at >= size {
			return ""
		}
		name := b[lc+at : lc+size]
		if i := bytes.IndexByte(name, 0); i >= 0 {
			name = name[:i]
		}
		return string(name)
	}
	return ""
}

func applyCodePatches(b []byte) (int, error) {
	done := 0
	for _, p := range codePatches {
		for _, m := range plainMappings(b) {
			if p.addr < m.addr || p.addr >= m.addr+m.size {
				continue
			}
			off := m.foff + p.addr - m.addr
			same := true
			for i, w := range p.words {
				same = same && le.Uint32(b[off+uint64(i)*4:]) == w
			}
			if !same {
				for i, w := range p.expect {
					if have := le.Uint32(b[off+uint64(i)*4:]); have != w {
						return done, fmt.Errorf("patch at %#x: found %#x, not %#x", p.addr, have, w)
					}
				}
				for i, w := range p.words {
					le.PutUint32(b[off+uint64(i)*4:], w)
				}
			}
			done++
			break
		}
	}
	return done, nil
}

// Options are the host-dependent parts of the preparation.
type Options struct {
	Ldar    bool // LDAPR to LDAR: for a host without RCpc
	NoPauth bool // XPACI to NOP, the stubs' BRAA to BR: for a host without PAuth
}

// HostOptions are the options for the machine fwprep runs on (the phone, when the app
// installs the firmware). Elsewhere (a Mac preparing a cache for a device) they are the
// defaults, which suit a host with every feature.
func HostOptions() Options {
	// The phone's build is GOOS=android, which "linux" does not match: NoPauth looks for
	// both. Ldar is left as it was, so that this changes nothing on a phone with PAuth.
	linux := runtime.GOOS == "linux" || runtime.GOOS == "android"
	return Options{
		Ldar:    runtime.GOOS == "linux" && runtime.GOARCH == "arm64" && !hostHWCap(hwcapLRCPC),
		NoPauth: linux && runtime.GOARCH == "arm64" && !hostHWCap(hwcapPACA),
	}
}

const (
	atHWCap    = 16
	hwcapLRCPC = 1 << 15
	hwcapPACA  = 1 << 30
)

// hostHWCap reports whether AT_HWCAP has bit; true where the auxiliary vector cannot be read.
func hostHWCap(bit uint64) bool {
	aux, err := os.ReadFile("/proc/self/auxv")
	if err != nil {
		return true
	}
	for i := 0; i+16 <= len(aux); i += 16 {
		if le.Uint64(aux[i:]) == atHWCap {
			return le.Uint64(aux[i+8:])&bit != 0
		}
	}
	return true
}

// prepareCache prepares the cache files in dir in place and deletes what the device has no
// use for (the symbols, the atlas).
func prepareCache(dir string, o Options, progress func(done, total int)) error {
	all, err := filepath.Glob(filepath.Join(dir, "dyld_shared_cache_arm64e*"))
	if err != nil {
		return err
	}
	sort.Strings(all)
	var files []string
	for _, p := range all {
		switch filepath.Ext(p) {
		case ".atlas", ".symbols", ".map":
			if err := os.Remove(p); err != nil {
				return err
			}
		default:
			files = append(files, p)
		}
	}
	// The files are independent of each other: `workers` at once.
	var done atomic.Int64
	var failure error
	var mu sync.Mutex
	next := make(chan string)
	var wg sync.WaitGroup
	for i := 0; i < workers; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for p := range next {
				err := prepareCacheFile(p, o)
				mu.Lock()
				if err != nil && failure == nil {
					failure = fmt.Errorf("%s: %w", filepath.Base(p), err)
				}
				n := int(done.Add(1))
				if progress != nil {
					progress(n, len(files))
				}
				mu.Unlock()
			}
		}()
	}
	for _, p := range files {
		next <- p
	}
	close(next)
	wg.Wait()
	return failure
}

func prepareCacheFile(path string, o Options) error {
	return mapFile(path, func(b []byte) error {
		if !strings.HasPrefix(string(b[:7]), "dyld_v1") {
			return nil
		}
		for _, m := range slideMappings(b) {
			if m.sfsize == 0 {
				continue
			}
			if _, err := applySlideV5(b, m); err != nil {
				return err
			}
		}
		for _, m := range plainMappings(b) {
			if m.initp&4 != 0 {
				rewriteTpidrro(b, m)
				rewriteCode(b, m, o)
			}
		}
		_, err := applyCodePatches(b)
		return err
	})
}

// mapFile gives fn the file, mapped shared and writable: what fn changes is the file's.
func mapFile(path string, fn func(b []byte) error) error {
	f, err := os.OpenFile(path, os.O_RDWR, 0)
	if err != nil {
		return err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil || info.Size() < 0x200 {
		return err
	}
	b, err := syscall.Mmap(int(f.Fd()), 0, int(info.Size()), syscall.PROT_READ|syscall.PROT_WRITE, syscall.MAP_SHARED)
	if err != nil {
		return err
	}
	defer syscall.Munmap(b)
	return fn(b)
}

// patchCache makes the code patches alone, in a prepared cache: for a patch added since.
func patchCache(dir string) error {
	all, err := filepath.Glob(filepath.Join(dir, "dyld_shared_cache_arm64e*"))
	if err != nil {
		return err
	}
	for _, p := range all {
		if !cacheFileName.MatchString(filepath.Base(p)) {
			continue
		}
		if err := mapFile(p, func(b []byte) error {
			if !strings.HasPrefix(string(b[:7]), "dyld_v1") {
				return nil
			}
			_, err := applyCodePatches(b)
			return err
		}); err != nil {
			return fmt.Errorf("%s: %w", filepath.Base(p), err)
		}
	}
	return nil
}

// cloneCache puts the firmware's cache files from src into dir, as clones where the file
// system has them (APFS: only the blocks the preparation changes take space), for
// prepareCache to prepare: the main file and its subcaches, not the symbols, the atlas or
// what other tools leave beside them (ipsw's .a2s).
var cacheFileName = regexp.MustCompile(`^dyld_shared_cache_arm64e(\.[0-9]+(\.dyld[a-z]+)?)?$`)

func cloneCache(src, dir string) error {
	all, err := filepath.Glob(filepath.Join(src, "dyld_shared_cache_arm64e*"))
	if err != nil {
		return err
	}
	if len(all) == 0 {
		return fmt.Errorf("no dyld_shared_cache_arm64e* in %s", src)
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	for _, p := range all {
		if !cacheFileName.MatchString(filepath.Base(p)) {
			continue
		}
		to := filepath.Join(dir, filepath.Base(p))
		os.Remove(to)
		if runtime.GOOS == "darwin" && exec.Command("cp", "-c", p, to).Run() == nil {
			continue
		}
		if err := copyFile(p, to); err != nil {
			return err
		}
	}
	return nil
}

func cacheCmd(args []string) error {
	fl := flag.NewFlagSet("cache", flag.ExitOnError)
	from := fl.String("from", "", "the firmware's cache directory, copied into DIR first (DIR is otherwise prepared in place)")
	patchOnly := fl.Bool("patch-only", false, "only the code patches, in a prepared DIR")
	o := HostOptions()
	fl.BoolVar(&o.Ldar, "ldar", o.Ldar, "rewrite LDAPR to LDAR, for a device without RCpc (the default on such a device)")
	fl.BoolVar(&o.NoPauth, "nopauth", o.NoPauth, "rewrite XPACI and the stubs' BRAA, for a device without PAuth (the default on such a device)")
	fl.Parse(args)
	if fl.NArg() != 1 || (*from != "" && *patchOnly) {
		usage()
	}
	dir := fl.Arg(0)
	if *patchOnly {
		return patchCache(dir)
	}
	if *from != "" {
		if err := cloneCache(*from, dir); err != nil {
			return err
		}
	}
	return prepareCache(dir, o, func(done, total int) { fmt.Printf("progress %d %d\n", done, total) })
}
