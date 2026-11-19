//go:build unix

package v8go

import (
	"syscall"
	"testing"
)

// An isolate made from a borrowed blob reads the caller's bytes where they
// are -- here a mapping, as a saved blob's file is -- and restores what one
// made from a copied blob does. Free hands the bytes back through release,
// once, and does not free them itself.
func TestSnapshotBorrowedBlobRestores(t *testing.T) {
	blob, rec, marks := recordVariants(t)
	mapped, err := syscall.Mmap(-1, 0, len(blob), syscall.PROT_READ|syscall.PROT_WRITE,
		syscall.MAP_PRIVATE|syscall.MAP_ANON)
	if err != nil {
		t.Fatal(err)
	}
	copy(mapped, blob)
	released := 0
	shared, err := NewStartupBlobBorrowed(mapped, func() {
		released++
		_ = syscall.Munmap(mapped)
	})
	if err != nil {
		t.Fatal(err)
	}
	SetSnapshotSiteRoots(buildVariantSurface)
	defer SetSnapshotSiteRoots()
	iso, err := NewIsolateFromStartupBlob(shared, IsolateOptions{MaxOldSpaceBytes: 256 << 20})
	if err != nil {
		t.Fatal(err)
	}
	m := marks[1]
	table := NewCallbackTable()
	if err := iso.BeginReplayFrom(table, rec, m.from, m.to, m.first); err != nil {
		t.Fatal(err)
	}
	buildVariantSurface(iso, "frame", "salut", true)
	if err := iso.EndReplay(); err != nil {
		t.Fatalf("replay over a borrowed blob: %v", err)
	}
	ctx, err := NewContextFromSnapshotAt(iso, 1, 0)
	if err != nil {
		t.Fatal(err)
	}
	ctx.SetCallbackTable(table)
	got, err := ctx.RunScript(`[boot, who(), extra()].join('|')`, "a.js")
	if err != nil {
		t.Fatal(err)
	}
	if want := "salut!|frame|extra:frame"; got.String() != want {
		t.Errorf("restored from a borrowed blob: %q, want %q", got.String(), want)
	}
	ctx.Close()
	iso.Dispose()

	if released != 0 {
		t.Fatalf("the blob's bytes were released %d time(s) before Free", released)
	}
	shared.Free()
	shared.Free()
	if released != 1 {
		t.Errorf("Free released the blob's bytes %d time(s), want once", released)
	}
	if _, err := NewIsolateFromStartupBlob(shared, IsolateOptions{}); err == nil {
		t.Error("a freed blob made an isolate")
	}

	if _, err := NewStartupBlobBorrowed([]byte{1, 0}, nil); err == nil {
		t.Error("two bytes were taken for a snapshot")
	}
}
