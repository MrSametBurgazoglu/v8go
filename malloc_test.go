package v8go

import (
	"runtime"
	"testing"
)

// The linux/amd64 archive carries the allocator, so there the reclaim must
// find it: a weak reference that silently resolved to nothing would make the
// call a no-op nobody noticed.
func TestReclaimMallocMemoryFindsTheAllocator(t *testing.T) {
	if runtime.GOOS != "linux" || runtime.GOARCH != "amd64" {
		t.Skip("only the linux/amd64 archive is known to replace malloc")
	}
	iso := NewIsolate()
	defer iso.Dispose()
	if !ReclaimMallocMemory(false) {
		t.Fatal("a fast reclaim found no allocator")
	}
	if !ReclaimMallocMemory(true) {
		t.Fatal("an aggressive reclaim found no allocator")
	}
	// And the process still allocates.
	ctx := NewContext(iso)
	defer ctx.Close()
	if v, err := ctx.RunScript(`"a".repeat(1 << 16).length`, "reclaim.js"); err != nil || v.String() != "65536" {
		t.Fatalf("after a reclaim: %v, %v", v, err)
	}
}
