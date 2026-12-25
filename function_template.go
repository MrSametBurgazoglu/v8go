// Copyright 2021 Roger Chapman and the v8go contributors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

package v8go

// #include <stdlib.h>
// #include "v8go.h"
import "C"
import (
	"runtime"
	"strconv"
	"unsafe"
)

// FunctionCallback is a callback that is executed in Go when a function is executed in JS.
type FunctionCallback func(info *FunctionCallbackInfo) *Value

// noInternalField is the thisField0 value meaning "the receiver has no
// internal field 0, or it does not hold a 32-bit integer". It is outside the
// int32 range every readable field value falls in, so no real field collides
// with it.
const noInternalField = int64(-1) << 40

// FunctionCallbackInfo is the argument that is passed to a FunctionCallback.
type FunctionCallbackInfo struct {
	ctx  *Context
	args []*Value
	this *Object
	// thisField0 is the receiver's internal field 0, read on the C++ side
	// while it still had the object. See ThisInternalField.
	thisField0 int64
	// release is the C++ frame's flag for ReleaseAfter.
	release *C.int
}

// callFrame is what one call hands its callback, in one allocation: the info,
// the receiver, and the values of a call of few arguments.
type callFrame struct {
	callHead
	args [callFrameArgs]*Value
	vals [callFrameArgs]Value
}

// shortCallFrame is callFrame for a call of one argument or none, which a
// getter's and most methods' are: half the size, made and cleared per call.
type shortCallFrame struct {
	callHead
	args [1]*Value
	vals [1]Value
}

// callHead is what both begin with.
type callHead struct {
	info FunctionCallbackInfo
	this Object
	recv Value
}

const callFrameArgs = 4

// ThisInternalField reports the receiver's internal field 0 when it holds a
// 32-bit integer, which is the shape an embedder uses to key a native object
// from its JS wrapper.
//
// It costs nothing: the value was read where the call was made, on the C++
// side, rather than fetched back across cgo. Reading it through
// This().GetInternalField(0) instead is four crossings and a handle to
// release, on the busiest path an embedder has.
func (i *FunctionCallbackInfo) ThisInternalField() (int64, bool) {
	if i.thisField0 == noInternalField {
		return 0, false
	}
	return i.thisField0, true
}

// Context is the current context that the callback is being executed in.
func (i *FunctionCallbackInfo) Context() *Context {
	return i.ctx
}

// This returns the receiver object "this".
func (i *FunctionCallbackInfo) This() *Object {
	return i.this
}

// Args returns a slice of the value arguments that are passed to the JS function.
func (i *FunctionCallbackInfo) Args() []*Value {
	return i.args
}

// ReleaseAfter gives up the receiver and every argument once the callback has
// returned, the one it returns included: what Release does, for the end of a
// callback, without a crossing for each. None of them may be used or
// released after the callback.
func (i *FunctionCallbackInfo) ReleaseAfter() {
	if i.release != nil {
		*i.release = 1
	}
}

func (i *FunctionCallbackInfo) Release() {
	for _, arg := range i.args {
		arg.Release()
	}
	i.this.Release()
}

// FunctionTemplate is used to create functions at runtime.
// There can only be one function created from a FunctionTemplate in a context.
// The lifetime of the created function is equal to the lifetime of the context.
type FunctionTemplate struct {
	*template
}

// NewFunctionTemplate creates a FunctionTemplate for a given callback.
func NewFunctionTemplate(iso *Isolate, callback FunctionCallback) *FunctionTemplate {
	if iso == nil {
		panic("nil Isolate argument not supported")
	}
	if callback == nil {
		panic("nil FunctionCallback argument not supported")
	}

	cbref := iso.registerFunction(callback)
	tmpl := iso.newTemplate(func() C.TemplatePtr { return C.NewFunctionTemplate(iso.ptr, C.int(cbref)) }, cbref, true)
	return &FunctionTemplate{tmpl}
}

// GetFunction returns an instance of this function template bound to the given context.
func (tmpl *FunctionTemplate) GetFunction(ctx *Context) *Function {
	rtn := C.FunctionTemplateGetFunction(tmpl.ptr, ctx.ptr)
	runtime.KeepAlive(tmpl)
	val, err := valueResult(ctx, rtn)
	if err != nil {
		panic(err) // TODO: Consider returning the error
	}
	return &Function{val}
}

// PrototypeSet adds a property to the prototype of every instance created
// from this FunctionTemplate. The value must be a primitive *Value (a number,
// string, boolean, ...), not a runtime JS object; for method-style callbacks
// use PrototypeMethod.
func (tmpl *FunctionTemplate) PrototypeSet(name string, val *Value) {
	if !tmpl.mutate("PrototypeSet", func() []string { return []string{name, valueDetail(val)} }) {
		return
	}
	cname := C.CString(name)
	defer C.free(unsafe.Pointer(cname))
	C.FunctionTemplatePrototypeSetValue(tmpl.ptr, cname, val.ptr, 0)
	runtime.KeepAlive(tmpl)
	runtime.KeepAlive(val)
}

// PrototypeMethod adds a method to the prototype of every instance created
// from this FunctionTemplate. When JS calls instance.method(), the Go
// callback cb receives the instance as the receiver (FunctionCallbackInfo.This).
// Returns the child FunctionTemplate backing the method so the caller can
// configure it further.
func (tmpl *FunctionTemplate) PrototypeMethod(name string, cb FunctionCallback) *FunctionTemplate {
	if cb == nil {
		panic("nil FunctionCallback argument not supported")
	}
	cbref := tmpl.iso.registerFunction(cb)
	tmpl.nameCallback(cbref, name)

	cname := C.CString(name)
	defer C.free(unsafe.Pointer(cname))
	child := tmpl.iso.newTemplate(func() C.TemplatePtr {
		return C.FunctionTemplatePrototypeSetMethod(tmpl.ptr, cname, C.int(cbref))
	}, cbref, true)
	return &FunctionTemplate{child}
}

// Note that ideally `thisAndArgs` would be split into two separate arguments, but they were combined
// to workaround an ERROR_COMMITMENT_LIMIT error on windows that was detected in CI circa 2021.
// Windows CI was removed shortly after and the workaround has been preserved conservatively. Now
// that Windows is supported again it is worth re-testing whether the split form still reproduces
// the commitment-limit error on modern runners; see follow-up tracked in the v8go Windows restore.
//
// thisField0 is the receiver's internal field 0 when it holds a 32-bit
// integer, and noInternalField otherwise. It rides along because the C++ side
// is already holding the receiver: an embedder that keys its objects by an id
// in that field would otherwise pay four cgo crossings per call — the field
// count, the field, its value, and the handle's release — to learn a number
// that was one dereference away on the side that made the call.
//
//export goFunctionCallback
func goFunctionCallback(ctxref int, cbref int, thisAndArgs *C.ValuePtr, argsCount int, thisField0 C.int64_t) C.ValuePtr {
	return goFunctionCallbackIn(ctxref, ctxref, cbref, thisAndArgs, nil, argsCount, thisField0, nil)
}

// goFunctionCallbackIn is goFunctionCallback with the context whose callback
// table a table reference is looked up in named apart from the one the call
// runs in: an interceptor runs in the realm that reached it, and its callback
// is the realm's that made the object (snapshot.go). notes says what each of
// thisAndArgs is, and release is the flag ReleaseAfter raises.
//
//export goFunctionCallbackIn
func goFunctionCallbackIn(ctxref int, tableref int, cbref int, thisAndArgs *C.ValuePtr, notes *C.ValueNote, argsCount int, thisField0 C.int64_t, release *C.int) C.ValuePtr {
	ctx := getContext(ctxref)
	if ctx == nil {
		// The context has been closed since the function was made. The C++
		// side declines the call before it gets here, so this is the second
		// fence rather than the first — but every line below reads ctx, and a
		// nil dereference in a cgo callback is a crash, not a panic anything
		// can recover.
		return nil
	}

	var frame *callHead
	var vals []Value
	var args []*Value
	switch {
	case argsCount <= 1:
		short := &shortCallFrame{}
		frame, vals, args = &short.callHead, short.vals[:], short.args[:argsCount:argsCount]
	case argsCount <= callFrameArgs:
		whole := &callFrame{}
		frame, vals, args = &whole.callHead, whole.vals[:], whole.args[:argsCount:argsCount]
	default:
		frame, vals, args = &callHead{}, make([]Value, argsCount), make([]*Value, argsCount)
	}
	info := &frame.info
	info.args = args
	frame.recv = Value{ptr: *thisAndArgs, ctx: ctx}
	frame.this.Value = &frame.recv
	info.ctx = ctx
	info.this = &frame.this
	info.thisField0 = int64(thisField0)
	info.release = release

	argv := (*[1 << 30]C.ValuePtr)(unsafe.Pointer(thisAndArgs))[1 : argsCount+1 : argsCount+1]
	for i, v := range argv {
		vals[i].ptr = v
		vals[i].ctx = ctx
		info.args[i] = &vals[i]
	}
	if notes != nil {
		said := (*[1 << 30]C.ValueNote)(unsafe.Pointer(notes))[: argsCount+1 : argsCount+1]
		frame.recv.note = said[0]
		for i := range info.args {
			vals[i].note = said[i+1]
		}
	}

	tableCtx := ctx
	if cbref < 0 && tableref != ctxref {
		if c := getContext(tableref); c != nil {
			tableCtx = c
		}
	}
	callbackFunc := lookupFunctionCallback(tableCtx, cbref)
	if callbackFunc == nil {
		// The template was released after this function was made — a
		// function kept past its context's life. Undefined, not a crash.
		return nil
	}
	if val := callbackFunc(info); val != nil {
		return val.ptr
	}
	return nil
}

// Inherit makes this template's instances inherit from parent's, so a
// generated interface's prototype chain matches the specification's hierarchy:
// HTMLDivElement -> HTMLElement -> Element -> Node -> EventTarget.
func (tmpl *FunctionTemplate) Inherit(parent *FunctionTemplate) {
	if !tmpl.mutate("Inherit", func() []string { return []string{valueDetail(parent)} }) {
		return
	}
	C.FunctionTemplateInherit(tmpl.ptr, parent.ptr)
	runtime.KeepAlive(tmpl)
	runtime.KeepAlive(parent)
}

// InstanceTemplate shapes each instance the template constructs: its internal
// fields, and the own properties WebIDL calls [LegacyUnforgeable].
func (tmpl *FunctionTemplate) InstanceTemplate() *ObjectTemplate {
	return tmpl.childTemplate(C.FunctionTemplateInstanceTemplate(tmpl.ptr), ".I")
}

// PrototypeTemplate is what every instance inherits: the interface's methods
// and its accessor pairs.
func (tmpl *FunctionTemplate) PrototypeTemplate() *ObjectTemplate {
	return tmpl.childTemplate(C.FunctionTemplatePrototypeTemplate(tmpl.ptr), ".P")
}

func (tmpl *FunctionTemplate) childTemplate(ptr C.TemplatePtr, suffix string) *ObjectTemplate {
	child := &ObjectTemplate{&template{ptr: ptr, iso: tmpl.iso, replayed: tmpl.replayed, logID: tmpl.logID + suffix}}
	runtime.KeepAlive(tmpl)
	if !tmpl.replayed {
		if l := tmpl.iso.log; l != nil && !l.replay {
			// A recording's derived templates are released with the rest
			// before the blob is cut.
			l.derived = append(l.derived, child.template)
		} else {
			runtime.SetFinalizer(child.template, (*template).finalizer)
		}
	}
	return child
}

// SetClassName sets what instances report through constructor.name.
func (tmpl *FunctionTemplate) SetClassName(name string) {
	if !tmpl.mutate("SetClassName", func() []string { return []string{name} }) {
		return
	}
	cname := C.CString(name)
	defer C.free(unsafe.Pointer(cname))
	C.FunctionTemplateSetClassName(tmpl.ptr, cname)
	runtime.KeepAlive(tmpl)
}

// SetLength sets the constructor's `length`, which WebIDL derives from the
// number of required arguments.
func (tmpl *FunctionTemplate) SetLength(length int) {
	if !tmpl.mutate("SetLength", func() []string { return []string{strconv.Itoa(length)} }) {
		return
	}
	C.FunctionTemplateSetLength(tmpl.ptr, C.int(length))
	runtime.KeepAlive(tmpl)
}

// ReadOnlyPrototype makes the constructor's `prototype` non-writable, as an
// interface object's is.
func (tmpl *FunctionTemplate) ReadOnlyPrototype() {
	if !tmpl.mutate("ReadOnlyPrototype", nil) {
		return
	}
	C.FunctionTemplateReadOnlyPrototype(tmpl.ptr)
	runtime.KeepAlive(tmpl)
}
