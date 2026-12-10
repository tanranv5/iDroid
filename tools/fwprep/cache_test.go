// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"encoding/binary"
	"slices"
	"testing"
)

// Encodings from the assembler (clang -arch arm64e).
var pauthCases = []struct {
	name     string
	in, want uint32
}{
	{"retab", 0xD65F0FFF, 0xD65F03C0},
	{"retaa", 0xD65F0BFF, 0xD65F03C0},
	{"braa x9, x13 -> br x9", 0xD71F092D, 0xD61F0120},
	{"blrab x1, x2 -> blr x1", 0xD73F0C22, 0xD63F0020},
	{"braaz x3 -> br x3", 0xD61F087F, 0xD61F0060},
	{"blrabz x4 -> blr x4", 0xD63F0C9F, 0xD63F0080},
	{"pacia x9, x13", 0xDAC101A9, insnNop},
	{"autdb x1, x2", 0xDAC11C41, insnNop},
	{"paciza x5", 0xDAC123E5, insnNop},
	{"autdzb x6", 0xDAC13FE6, insnNop},
	{"ldraa x0, [x1, #8] -> ldr", 0xF8201420, 0xF9400420},
	{"ldrab x2, [sp, #4088] -> ldr", 0xF8BFF7E2, 0xF947FFE2},
	{"ldraa x0, [x1, #-8] -> ldur", 0xF87FF420, 0xF85F8020},
	{"ldrab x0, [sp, #-256] -> ldur", 0xF8FE07E0, 0xF85003E0},
	{"ldraa x0, [x1, #-264]: no LDR takes it", 0xF87DF420, 0},
	{"ldraa x0, [x1, #-4096]: no LDR takes it", 0xF8600420, 0},
	{"ldraa x0, [x1, #8]! -> ldr pre-index", 0xF8201C20, 0xF8408C20},
	{"ldraa x0, [x1, #-256]! -> ldr pre-index", 0xF87E0C20, 0xF8500C20},
	{"ldraa x0, [x1, #248]! -> ldr pre-index", 0xF821FC20, 0xF84F8C20},
	{"ldraa x0, [x1, #256]!: no LDR takes it", 0xF8220C20, 0},
	{"xpacd x17", 0xDAC147F1, insnNop},
	{"xpaci x0: left (Options.NoPauth)", 0xDAC143E0, 0},
	{"pacga x0, x1, x2: left", 0x9AC23020, 0},
	{"fjcvtzs w0, d1: left", 0x1E7E0020, 0},
	{"pacibsp: a hint, left", 0xD503237F, 0},
	{"ret", 0xD65F03C0, 0},
}

func TestPlainPauth(t *testing.T) {
	for _, c := range pauthCases {
		if got := plainPauth(c.in); got != c.want {
			t.Errorf("%s: %#08x -> %#08x, want %#08x", c.name, c.in, got, c.want)
		}
	}
}

// One image in an executable mapping, named name (LC_ID_DYLIB): a retab and a pacia in its
// __text, data that looks like a pacia in its __const.
func pauthImage(name string) ([]byte, mapping) {
	const base, foff = 0x180000000, 0x4000
	b := make([]byte, foff+0x3000)
	put := func(off uint64, v uint32) { binary.LittleEndian.PutUint32(b[off:], v) }
	put64 := func(off uint64, v uint64) { binary.LittleEndian.PutUint64(b[off:], v) }
	const segSize, idSize = 72 + 2*80, 24 + 64
	h := uint64(foff)
	put(h, machMagic64)
	put(h+4, cpuTypeArm64)
	put(h+16, 2) // ncmds
	put(h+20, segSize+idSize)
	lc := h + 32
	put(lc, lcSegment64)
	put(lc+4, segSize)
	copy(b[lc+8:], "__TEXT")
	put(lc+64, 2) // nsects
	sect := func(s uint64, name string, addr, size uint64, flags uint32) {
		copy(b[s:], name)
		copy(b[s+16:], "__TEXT")
		put64(s+32, addr)
		put64(s+40, size)
		put(s+64, flags)
	}
	sect(lc+72, "__text", base+0x1000, 8, sectInstrPure|sectInstrSome)
	sect(lc+152, "__const", base+0x2000, 4, 0)
	id := lc + segSize
	put(id, lcIDDylib)
	put(id+4, idSize)
	put(id+8, 24) // the name's offset
	copy(b[id+24:], name)
	put(foff+0x1000, 0xD65F0FFF) // retab
	put(foff+0x1004, 0xDAC101A9) // pacia
	put(foff+0x2000, 0xDAC101A9) // data that looks like pacia
	return b, mapping{addr: base, size: 0x3000, foff: foff, initp: 5}
}

func words(b []byte, offs ...uint64) []uint32 {
	var out []uint32
	for _, o := range offs {
		out = append(out, binary.LittleEndian.Uint32(b[o:]))
	}
	return out
}

func TestRewritePauthSections(t *testing.T) {
	b, m := pauthImage("/usr/lib/libobjc.A.dylib")
	if n := rewriteCode(b, m, Options{}); n != 2 {
		t.Fatalf("rewrote %d, want 2", n)
	}
	got := words(b, m.foff+0x1000, m.foff+0x1004, m.foff+0x2000)
	if want := []uint32{insnRet, insnNop, 0xDAC101A9}; !slices.Equal(got, want) {
		t.Errorf("got %#08x, want %#08x", got, want)
	}
	if n := rewriteCode(b, m, Options{}); n != 0 {
		t.Errorf("second pass rewrote %d", n)
	}
}

// A mapping with no image holds the cache's stubs: only a stub's own branch changes.
func TestRewriteStubs(t *testing.T) {
	const foff = 0x4000
	b := make([]byte, foff+0x1000)
	for i, w := range []uint32{
		0xB02CF191, 0x9139A231, stubLoad, stubBranch, // adrp x17; add x17; ldr x16, [x17]; braa x16, x17
		stubBranch,             // the branch's bits alone: data
		0xDAC143F1, 0xD65F0FFF, // xpaci, retab: not a stub's
		stubLoad, 0xD61F0200, // rewritten already
	} {
		binary.LittleEndian.PutUint32(b[foff+0x800+i*4:], w)
	}
	m := mapping{addr: 0x188134000, size: 0x1000, foff: foff, initp: 5}
	want := append([]uint32{}, words(b, foff+0x800, foff+0x804, foff+0x808)...)
	want = append(want, 0xD61F0200, stubBranch, 0xDAC143F1, 0xD65F0FFF, stubLoad, 0xD61F0200)
	check := func(n, wantN int) {
		t.Helper()
		if n != wantN {
			t.Errorf("rewrote %d, want %d", n, wantN)
		}
		var got []uint32
		for i := uint64(0); i < 9; i++ {
			got = append(got, binary.LittleEndian.Uint32(b[foff+0x800+i*4:]))
		}
		if !slices.Equal(got, want) {
			t.Errorf("got %#08x, want %#08x", got, want)
		}
	}
	stubs := slices.Clone(want)
	want[3] = stubBranch
	check(rewriteCode(b, m, Options{}), 0) // a host with PAuth: as it is
	check(rewriteCode(b, m, Options{Ldar: true}), 0)
	want = stubs
	check(rewriteCode(b, m, Options{NoPauth: true}), 1)
	check(rewriteCode(b, m, Options{NoPauth: true}), 0)
}

// XPACI becomes a NOP only with Options.NoPauth; XPACLRI is a hint and stays.
func TestRewriteCodeXpaci(t *testing.T) {
	for _, o := range []Options{{}, {NoPauth: true}} {
		b, m := pauthImage("/usr/lib/libobjc.A.dylib")
		binary.LittleEndian.PutUint32(b[m.foff+0x1000:], 0xDAC143F1) // xpaci x17
		binary.LittleEndian.PutUint32(b[m.foff+0x1004:], 0xD50320FF) // xpaclri
		rewriteCode(b, m, o)
		want := []uint32{0xDAC143F1, 0xD50320FF}
		if o.NoPauth {
			want[0] = insnNop
		}
		if got := words(b, m.foff+0x1000, m.foff+0x1004); !slices.Equal(got, want) {
			t.Errorf("NoPauth %v: got %#08x, want %#08x", o.NoPauth, got, want)
		}
	}
}

// A mapping with an image is rewritten by its sections alone, stubs' bits in its data or not.
func TestRewriteStubsNotInImages(t *testing.T) {
	b, m := pauthImage("/usr/lib/libobjc.A.dylib")
	binary.LittleEndian.PutUint32(b[m.foff+0x2000:], stubLoad)
	binary.LittleEndian.PutUint32(b[m.foff+0x2004:], stubBranch)
	if n := rewriteCode(b, m, Options{NoPauth: true}); n != 2 {
		t.Fatalf("rewrote %d, want 2", n)
	}
	if got := words(b, m.foff+0x2000, m.foff+0x2004); !slices.Equal(got, []uint32{stubLoad, stubBranch}) {
		t.Errorf("data changed: %#08x", got)
	}
}

func TestPlainLdapr(t *testing.T) {
	for _, c := range []struct {
		name     string
		in, want uint32
	}{
		{"ldapr x0, [x1]", 0xF8BFC020, 0xC8DFFC20},
		{"ldapr w5, [x6]", 0xB8BFC0C5, 0x88DFFCC5},
		{"ldaprb w2, [x3]", 0x38BFC062, 0x08DFFC62},
		{"ldaprh w4, [sp]", 0x78BFC3E4, 0x48DFFFE4},
		{"ldapr xzr, [x7]", 0xF8BFC0FF, 0xC8DFFCFF},
		{"ldar x0, [x1]: left", 0xC8DFFC20, 0},
		{"retab: not this one's", 0xD65F0FFF, 0},
	} {
		if got := plainLdapr(c.in); got != c.want {
			t.Errorf("%s: %#08x -> %#08x, want %#08x", c.name, c.in, got, c.want)
		}
	}
}

// LDAPR becomes LDAR only with Options.Ldar.
func TestRewriteCodeLdar(t *testing.T) {
	for _, o := range []Options{{}, {Ldar: true}} {
		b, m := pauthImage("/usr/lib/libobjc.A.dylib")
		binary.LittleEndian.PutUint32(b[m.foff+0x1004:], 0xF8BFC020) // ldapr x0, [x1]
		rewriteCode(b, m, o)
		want := uint32(0xF8BFC020)
		if o.Ldar {
			want = 0xC8DFFC20
		}
		if got := words(b, m.foff+0x1004)[0]; got != want {
			t.Errorf("%+v: %#08x, want %#08x", o, got, want)
		}
	}
}

func TestRewritePauthKeepsCorecrypto(t *testing.T) {
	b, m := pauthImage("/usr/lib/system/libcorecrypto.dylib")
	if n := rewriteCode(b, m, Options{Ldar: true}); n != 0 {
		t.Errorf("rewrote %d in corecrypto, whose FIPS self-test hashes its code", n)
	}
}
