// Copyright 2019 Roger Chapman and the v8go contributors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

package v8go

// #include <stdlib.h>
// #include "v8go.h"
import "C"

import (
	"errors"
	"sync"
	"sync/atomic"
	"unsafe"
)

var v8once sync.Once

// Isolate is a JavaScript VM instance with its own heap and
// garbage collector. Most applications will create one isolate
// with many V8 contexts for execution.
type Isolate struct {
	ptr C.IsolatePtr

	cbMutex sync.RWMutex
	cbSeq   int
	cbs     map[int]FunctionCallback
	// fastCbs holds the fast templates' callbacks, numbered from the same
	// sequence as cbs so a reference names exactly one of the two.
	fastCbs map[int]FastCallback
	// cbDir is the same callbacks by reference, for the read every call
	// from V8 makes: pages of slots under a directory, read without the
	// lock (callbackAt). The maps stay what is registered; this is how it
	// is found.
	cbDir unsafe.Pointer // *cbDirectory, read and written atomically
	// fastInfos is the stack goFastCallback takes its FastCallbackInfo
	// from, fastDepth how much of it the calls in progress hold.
	fastInfos []*FastCallbackInfo
	fastDepth int
	// stringBuf is where Value.String reads short strings (stringRoom).
	stringBuf []byte

	null      *Value
	undefined *Value

	// log is the recording or replay in progress (snapshot.go);
	// snapshotTemplates the templates of the snapshot this isolate was made
	// from; creator marks a SnapshotCreator's isolate.
	log               *templateLog
	snapshotTemplates []*template
	creator           bool
}

// PromiseRejectEvent mirrors the v8::PromiseRejectEvent enum
// (deps/include/v8-promise.h). V8 fires one of these each time a
// promise changes state in a way relevant to rejection handling.
type PromiseRejectEvent int

const (
	// PromiseRejectWithNoHandler fires when a promise is rejected
	// and no .catch/.then(_,_) handler has been attached — i.e. the
	// rejection is unhandled and would otherwise be invisible.
	PromiseRejectWithNoHandler PromiseRejectEvent = iota
	// PromiseHandlerAddedAfterReject fires when a handler is
	// attached to a promise that was previously rejected with no
	// handler (the rejection is now "handled").
	PromiseHandlerAddedAfterReject
	// PromiseRejectAfterResolved fires when reject() is called on
	// a promise that was already resolved.
	PromiseRejectAfterResolved
	// PromiseResolveAfterResolved fires when resolve() is called on
	// a promise that was already resolved.
	PromiseResolveAfterResolved
)

// promiseRejectCallbacks maps an isolate's C pointer to the Go callback
// registered via SetPromiseRejectCallback. Keyed by C.IsolatePtr (not
// *Isolate) because the C trampoline only has the raw pointer.
var promiseRejectCallbacks sync.Map

// HeapStatistics represents V8 isolate heap statistics
type HeapStatistics struct {
	TotalHeapSize            uint64
	TotalHeapSizeExecutable  uint64
	TotalPhysicalSize        uint64
	TotalAvailableSize       uint64
	UsedHeapSize             uint64
	HeapSizeLimit            uint64
	MallocedMemory           uint64
	ExternalMemory           uint64
	PeakMallocedMemory       uint64
	NumberOfNativeContexts   uint64
	NumberOfDetachedContexts uint64
}

// NewIsolate creates a new V8 isolate. Only one thread may access
// a given isolate at a time, but different threads may access
// different isolates simultaneously.
// When an isolate is no longer used its resources should be freed
// by calling iso.Dispose().
// An *Isolate can be used as a v8go.ContextOption to create a new
// Context, rather than creating a new default Isolate.
func NewIsolate() *Isolate {
	initializeIfNecessary()
	iso := &Isolate{
		ptr: C.NewIsolate(),
		cbs: make(map[int]FunctionCallback),
	}
	iso.null = newValueNull(iso)
	iso.undefined = newValueUndefined(iso)
	return iso
}

// IsolateOptions surfaces v8::Isolate::CreateParams::constraints. Any zero
// field is left at the V8 default.
//
// IMPORTANT semantic note about InitialOldSpaceBytes: this is V8's
// "initial GC threshold" hint, NOT an eager-commit directive. V8 will not
// trigger a full GC until the heap reaches this size, but the heap pages
// are still committed on demand as JS allocates. To force eager commit
// (so the OS hands out pages while the system is idle, avoiding peak-time
// VirtualAlloc denial on Windows), use Isolate.WarmupOldGenerationHeap
// after creating the isolate.
//
// MaxOldSpaceBytes / MaxYoungSpaceBytes do bound the heap as you'd expect.
// See docs/v8-windows-oom.md in the deskbot repo for the full analysis.
type IsolateOptions struct {
	InitialOldSpaceBytes uint64
	MaxOldSpaceBytes     uint64
	MaxYoungSpaceBytes   uint64
}

// NewIsolateWithOptions creates an Isolate with explicit ResourceConstraints.
// Behaves identically to NewIsolate when opts is the zero value.
func NewIsolateWithOptions(opts IsolateOptions) *Isolate {
	initializeIfNecessary()
	var copts C.IsolateOptions
	copts.initial_old_space_bytes = C.size_t(opts.InitialOldSpaceBytes)
	copts.max_old_space_bytes = C.size_t(opts.MaxOldSpaceBytes)
	copts.max_young_space_bytes = C.size_t(opts.MaxYoungSpaceBytes)
	iso := &Isolate{
		ptr: C.NewIsolateWithOptions(copts),
		cbs: make(map[int]FunctionCallback),
	}
	iso.null = newValueNull(iso)
	iso.undefined = newValueUndefined(iso)
	return iso
}

// nearHeapLimitGrowthBytes is consulted by the default goNearHeapLimitCallback
// to decide how aggressively to bump the heap limit when V8 is about to OOM.
// Embedders that want different behavior can swap the callback at the v8go
// level (see SetNearHeapLimitGrowthBytes) without touching V8 itself.
var nearHeapLimitGrowthBytes uint64 = 256 * 1024 * 1024

// SetNearHeapLimitGrowthBytes configures the per-event growth applied by
// the default near-heap-limit callback. Pass 0 to disable growth (the
// callback returns the current limit unchanged, letting V8 OOM as usual).
func SetNearHeapLimitGrowthBytes(n uint64) {
	atomic.StoreUint64(&nearHeapLimitGrowthBytes, n)
}

// AddNearHeapLimitCallback installs v8go's default near-heap-limit callback
// on the isolate. The callback fires when V8 is about to hit its configured
// max-old-generation cap; it returns a larger limit so V8 can complete the
// current allocation, then AutomaticallyRestoreInitialHeapLimit (if armed)
// brings the limit back down once usage drops.
//
// This catches the "Reached heap limit" V8 fatal subreason. It does NOT
// catch "CALL_AND_RETRY_LAST" — that fires when the OS denies a page
// commit, before V8 reaches its own cap, so the callback is never invoked.
// To prevent OS-denial OOMs, set InitialOldSpaceBytes via NewIsolateWithOptions
// so V8 commits its working memory eagerly when the OS has headroom.
func (i *Isolate) AddNearHeapLimitCallback() {
	if i.ptr == nil {
		return
	}
	C.IsolateAddNearHeapLimitCallback(i.ptr)
}

// RemoveNearHeapLimitCallback removes the v8go default callback. heapLimit
// is the value the limit should be reset to (typically the previously
// configured max-old-generation cap).
func (i *Isolate) RemoveNearHeapLimitCallback(heapLimit uint64) {
	if i.ptr == nil {
		return
	}
	C.IsolateRemoveNearHeapLimitCallback(i.ptr, C.size_t(heapLimit))
}

// AutomaticallyRestoreInitialHeapLimit asks V8 to reset the heap limit to
// its initial value (the configured max-old-generation cap from
// CreateParams::constraints) when the heap usage drops below the given
// threshold fraction. Pair with AddNearHeapLimitCallback to recover from
// transient spikes without leaving the limit permanently elevated.
func (i *Isolate) AutomaticallyRestoreInitialHeapLimit(threshold float64) {
	if i.ptr == nil {
		return
	}
	C.IsolateAutomaticallyRestoreInitialHeapLimit(i.ptr, C.double(threshold))
}

// WarmupOldGenerationHeap forces V8 to commit at least targetBytes of
// old-generation heap pages and to retain them across the call. After
// this returns the isolate's TotalHeapSize will be near targetBytes, and
// subsequent allocations up to that size do not need to ask the OS for
// new pages.
//
// This is the eager-commit primitive: it closes the cold-start
// OS-page-denial window described in docs/v8-windows-oom.md by doing
// the OS-asking work at flow startup, when the host is most likely to
// have memory headroom. Pair with V8 flag --no-memory-reducer (set via
// SetFlags before NewIsolate) so V8 keeps the warmed-up pages instead
// of returning them to the OS during idle GCs.
//
// Cost during the call: peak working set rises by ~targetBytes; V8
// metadata adds ~5-10%. The call returns once the warmup buffer has
// been collected. If targetBytes exceeds available memory the call
// returns an error rather than aborting the process.
//
// No-op if targetBytes is 0 or the isolate is disposed.
func (i *Isolate) WarmupOldGenerationHeap(targetBytes uint64) error {
	if i == nil || i.ptr == nil || targetBytes == 0 {
		return nil
	}
	rc := C.IsolateWarmupOldGenerationHeap(i.ptr, C.size_t(targetBytes))
	if rc != 0 {
		// rc encodes which V8 phase failed (1 source build, 2 compile,
		// 3 run); any non-zero is fatal-for-warmup but recoverable.
		return errIsolateWarmupFailed
	}
	return nil
}

var errIsolateWarmupFailed = errors.New(
	"v8go: WarmupOldGenerationHeap failed (likely OOM); " +
		"system memory may be too tight for the requested target size")

// goNearHeapLimitCallback is V8's near-heap-limit hook, exported for the
// C++ trampoline in v8go.cc. Returns the new heap limit V8 should adopt.
//
//export goNearHeapLimitCallback
func goNearHeapLimitCallback(iso C.IsolatePtr,
	current, initial C.size_t) C.size_t {
	if entry, ok := heapLimitPolicies.Load(iso); ok {
		policy := entry.(*heapLimitPolicy)
		if policy.growths < policy.maxGrowths {
			policy.growths++
			return current + C.size_t(policy.growth)
		}
		if policy.onExceeded != nil {
			policy.onExceeded()
		}
		return current + C.size_t(heapLimitHeadroomBytes)
	}
	grow := atomic.LoadUint64(&nearHeapLimitGrowthBytes)
	if grow == 0 {
		return current
	}
	return current + C.size_t(grow)
}

// SetPromiseRejectCallback registers a callback that fires whenever V8
// detects a promise rejection. The most important event is
// PromiseRejectWithNoHandler — a promise was rejected with no .catch
// handler, i.e. the rejection would otherwise be silently swallowed.
//
// The callback receives the rejection value, which is ONLY valid for
// the duration of the callback. Read it synchronously (e.g.
// rejection.String()) and do NOT retain the *Value — the C side frees
// the wrapper as soon as the callback returns.
func (i *Isolate) SetPromiseRejectCallback(cb func(event PromiseRejectEvent, rejection *Value)) {
	if i.ptr == nil {
		return
	}
	promiseRejectCallbacks.Store(i.ptr, cb)
	C.IsolateSetPromiseRejectCallback(i.ptr)
}

// PromiseRejectMessage is one promise-reject event with everything V8 says
// about it. Promise and Value are ONLY valid for the duration of the
// callback, like SetPromiseRejectCallback's value: pass them to script, or
// read them, but do not retain them. Value is undefined for
// PromiseHandlerAddedAfterReject, for which V8 reports none. Context is the
// context the promise was created in, or nil when v8go did not make it.
type PromiseRejectMessage struct {
	Event   PromiseRejectEvent
	Promise *Value
	Value   *Value
	Context *Context
}

// SetPromiseRejectHandler is SetPromiseRejectCallback with the promise and
// its creation context: enough for an embedder to track rejected promises
// per realm the way the HTML standard's "notify about rejected promises"
// does. It replaces any callback either method registered before.
func (i *Isolate) SetPromiseRejectHandler(cb func(PromiseRejectMessage)) {
	if i.ptr == nil {
		return
	}
	promiseRejectCallbacks.Store(i.ptr, cb)
	C.IsolateSetPromiseRejectCallback(i.ptr)
}

//export goPromiseRejectCallback
func goPromiseRejectCallback(iso C.IsolatePtr, event C.int, val C.ValuePtr, promise C.ValuePtr, ctxRef C.int) {
	v, ok := promiseRejectCallbacks.Load(iso)
	if !ok {
		return
	}
	switch cb := v.(type) {
	case func(PromiseRejectEvent, *Value):
		cb(PromiseRejectEvent(event), &Value{ptr: val})
	case func(PromiseRejectMessage):
		msg := PromiseRejectMessage{
			Event:   PromiseRejectEvent(event),
			Promise: &Value{ptr: promise},
			Value:   &Value{ptr: val},
		}
		if ctxRef != 0 {
			msg.Context = getContext(int(ctxRef))
		}
		cb(msg)
	}
}

// TerminateExecution terminates forcefully the current thread
// of JavaScript execution in the given isolate.
func (i *Isolate) TerminateExecution() {
	C.IsolateTerminateExecution(i.ptr)
}

// IsExecutionTerminating returns whether V8 is currently terminating
// Javascript execution. If true, there are still JavaScript frames
// on the stack and the termination exception is still active.
func (i *Isolate) IsExecutionTerminating() bool {
	return C.IsolateIsExecutionTerminating(i.ptr) == 1
}

// MicrotasksPolicy selects when V8 drains the microtask queue.
//
// V8 14.7 defines three policies (kExplicit, kScoped, kAuto); v8go exposes
// only the two that matter for embedders: MicrotasksAuto (the V8 default,
// drained automatically at the end of every script) and MicrotasksExplicit
// (microtasks are deferred until the embedder calls PerformMicrotaskCheckpoint).
const (
	MicrotasksAuto MicrotasksPolicy = iota
	MicrotasksExplicit
)

// MicrotasksPolicy mirrors v8::MicrotasksPolicy for the auto/explicit choice.
type MicrotasksPolicy int

// SetMicrotasksPolicy configures when V8 drains pending microtasks. With
// MicrotasksExplicit the caller controls draining via PerformMicrotaskCheckpoint;
// with MicrotasksAuto V8 drains at the end of every script.
func (i *Isolate) SetMicrotasksPolicy(p MicrotasksPolicy) {
	if i.ptr == nil {
		return
	}
	C.IsolateSetMicrotasksPolicy(i.ptr, C.int(p))
}

// PerformMicrotaskCheckpoint runs the isolate's default MicrotaskQueue until
// empty. Under MicrotasksExplicit this is the only way microtasks run; under
// MicrotasksAuto it is a no-op drain (the queue is already empty).
func (i *Isolate) PerformMicrotaskCheckpoint() {
	if i.ptr == nil {
		return
	}
	C.IsolatePerformMicrotaskCheckpoint(i.ptr)
}

// InternalContextValueCount returns the number of m_value wrappers tracked
// against the isolate's internal context (iso->GetData(0)). Values created
// with NewValue(iso, ...) — including those a FunctionTemplate callback builds
// for its return value — are tracked here and live until the isolate is
// disposed. A flat count across many callback invocations is the invariant
// the return-value release in FunctionTemplateCallback maintains; a count that
// grows with call volume is the leak that OOM'd long-running flows.
func (i *Isolate) InternalContextValueCount() int {
	return int(C.IsolateInternalContextValueCount(i.ptr))
}

type CompileOptions struct {
	CachedData *CompilerCachedData

	Mode CompileMode

	// Opaque compiles the script with an opaque origin (V8's ScriptOrigin
	// is_opaque, and not shared cross-origin): a script the embedder fetched
	// from another origin without CORS. An exception thrown by its code — at
	// its top level, or later from a function it defined — or by its
	// compile, comes back as a JSError whose Opaque is true. HTML calls this
	// the script's "muted errors".
	Opaque bool

	// LineOffset and ColumnOffset place the script in its resource, from
	// zero (the column applies to the first line): an inline script starts
	// on the document's line it is written on, and its errors and stack
	// frames report that resource's lines (V8's ScriptOrigin offsets).
	LineOffset, ColumnOffset int
}

// CheckModuleSyntax parses source as a module and reports its early error,
// if it has one, as a JSError; nothing is compiled for later. origin names
// the module in the error's location.
func (i *Isolate) CheckModuleSyntax(source, origin string) error {
	cSource := C.CString(source)
	cOrigin := C.CString(origin)
	defer C.free(unsafe.Pointer(cSource))
	defer C.free(unsafe.Pointer(cOrigin))
	rtn := C.IsolateCheckModuleSyntax(i.ptr, cSource, C.int(len(source)), cOrigin)
	if rtn.msg == nil {
		return nil
	}
	return newJSError(rtn)
}

// CompileUnboundScript will create an UnboundScript (i.e. context-indepdent)
// using the provided source JavaScript, origin (a.k.a. filename), and options.
// If options contain a non-null CachedData, compilation of the script will use
// that code cache.
// error will be of type `JSError` if not nil.
func (i *Isolate) CompileUnboundScript(source, origin string, opts CompileOptions) (*UnboundScript, error) {
	cSource := C.CString(source)
	cOrigin := C.CString(origin)
	defer C.free(unsafe.Pointer(cSource))
	defer C.free(unsafe.Pointer(cOrigin))

	var cOptions C.CompileOptions
	if opts.CachedData != nil {
		if opts.Mode != 0 {
			panic("On CompileOptions, Mode and CachedData can't both be set")
		}
		cOptions.compileOption = C.ScriptCompilerConsumeCodeCache
		cOptions.cachedData = C.ScriptCompilerCachedData{
			data:   (*C.uchar)(unsafe.Pointer(&opts.CachedData.Bytes[0])),
			length: C.int(len(opts.CachedData.Bytes)),
		}
	} else {
		cOptions.compileOption = C.int(opts.Mode)
	}
	if opts.Opaque {
		cOptions.opaque = 1
	}
	cOptions.lineOffset = C.int(opts.LineOffset)
	cOptions.columnOffset = C.int(opts.ColumnOffset)

	rtn := C.IsolateCompileUnboundScript(i.ptr, cSource, C.int(len(source)), cOrigin, cOptions)
	if rtn.ptr == nil {
		return nil, newJSError(rtn.error)
	}
	if opts.CachedData != nil {
		opts.CachedData.Rejected = int(rtn.cachedDataRejected) == 1
	}
	return &UnboundScript{
		ptr: rtn.ptr,
		iso: i,
	}, nil
}

// CompileBuiltinScript compiles source as the embedder's own built-in code
// rather than user JavaScript: a script of V8's inspector type, as
// v8::debug::CompileInspectorScript compiles one. Its functions are built-ins
// to V8 the way an extension's are -- Function.prototype.toString answers
// "function f() { [native code] }" for every one of them, and their frames
// stay out of Error.stack and the structured stack trace -- yet it is an
// ordinary script otherwise: compiled when asked, run in any context of the
// isolate (UnboundScript.Run), and kept by a startup snapshot, which an
// extension is not (V8 installs no extension in a snapshot creator's
// contexts).
//
// The script has no name and takes no code cache. V8 keeps it in the
// isolate's compilation cache, keyed by its text.
func (i *Isolate) CompileBuiltinScript(source string) (*UnboundScript, error) {
	cSource := C.CString(source)
	defer C.free(unsafe.Pointer(cSource))
	rtn := C.IsolateCompileBuiltinScript(i.ptr, cSource, C.int(len(source)))
	if rtn.ptr == nil {
		return nil, newJSError(rtn.error)
	}
	return &UnboundScript{ptr: rtn.ptr, iso: i}, nil
}

// GetHeapStatistics returns heap statistics for an isolate.
func (i *Isolate) GetHeapStatistics() HeapStatistics {
	hs := C.IsolationGetHeapStatistics(i.ptr)

	return HeapStatistics{
		TotalHeapSize:            uint64(hs.total_heap_size),
		TotalHeapSizeExecutable:  uint64(hs.total_heap_size_executable),
		TotalPhysicalSize:        uint64(hs.total_physical_size),
		TotalAvailableSize:       uint64(hs.total_available_size),
		UsedHeapSize:             uint64(hs.used_heap_size),
		HeapSizeLimit:            uint64(hs.heap_size_limit),
		MallocedMemory:           uint64(hs.malloced_memory),
		ExternalMemory:           uint64(hs.external_memory),
		PeakMallocedMemory:       uint64(hs.peak_malloced_memory),
		NumberOfNativeContexts:   uint64(hs.number_of_native_contexts),
		NumberOfDetachedContexts: uint64(hs.number_of_detached_contexts),
	}
}

// Dispose will dispose the Isolate VM; subsequent calls will panic.
func (i *Isolate) Dispose() {
	if i.ptr == nil {
		return
	}
	promiseRejectCallbacks.Delete(i.ptr)
	codeGenerationCallbacks.Delete(i.ptr)
	codeGenerationChecks.Delete(i.ptr)
	wasmCodeGenerationChecks.Delete(i.ptr)
	C.IsolateDispose(i.ptr)
	i.ptr = nil
	// Nothing calls back from here on. A template holds its isolate and has a
	// finalizer, and a callback that refers to a template made the three a
	// cycle, which Go never finalizes: the isolate stayed, with every callback
	// registered on it and all they refer to.
	i.cbMutex.Lock()
	i.cbs, i.fastCbs = nil, nil
	atomic.StorePointer(&i.cbDir, nil)
	i.cbMutex.Unlock()
	i.fastInfos, i.snapshotTemplates = nil, nil
}

// ThrowException schedules an exception to be thrown when returning to
// JavaScript. When an exception has been scheduled it is illegal to invoke
// any JavaScript operation; the caller must return immediately and only after
// the exception has been handled does it become legal to invoke JavaScript operations.
func (i *Isolate) ThrowException(value *Value) *Value {
	if i.ptr == nil {
		panic("Isolate has been disposed")
	}
	return &Value{
		ptr: C.IsolateThrowException(i.ptr, value.ptr),
	}
}

// Deprecated: use `iso.Dispose()`.
func (i *Isolate) Close() {
	i.Dispose()
}

func (i *Isolate) apply(opts *contextOptions) {
	opts.iso = i
}

// registerFastCallback is registerCallback for a FastCallback.
func (i *Isolate) registerFastCallback(cb FastCallback) int {
	i.cbMutex.Lock()
	i.cbSeq++
	ref := i.cbSeq
	if i.fastCbs == nil {
		i.fastCbs = map[int]FastCallback{}
	}
	i.fastCbs[ref] = cb
	i.publishCallback(ref, *(*unsafe.Pointer)(unsafe.Pointer(&cb)), 1)
	i.cbMutex.Unlock()
	return ref
}

func (i *Isolate) getFastCallback(ref int) FastCallback {
	var cb FastCallback
	*(*unsafe.Pointer)(unsafe.Pointer(&cb)) = i.callbackAt(ref, 1)
	return cb
}

func (i *Isolate) registerCallback(cb FunctionCallback) int {
	i.cbMutex.Lock()
	i.cbSeq++
	ref := i.cbSeq
	i.cbs[ref] = cb
	i.publishCallback(ref, *(*unsafe.Pointer)(unsafe.Pointer(&cb)), 0)
	i.cbMutex.Unlock()
	return ref
}

// A callback reference is looked up on every call V8 makes into Go: twice
// in a fast call's case, with the context's. Behind a sync.RWMutex and a map
// that was 23 ms of a 4076 ms Speedometer 3.1 iteration (getFastCallback
// 16.6, getCallback 6.0), on a path with nothing to wait for: a reference is
// handed out once, read ever after, and withdrawn when its template is
// released.
//
// References are one sequence per isolate, so they are held as pages of
// cbChunkSize slots under a directory. A slot and a directory entry are
// pointers read and written atomically (unsafe.Pointer: the module is held
// to a language version without atomic.Pointer): a read is three loads and
// takes no lock. Writers are
// serialised by cbMutex. The directory is replaced, not grown in place, so
// a reader's copy stays whole; a page that holds nothing any more is let go
// of, so an isolate that makes templates per document does not keep a page
// for every 256 it ever made.
const (
	cbChunkBits = 8
	cbChunkSize = 1 << cbChunkBits
	cbChunkMask = cbChunkSize - 1
)

// cbChunk holds the callbacks themselves -- a func value is one pointer --
// the FunctionCallbacks first and the FastCallbacks after them, so that one
// load of a slot is the callback and its kind is never in doubt. A slot
// pointing at a record of the two was one more cache miss on a call.
type cbChunk struct {
	slots [2][cbChunkSize]unsafe.Pointer
	// live is how many slots are set. Guarded by cbMutex.
	live int
}

type cbDirectory []unsafe.Pointer // *cbChunk

// publishCallback files cb, a func value of kind 0 (FunctionCallback) or 1
// (FastCallback), under ref, or withdraws ref from the kind when cb is nil.
// cbMutex is held.
func (i *Isolate) publishCallback(ref int, cb unsafe.Pointer, kind int) {
	if ref < 0 {
		return
	}
	var dir cbDirectory
	if p := (*cbDirectory)(atomic.LoadPointer(&i.cbDir)); p != nil {
		dir = *p
	}
	c := ref >> cbChunkBits
	if c >= len(dir) {
		if cb == nil {
			return
		}
		size := 2 * len(dir)
		if size < c+1 {
			size = c + 1
		}
		grown := make(cbDirectory, size)
		for k := range dir {
			grown[k] = atomic.LoadPointer(&dir[k])
		}
		atomic.StorePointer(&i.cbDir, unsafe.Pointer(&grown))
		dir = grown
	}
	chunk := (*cbChunk)(atomic.LoadPointer(&dir[c]))
	if chunk == nil {
		if cb == nil {
			return
		}
		chunk = new(cbChunk)
		atomic.StorePointer(&dir[c], unsafe.Pointer(chunk))
	}
	was := atomic.SwapPointer(&chunk.slots[kind][ref&cbChunkMask], cb)
	switch {
	case was == nil && cb != nil:
		chunk.live++
	case was != nil && cb == nil:
		chunk.live--
		if chunk.live == 0 {
			atomic.StorePointer(&dir[c], nil)
		}
	}
}

// callbackAt is the func value of that kind registered under ref, or nil.
func (i *Isolate) callbackAt(ref, kind int) unsafe.Pointer {
	p := (*cbDirectory)(atomic.LoadPointer(&i.cbDir))
	if p == nil || ref < 0 {
		return nil
	}
	c := ref >> cbChunkBits
	if c >= len(*p) {
		return nil
	}
	chunk := (*cbChunk)(atomic.LoadPointer(&(*p)[c]))
	if chunk == nil {
		return nil
	}
	return atomic.LoadPointer(&chunk.slots[kind][ref&cbChunkMask])
}

// CallbackCount is how many Go callbacks this isolate holds on behalf of the
// function templates made in it. Every FunctionTemplate registers one and
// nothing unregisters it, so an embedder that builds templates per document
// on a long-lived isolate sees this grow with every navigation — which is
// what a leak test reads it for.
func (i *Isolate) CallbackCount() int {
	i.cbMutex.RLock()
	defer i.cbMutex.RUnlock()
	return len(i.cbs) + len(i.fastCbs)
}

// unregisterCallback forgets a callback a released template registered.
func (i *Isolate) unregisterCallback(ref int) {
	i.cbMutex.Lock()
	if i.ptr == nil {
		i.cbMutex.Unlock()
		return // Dispose let go of all of them
	}
	delete(i.cbs, ref)
	delete(i.fastCbs, ref)
	i.publishCallback(ref, nil, 0)
	i.publishCallback(ref, nil, 1)
	i.cbMutex.Unlock()
}

func (i *Isolate) getCallback(ref int) FunctionCallback {
	var cb FunctionCallback
	*(*unsafe.Pointer)(unsafe.Pointer(&cb)) = i.callbackAt(ref, 0)
	return cb
}

// PumpMessageLoop runs one foreground task V8's platform holds for this
// isolate — the result of an asynchronous WebAssembly compile, for one — and
// reports whether there was one. V8 never runs these by itself; an event
// loop that does not pump sees every async compile stay pending. Call it
// where the loop performs its microtask checkpoint, until it answers false.
func (i *Isolate) PumpMessageLoop() bool {
	if i.ptr == nil {
		return false
	}
	return C.IsolatePumpMessageLoop(i.ptr) != 0
}

// EnteredOrMicrotaskContextRef is the Ref of the context whose code is
// running: the one the embedder last entered, or, inside a microtask, the
// context the microtask belongs to. Called from a callback it names the realm
// that started the call chain, which the callee's own context cannot: a
// function of another realm runs in that realm. 0 when no context is entered.
func (i *Isolate) EnteredOrMicrotaskContextRef() int {
	if i.ptr == nil {
		return 0
	}
	return int(C.IsolateEnteredOrMicrotaskContextRef(i.ptr))
}

// IncumbentContextRef is the Ref of the incumbent realm: the context of the
// topmost script function on the stack that the embedder did not author, or,
// with none, the context the embedder last entered. Called from a callback it
// names the realm whose code made the call -- what HTML's postMessage records
// as the event's source -- where EnteredOrMicrotaskContextRef names the realm
// that started the whole chain. 0 when no context is entered.
func (i *Isolate) IncumbentContextRef() int {
	if i.ptr == nil {
		return 0
	}
	return int(C.IsolateIncumbentContextRef(i.ptr))
}

// LowMemoryNotification asks V8 for a full garbage collection now — a
// Mark-Compact, the answer to a low-memory signal. It is what a test that
// asserts something was collected needs, without --expose-gc and its `gc`
// global; it is also the right call when the embedder knows memory is
// short.
func (i *Isolate) LowMemoryNotification() {
	if i.ptr == nil {
		return
	}
	C.IsolateLowMemoryNotification(i.ptr)
}

// ClearKeptObjects ends the current job for WeakRef purposes: a target
// deref'd during the job may be collected after this. Call it after each
// microtask checkpoint, as the ECMAScript host hooks require; without it a
// WeakRef never lets go.
func (i *Isolate) ClearKeptObjects() {
	if i.ptr == nil {
		return
	}
	C.IsolateClearKeptObjects(i.ptr)
}

// Heap-limit policy, per isolate.
//
// The default near-heap-limit callback grows the cap by a process-wide
// amount every time V8 asks, without end: a page that leaks is granted
// memory until the OS refuses, and the refusal is a process abort. A policy
// grants a fixed number of growths and then calls onExceeded, which is the
// embedder's chance to terminate the isolate's execution (safe from inside
// the callback) and mark the page dead; the callback then returns a little
// headroom so the allocation in flight completes and execution reaches the
// termination check, instead of V8 reporting a fatal out-of-memory and
// taking the process down.
type heapLimitPolicy struct {
	growth     uint64
	maxGrowths int
	growths    int
	onExceeded func()
}

var heapLimitPolicies sync.Map // C.IsolatePtr → *heapLimitPolicy

// SetHeapLimitPolicy installs the policy: up to maxGrowths growths of
// growthBytes each, then onExceeded. Arms the near-heap-limit callback.
func (i *Isolate) SetHeapLimitPolicy(growthBytes uint64, maxGrowths int, onExceeded func()) {
	if i.ptr == nil {
		return
	}
	heapLimitPolicies.Store(i.ptr, &heapLimitPolicy{growth: growthBytes, maxGrowths: maxGrowths, onExceeded: onExceeded})
	C.IsolateAddNearHeapLimitCallback(i.ptr)
}

// RemoveHeapLimitPolicy forgets the policy; call it before Dispose, or the
// entry outlives the isolate under an address V8 may reuse.
func (i *Isolate) RemoveHeapLimitPolicy() {
	if i.ptr == nil {
		return
	}
	heapLimitPolicies.Delete(i.ptr)
}

// heapLimitHeadroomBytes is what an exhausted policy still grants, so the
// allocation that tripped the limit completes and the termination lands.
const heapLimitHeadroomBytes = 32 * 1024 * 1024
