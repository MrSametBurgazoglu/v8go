// Copyright 2026 the v8go contributors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

package v8go

// #include <stdlib.h>
// #include "v8go.h"
import "C"
import (
	"errors"
	"fmt"
	"sync"
	"sync/atomic"
	"unsafe"
)

// Several surfaces in one blob, and one blob for many isolates.
//
// An embedder whose contexts are not all built alike — a page and the frames
// in it, which a host gives different hooks — records each surface on the
// one creator, adds a context for each (CreateBlobContexts), and replays the
// stretch of the recording a context needs (BeginReplayFrom). And an embedder
// with many isolates (a tab each) makes them all over one copy of the blob
// (StartupBlob) instead of a copy each: V8 reads the blob for the life of
// every isolate made from it.

// StartupBlob is a snapshot blob held once, in C memory, for any number of
// isolates. The isolates made from it read it for their whole life: it is
// freed (Free) only once the last of them is disposed.
type StartupBlob struct {
	data  *C.char
	size  int
	kinds []byte
	// Size is the blob's size in bytes, V8's part of it.
	Size int
	// release is set for a blob whose bytes are the caller's
	// (NewStartupBlobBorrowed): Free calls it instead of freeing.
	release func()
}

// NewStartupBlob takes a blob CreateBlob or CreateBlobContexts made.
func NewStartupBlob(blob []byte) (*StartupBlob, error) {
	initializeIfNecessary()
	if len(blob) < 4 {
		return nil, errors.New("v8go: not a snapshot")
	}
	n := int(blob[0]) | int(blob[1])<<8 | int(blob[2])<<16 | int(blob[3])<<24
	if n < 0 || 4+n > len(blob) {
		return nil, errors.New("v8go: snapshot header is truncated")
	}
	v8blob := blob[4+n:]
	return &StartupBlob{
		data:  (*C.char)(C.CBytes(v8blob)),
		size:  len(v8blob),
		kinds: append([]byte(nil), blob[4:4+n]...),
		Size:  len(v8blob),
	}, nil
}

// NewStartupBlobBorrowed is NewStartupBlob without the copy: the isolates
// made from the blob read the caller's bytes where they are.
//
// For a blob that is already somewhere it can stay -- a saved one in a file
// mapping, which every process restoring from the same file then shares
// instead of holding a private copy each. The bytes must not be memory the Go
// collector owns: V8 keeps the pointer for the life of every isolate made
// from the blob. They must stay as they are until Free, which calls release
// (nil for none) once the caller has disposed the last of those isolates.
func NewStartupBlobBorrowed(blob []byte, release func()) (*StartupBlob, error) {
	initializeIfNecessary()
	if len(blob) < 4 {
		return nil, errors.New("v8go: not a snapshot")
	}
	n := int(blob[0]) | int(blob[1])<<8 | int(blob[2])<<16 | int(blob[3])<<24
	if n < 0 || 4+n >= len(blob) {
		return nil, errors.New("v8go: snapshot header is truncated")
	}
	v8blob := blob[4+n:]
	if release == nil {
		release = func() {}
	}
	return &StartupBlob{
		data:    (*C.char)(unsafe.Pointer(&v8blob[0])),
		size:    len(v8blob),
		kinds:   append([]byte(nil), blob[4:4+n]...),
		Size:    len(v8blob),
		release: release,
	}, nil
}

// Free releases the blob's memory: C memory for a blob NewStartupBlob copied,
// the caller's release for a borrowed one. Every isolate made from it must
// have been disposed first; a freed blob makes no more isolates.
func (b *StartupBlob) Free() {
	if b == nil || b.data == nil {
		return
	}
	if b.release != nil {
		b.release()
	} else {
		C.free(unsafe.Pointer(b.data))
	}
	b.data = nil
}

// NewIsolateFromStartupBlob is NewIsolateFromSnapshot over a shared blob,
// under opts' resource constraints.
func NewIsolateFromStartupBlob(b *StartupBlob, opts IsolateOptions) (*Isolate, error) {
	if b == nil || b.data == nil {
		return nil, errors.New("v8go: no blob")
	}
	initializeIfNecessary()
	var copts C.IsolateOptions
	copts.initial_old_space_bytes = C.size_t(opts.InitialOldSpaceBytes)
	copts.max_old_space_bytes = C.size_t(opts.MaxOldSpaceBytes)
	copts.max_young_space_bytes = C.size_t(opts.MaxYoungSpaceBytes)
	iso := &Isolate{
		ptr: C.NewIsolateFromSnapshotWithOptions(b.data, C.int(b.size), copts),
		cbs: make(map[int]FunctionCallback),
	}
	iso.null = newValueNull(iso)
	iso.undefined = newValueUndefined(iso)
	iso.snapshotTemplates = make([]*template, 0, len(b.kinds))
	for k := range b.kinds {
		ptr := C.IsolateSnapshotTemplate(iso.ptr, C.int(k), C.int(b.kinds[k]))
		if ptr == nil {
			iso.Dispose()
			return nil, fmt.Errorf("v8go: snapshot template %d is missing", k)
		}
		iso.snapshotTemplates = append(iso.snapshotTemplates,
			&template{ptr: ptr, iso: iso, function: b.kinds[k] == 1, replayed: true})
	}
	return iso, nil
}

// IsFromSnapshot says the isolate was made from a snapshot blob, so its
// contexts can be deserialised (NewContextFromSnapshotAt) and its template
// construction replayed.
func (i *Isolate) IsFromSnapshot() bool { return i != nil && i.snapshotTemplates != nil }

// CreateBlobContexts is CreateBlob for several contexts, which become the
// snapshot's contexts 0, 1, … in order (NewContextFromSnapshotAt).
func (s *SnapshotCreator) CreateBlobContexts(ctxs []*Context, rec *Recording) ([]byte, error) {
	iso := s.iso
	if len(ctxs) == 0 {
		return nil, errors.New("v8go: no context to snapshot")
	}
	for _, ctx := range ctxs {
		if ctx == nil || ctx.iso != iso {
			return nil, errors.New("v8go: the snapshot contexts must be on the creator's isolate")
		}
	}
	for _, t := range rec.templates {
		if C.SnapshotCreatorAddTemplate(iso.ptr, t.ptr) < 0 {
			return nil, errors.New("v8go: a recorded template could not be added")
		}
	}
	for i, ctx := range ctxs {
		if got := C.SnapshotCreatorAddContext(iso.ptr, ctx.ptr); int(got) != i {
			return nil, fmt.Errorf("v8go: context %d could not be added (%d)", i, int(got))
		}
	}
	return s.cut(rec)
}

// cut releases every handle on the creator's isolate and serialises it.
func (s *SnapshotCreator) cut(rec *Recording) ([]byte, error) {
	iso := s.iso
	for _, c := range contextsOf(iso) {
		c.Close()
	}
	for _, t := range append(append([]*template(nil), rec.templates...), rec.derived...) {
		if t.ptr != nil {
			C.TemplateRelease(t.ptr)
			t.ptr = nil
		}
	}
	var size C.int
	data := C.SnapshotCreatorCreateBlob(iso.ptr, &size)
	iso.ptr = nil
	if data == nil {
		return nil, errors.New("v8go: V8 could not create the blob")
	}
	defer C.free(unsafe.Pointer(data))
	blob := C.GoBytes(unsafe.Pointer(data), size)
	n := len(rec.kinds)
	header := []byte{byte(n), byte(n >> 8), byte(n >> 16), byte(n >> 24)}
	for _, fn := range rec.kinds {
		if fn {
			header = append(header, 1)
		} else {
			header = append(header, 0)
		}
	}
	return append(header, blob...), nil
}

// NewContextFromSnapshotAt deserialises the snapshot's context index, around
// the global proxy KeepGlobal parked under adoptFrom when there is one.
func NewContextFromSnapshotAt(iso *Isolate, index, adoptFrom int) (*Context, error) {
	if iso == nil || iso.snapshotTemplates == nil {
		return nil, errors.New("v8go: this isolate was not made from a snapshot")
	}
	ctxMutex.Lock()
	ctxSeq++
	ref := ctxSeq
	ctxMutex.Unlock()
	ptr := C.NewContextFromSnapshot(iso.ptr, C.int(index), C.int(ref), C.int(adoptFrom))
	if ptr == nil {
		return nil, fmt.Errorf("v8go: the snapshot's context %d could not be deserialised", index)
	}
	ctx := &Context{ref: ref, ptr: ptr, iso: iso}
	ctx.register()
	return ctx, nil
}

// Counting the calls a table's callbacks take: a creator that must know
// which natives its construction script reached (an embedder's audit that
// nothing per-document ran while the snapshot's context was built).

type tableCounts struct {
	mu     sync.Mutex
	counts []atomic.Int64
}

// CountCalls turns per-entry call counting on (or off) for the table.
func (t *CallbackTable) CountCalls(on bool) {
	t.mu.Lock()
	defer t.mu.Unlock()
	defer t.watch()
	if !on {
		t.counting = nil
		return
	}
	t.counting = &tableCounts{}
}

// Calls answers how often each entry was called since counting began, by
// 1-based entry (as CallbackName names them); entries never called are
// absent.
func (t *CallbackTable) Calls() map[int]int64 {
	t.mu.RLock()
	c := t.counting
	t.mu.RUnlock()
	out := map[int]int64{}
	if c == nil {
		return out
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	for i := range c.counts {
		if n := c.counts[i].Load(); n > 0 {
			out[i+1+t.base] = n
		}
	}
	return out
}

func (t *CallbackTable) count(k int) {
	t.mu.RLock()
	c := t.counting
	t.mu.RUnlock()
	if c == nil || k < 1 {
		return
	}
	t.mu.RLock()
	k -= t.base
	t.mu.RUnlock()
	c.mu.Lock()
	if k > len(c.counts) {
		grown := make([]atomic.Int64, k+64)
		for i := range c.counts {
			grown[i].Store(c.counts[i].Load())
		}
		c.counts = grown
	}
	c.counts[k-1].Add(1)
	c.mu.Unlock()
}

// SetGuard has the table ask guard before it calls entry k (1-based, as
// CallbackName names them); false leaves the call unanswered, as a released
// callback is: undefined, with nothing run. A creator uses it to keep its
// construction script from reaching any native that is not known to answer
// the same for every realm. nil removes it.
func (t *CallbackTable) SetGuard(guard func(k int) bool) {
	t.mu.Lock()
	t.guard = guard
	t.watch()
	t.mu.Unlock()
}

// RecordingCallbackName is CallbackName for the recording in progress.
func (i *Isolate) RecordingCallbackName(k int) string {
	if l := i.log; l != nil && !l.replay {
		return l.names[k]
	}
	return ""
}
