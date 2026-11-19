package v8go

// #include "v8go.h"
import "C"

// ReclaimMallocMemory gives the process allocator's free memory back to the
// system, and reports whether there was an allocator to ask.
//
// The V8 archive this package links replaces malloc for the whole process
// with PartitionAlloc, which keeps freed memory -- thread caches, empty slot
// spans, unused pages inside partly used spans -- until it is asked to
// reclaim. Chromium asks on a timer in every process; an embedder of this
// package has to ask itself, or the process stays at the high-water mark of
// every native allocation it ever made (V8's own zones, and every other C or
// C++ library linked beside it).
//
// aggressive also discards the unused pages of spans still in use and empties
// every thread's cache; without it only what is cheap to take back is taken.
// Safe from any thread, with or without an isolate.
func ReclaimMallocMemory(aggressive bool) bool {
	flag := C.int(0)
	if aggressive {
		flag = 1
	}
	return C.ReclaimMallocMemory(flag) != 0
}
