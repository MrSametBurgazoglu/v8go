// Copyright 2019 Roger Chapman and the v8go contributors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

package v8go

// #include <stdlib.h>
// #include "v8go.h"
import "C"
import (
	"runtime"
	"sync"
	"sync/atomic"
	"unsafe"
)

// Due to the limitations of passing pointers to C from Go we need to create
// a registry so that we can lookup the Context from any given callback from V8.
// This is similar to what is described here: https://github.com/golang/go/wiki/cgo#function-variables
type ctxRef struct {
	ctx      *Context
	refCount int
}

var ctxMutex sync.RWMutex
var ctxRegistry = make(map[int]*ctxRef)

// ctxRecent answers getContext for the contexts lately called into without
// the lock or the map: every call V8 makes into Go names its context by
// reference, and that lookup was 18 ms of a 4076 ms Speedometer 3.1
// iteration. A slot holds the context whose reference falls on it; the
// reference is checked on the way out, so a slot another context has taken
// is a miss and nothing else. It is filled under the read lock and emptied
// under the write lock that takes the context out of the registry, so it
// never names a context the registry has let go of.
var ctxRecent [ctxRecentSize]unsafe.Pointer // *Context, atomically

const ctxRecentSize = 256

var ctxSeq = 0

// Context is a global root execution environment that allows separate,
// unrelated, JavaScript applications to run in a single instance of V8.
type Context struct {
	ref int
	ptr C.ContextPtr
	iso *Isolate
	// callbacks is the table the context's snapshot templates call into
	// (snapshot.go); nil for a context that has none.
	callbacks *CallbackTable
}

type contextOptions struct {
	iso   *Isolate
	gTmpl *ObjectTemplate
}

// ContextOption sets options such as Isolate and Global Template to the NewContext
type ContextOption interface {
	apply(*contextOptions)
}

// NewContext creates a new JavaScript context; if no Isolate is passed as a
// ContextOption than a new Isolate will be created.
// Ref is this context's reference number, which identifies it to KeepGlobal
// and NewContextAdoptingGlobal.
func (c *Context) Ref() int {
	if c == nil {
		return 0
	}
	return int(c.ref)
}

// KeepGlobal detaches this context's global proxy and parks it under this
// context's ref for a later NewContextAdoptingGlobal naming that ref, which is
// how one browsing context keeps one `window` across a change of document. The
// context stays valid and the caller closes it as usual, immediately
// afterwards.
//
// A detached context must not run script again.
func (c *Context) KeepGlobal() bool {
	if c == nil || c.ptr == nil {
		return false
	}
	kept := C.ContextKeepGlobal(c.ptr, C.int(c.ref)) != 0
	runtime.KeepAlive(c)
	return kept
}

// NewContextAdoptingGlobal is NewContext built around the global proxy a
// previous KeepGlobal parked under adoptFrom — the ref of the context being
// replaced. With nothing parked, or adoptFrom 0, it is NewContext.
//
// V8 adopts the proxy only when gTmpl is compatible with the template the
// proxy was made for, and silently mints a fresh one otherwise — assert
// identity where it matters rather than assuming it.
func NewContextAdoptingGlobal(iso *Isolate, gTmpl *ObjectTemplate, adoptFrom int) *Context {
	if iso == nil {
		iso = NewIsolate()
	}
	if gTmpl == nil {
		gTmpl = &ObjectTemplate{&template{}}
	}

	ctxMutex.Lock()
	ctxSeq++
	ref := ctxSeq
	ctxMutex.Unlock()

	ctx := &Context{
		ref: ref,
		ptr: C.NewContextAdoptingGlobal(iso.ptr, gTmpl.ptr, C.int(ref), C.int(adoptFrom)),
		iso: iso,
	}
	ctx.adoptLogTable()
	ctx.register()
	runtime.KeepAlive(gTmpl)
	return ctx
}

func NewContext(opt ...ContextOption) *Context {
	opts := contextOptions{}
	for _, o := range opt {
		if o != nil {
			o.apply(&opts)
		}
	}

	if opts.iso == nil {
		opts.iso = NewIsolate()
	}

	if opts.gTmpl == nil {
		opts.gTmpl = &ObjectTemplate{&template{}}
	}

	ctxMutex.Lock()
	ctxSeq++
	ref := ctxSeq
	ctxMutex.Unlock()

	ctx := &Context{
		ref: ref,
		ptr: C.NewContext(opts.iso.ptr, opts.gTmpl.ptr, C.int(ref)),
		iso: opts.iso,
	}
	ctx.adoptLogTable()
	ctx.register()
	runtime.KeepAlive(opts.gTmpl)
	return ctx
}

// Isolate gets the current context's parent isolate.
func (c *Context) Isolate() *Isolate {
	return c.iso
}

func (c *Context) RetainedValueCount() int {
	ctxMutex.Lock()
	defer ctxMutex.Unlock()
	return int(C.ContextRetainedValueCount(c.ptr))
}

// InUse reports whether the context is being worked in further up the stack:
// a script or call entered it, or one of its functions is running a Go
// callback. Close must not be called then — the frames below still write
// through the context and release values tracked in it on their way out — so
// an embedder that may tear a context down from inside script asks first. A
// closed context is not in use.
func (c *Context) InUse() bool {
	if c == nil || c.ptr == nil {
		return false
	}
	return C.ContextInUse(c.ptr) != 0
}

// RunScript executes the source JavaScript; origin (a.k.a. filename) provides a
// reference for the script and used in the stack trace if there is an error.
// error will be of type `JSError` if not nil.
func (c *Context) RunScript(source string, origin string) (*Value, error) {
	cSource := C.CString(source)
	cOrigin := C.CString(origin)
	defer C.free(unsafe.Pointer(cSource))
	defer C.free(unsafe.Pointer(cOrigin))

	rtn := C.RunScript(c.ptr, cSource, C.int(len(source)), cOrigin)
	return valueResult(c, rtn)
}

// RunBuiltinScript is RunScript for the embedder's own code: the script is
// compiled as Isolate.CompileBuiltinScript compiles one, so the functions it
// defines are built-ins to V8 (native code to Function.prototype.toString,
// no frames in a stack trace), then run in c. It has no name, and keeps no
// handle to the compiled script; V8's compilation cache dedupes a text run
// again.
func (c *Context) RunBuiltinScript(source string) (*Value, error) {
	cSource := C.CString(source)
	defer C.free(unsafe.Pointer(cSource))
	rtn := C.RunBuiltinScript(c.ptr, cSource, C.int(len(source)))
	return valueResult(c, rtn)
}

// RunScriptAt is RunScript for a script that does not start at the top of
// its resource: an inline <script> in a document. lineOffset and
// columnOffset (from zero; the column applies to the first line) place it,
// so the line and column an error or a stack frame reports are the
// resource's, not the script's own.
func (c *Context) RunScriptAt(source, origin string, lineOffset, columnOffset int) (*Value, error) {
	cSource := C.CString(source)
	cOrigin := C.CString(origin)
	defer C.free(unsafe.Pointer(cSource))
	defer C.free(unsafe.Pointer(cOrigin))

	rtn := C.RunScriptAt(c.ptr, cSource, C.int(len(source)), cOrigin, C.int(lineOffset), C.int(columnOffset))
	return valueResult(c, rtn)
}

// TakeException returns the value thrown by the most recent JavaScript
// exception that came back to Go as a JSError on this context's isolate, and
// forgets it; nil when it was already taken or has been collected. Call it
// straight after the call that failed: the next JSError replaces it.
func (c *Context) TakeException() *Value {
	ptr := C.ContextTakeException(c.ptr)
	if ptr == nil {
		return nil
	}
	return &Value{ptr: ptr, ctx: c}
}

// Global returns the global proxy object.
// Global proxy object is a thin wrapper whose prototype points to actual
// context's global object with the properties like Object, etc. This is
// done that way for security reasons.
// Please note that changes to global proxy object prototype most probably
// would break the VM — V8 expects only global object as a prototype of
// global proxy object.
func (c *Context) Global() *Object {
	valPtr := C.ContextGlobal(c.ptr)
	v := &Value{ptr: valPtr, ctx: c}
	return &Object{v}
}

// PrivateSymbol is the private symbol named name, as a value an embedder's
// own script can key a property by: `obj[key]` reads and writes a property no
// other script can list or reach -- Reflect.ownKeys, getOwnPropertySymbols
// and a Proxy all skip it, and Symbol.for never answers it. It is the same
// private Object.SetPrivate keys by the same name, throughout the isolate.
//
// A private-keyed property is found only on the object that owns it: a read
// does not walk the prototype chain. Anyone holding the value can use it, so
// it must never be handed to script the embedder does not trust. The handle
// is owned by the caller.
func (c *Context) PrivateSymbol(name string) *Value {
	cname := C.CString(name)
	defer C.free(unsafe.Pointer(cname))
	return &Value{ptr: C.ContextPrivateSymbol(c.ptr, cname), ctx: c}
}

// PrivateSymbolFunction is a function of this context that answers
// PrivateSymbol(name) for a string argument, without a crossing into Go: for
// the embedder's own scripts to mint their keys by. Called as (description,
// true) it answers a FRESH private symbol instead, unique per call -- the
// private counterpart of Symbol(description). It must never reach script
// the embedder does not trust. The handle is owned by the caller.
func (c *Context) PrivateSymbolFunction() (*Function, error) {
	val, err := valueResult(c, C.ContextPrivateSymbolFunction(c.ptr))
	if err != nil {
		return nil, err
	}
	return val.AsFunction()
}

// CloneFunction is a function of this context that answers a shallow copy of
// the object it is given, under the same hidden class: own accessors and
// private keys included, without a crossing into Go or a transition to look
// up. It answers undefined for anything that is not an ordinary object. For
// the embedder's own scripts; the handle is owned by the caller.
func (c *Context) CloneFunction() (*Function, error) {
	val, err := valueResult(c, C.ContextCloneFunction(c.ptr))
	if err != nil {
		return nil, err
	}
	return val.AsFunction()
}

// SecurityToken is the value V8 compares when script in one context reaches
// into an object belonging to another. Contexts with tokens that are not the
// same object cannot read each other's globals: the access check fires and the
// read throws. That is what a browser wants between cross-origin documents.
//
// The handle is owned by the caller.
func (c *Context) SecurityToken() *Value {
	valPtr := C.ContextSecurityToken(c.ptr)
	return &Value{ptr: valPtr, ctx: c}
}

// SetSecurityToken makes this context share token's identity, so that a context
// holding the same token may reach into this one's objects — the same-origin
// relationship two documents of one site have, and what an embedder needs for a
// same-origin iframe. A nil token restores V8's default, which is a token
// unique to this context and so reachable from no other.
func (c *Context) SetSecurityToken(token *Value) {
	var ptr C.ValuePtr
	if token != nil {
		ptr = token.ptr
	}
	C.ContextSetSecurityToken(c.ptr, ptr)
	runtime.KeepAlive(token)
}

// SetCrossOriginHook stores fn as the function that answers this context's
// accesses to another context's global proxy that V8 would refuse — one whose
// template called SetCrossOriginHandler and whose context carries another
// security token. It is called as fn(receiver, key, op, value), op 0 get, 1
// set, 2 has, 3 delete, 4 own keys (key undefined); what it returns is the
// answer, and what it throws is thrown. nil removes it.
func (c *Context) SetCrossOriginHook(fn *Value) {
	var ptr C.ValuePtr
	if fn != nil {
		ptr = fn.ptr
	}
	C.ContextSetCrossOriginHook(c.ptr, ptr)
	runtime.KeepAlive(fn)
}

// AllowCodeGenerationFromStrings says whether script in this context may
// turn a string into code: eval, new Function, the string forms of
// setTimeout/setInterval that an embedder builds on them. Refused, each throws
// an EvalError whose message is message — the hook an embedder's Content
// Security Policy ("script-src" without 'unsafe-eval') needs.
func (c *Context) AllowCodeGenerationFromStrings(allow bool, message string) {
	flag := C.int(0)
	if allow {
		flag = 1
	}
	var cmsg *C.char
	if !allow && message != "" {
		cmsg = C.CString(message)
		defer C.free(unsafe.Pointer(cmsg))
	}
	C.ContextAllowCodeGeneration(c.ptr, flag, cmsg)
}

// SetCodeGenerationRefusedHandler registers cb to hear each string
// compilation refused in a context of this isolate that refuses them
// (Context.AllowCodeGenerationFromStrings(false, ...)): eval, new Function.
// The refusal stands whatever cb does; cb must not run script.
func (i *Isolate) SetCodeGenerationRefusedHandler(cb func(*Context)) {
	if i.ptr == nil {
		return
	}
	codeGenerationCallbacks.Store(i.ptr, cb)
	C.IsolateSetCodeGenerationRefusedCallback(i.ptr)
}

var codeGenerationCallbacks sync.Map

//export goCodeGenerationRefused
func goCodeGenerationRefused(iso C.IsolatePtr, ctxRef C.int) {
	v, ok := codeGenerationCallbacks.Load(iso)
	if !ok {
		return
	}
	if cb, ok := v.(func(*Context)); ok {
		cb(getContext(int(ctxRef)))
	}
}

// PerformMicrotaskCheckpoint runs the default MicrotaskQueue until empty.
// This is used to make progress on Promises.
func (c *Context) PerformMicrotaskCheckpoint() {
	C.IsolatePerformMicrotaskCheckpoint(c.iso.ptr)
}

// Close will dispose the context and free the memory.
// Access to any values associated with the context after calling Close may panic.
func (c *Context) Close() {
	c.deregister()
	// The resolvers are keyed by the pointer about to be freed, and a later
	// context can be given the same address.
	moduleResolvers.Delete(c.ptr)
	dynamicImportResolvers.Delete(c.ptr)
	importMetaResolvers.Delete(c.ptr)
	C.ContextFree(c.ptr)
	c.ptr = nil
}

func (c *Context) register() {
	ctxMutex.Lock()
	r := ctxRegistry[c.ref]
	if r == nil {
		r = &ctxRef{ctx: c}
		ctxRegistry[c.ref] = r
	}
	r.refCount++
	ctxMutex.Unlock()
}

func (c *Context) deregister() {
	ctxMutex.Lock()
	defer ctxMutex.Unlock()
	r := ctxRegistry[c.ref]
	if r == nil {
		return
	}
	r.refCount--
	if r.refCount <= 0 {
		delete(ctxRegistry, c.ref)
		atomic.CompareAndSwapPointer(&ctxRecent[c.ref&(ctxRecentSize-1)], unsafe.Pointer(r.ctx), nil)
	}
}

func getContext(ref int) *Context {
	slot := &ctxRecent[ref&(ctxRecentSize-1)]
	if c := (*Context)(atomic.LoadPointer(slot)); c != nil && c.ref == ref {
		return c
	}
	ctxMutex.RLock()
	defer ctxMutex.RUnlock()
	r := ctxRegistry[ref]
	if r == nil {
		return nil
	}
	atomic.StorePointer(slot, unsafe.Pointer(r.ctx))
	return r.ctx
}

//export goContext
func goContext(ref int) C.ContextPtr {
	ctx := getContext(ref)
	if ctx == nil {
		// The context has been closed while something still held a handle
		// into it — a function belonging to a document that has gone away,
		// called from one that has not. Dereferencing here segfaults the
		// process from inside cgo, where no Go recover can reach it; a null
		// ContextPtr makes the C++ side fail the call instead, and the caller
		// sees an error it can report.
		return nil
	}
	return ctx.ptr
}

func valueResult(ctx *Context, rtn C.RtnValue) (*Value, error) {
	if rtn.value == nil {
		return nil, newJSError(rtn.error)
	}
	return &Value{ptr: rtn.value, ctx: ctx, note: rtn.note}, nil
}

func objectResult(ctx *Context, rtn C.RtnValue) (*Object, error) {
	if rtn.value == nil {
		return nil, newJSError(rtn.error)
	}
	return &Object{&Value{ptr: rtn.value, ctx: ctx, note: rtn.note}}, nil
}

// CodeGenerationCheck is asked about one compilation from a string, and
// about eval of a non-string, in a context that does not allow them outright
// (Context.AllowCodeGenerationFromStrings(false, ...)): an embedder that
// decides every one itself refuses in every context and allows here. source is the
// string, or the code-like object; codeLike says V8 found it code-like (for
// the Function constructor: every argument was). The answer is whether to
// compile, and, when modified is true, the text to compile instead — a
// code-like object's own text, without which eval hands the object back.
// The callback may run script; source is valid only during the call and must
// not be released. eval of an object passes codeLike false whatever the
// object is (V8 computes it for the Function constructor only); the check
// recognises its own objects with Value.IsCodeLike.
type CodeGenerationCheck func(ctx *Context, source *Value, codeLike bool) (allowed bool, replacement string, modified bool)

// SetCodeGenerationCheck replaces V8's code-generation callback for this
// isolate with check. It supersedes SetCodeGenerationRefusedHandler: the
// isolate has one such callback, and the most recent registration of either
// is the one V8 calls.
func (i *Isolate) SetCodeGenerationCheck(check CodeGenerationCheck) {
	if i.ptr == nil {
		return
	}
	codeGenerationChecks.Store(i.ptr, check)
	C.IsolateSetCodeGenerationCheckCallback(i.ptr)
}

var codeGenerationChecks sync.Map

// WasmCodeGenerationCheck is asked before V8 compiles a WebAssembly module
// in ctx — WebAssembly.compile, instantiate, the Module constructor and the
// streaming forms — and answers whether it may. ctx is nil for a context
// v8go did not make. A refusal makes the call throw a CompileError (the
// asynchronous forms reject with one). The callback runs inside V8 and must
// not run script.
type WasmCodeGenerationCheck func(ctx *Context) bool

// SetWasmCodeGenerationCheck installs check as the isolate's
// AllowWasmCodeGenerationCallback; nil allows every compilation again.
func (i *Isolate) SetWasmCodeGenerationCheck(check WasmCodeGenerationCheck) {
	if i.ptr == nil {
		return
	}
	if check == nil {
		wasmCodeGenerationChecks.Delete(i.ptr)
	} else {
		wasmCodeGenerationChecks.Store(i.ptr, check)
	}
	C.IsolateSetWasmCodeGenerationCheckCallback(i.ptr)
}

var wasmCodeGenerationChecks sync.Map

//export goWasmCodeGenerationCheck
func goWasmCodeGenerationCheck(iso C.IsolatePtr, ctxRef C.int) C.int {
	v, ok := wasmCodeGenerationChecks.Load(iso)
	if !ok {
		return 1
	}
	check, ok := v.(WasmCodeGenerationCheck)
	if !ok || check == nil {
		return 1
	}
	var ctx *Context
	if ctxRef != 0 {
		ctx = getContext(int(ctxRef))
	}
	if check(ctx) {
		return 1
	}
	return 0
}

//export goCodeGenerationCheck
func goCodeGenerationCheck(iso C.IsolatePtr, ctxRef C.int, val C.ValuePtr, codeLike C.int, out **C.char, outLen *C.int) C.int {
	v, ok := codeGenerationChecks.Load(iso)
	if !ok {
		return 0
	}
	check, ok := v.(CodeGenerationCheck)
	if !ok || check == nil {
		return 0
	}
	ctx := getContext(int(ctxRef))
	var source *Value
	if ctx != nil {
		source = &Value{ptr: val, ctx: ctx}
	} else {
		source = &Value{ptr: val}
	}
	allowed, replacement, modified := check(ctx, source, codeLike != 0)
	if modified {
		*out = C.CString(replacement)
		*outLen = C.int(len(replacement))
	}
	if allowed {
		return 1
	}
	return 0
}
