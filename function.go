// Copyright 2021 Roger Chapman and the v8go contributors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

package v8go

// #include "v8go.h"
import "C"
import (
	"errors"
	"unsafe"
)

// Function is a JavaScript function.
type Function struct {
	*Value
}

// Call this JavaScript function with the given arguments.
//
// A function whose context has been closed answers an error rather than being
// called: the handle it holds points into a disposed context, and V8 reads
// freed memory from it. That happens whenever a document keeps a callable
// belonging to one that has gone away, which an iframe navigating itself does
// routinely.
func (fn *Function) Call(recv Valuer, args ...Valuer) (*Value, error) {
	if fn == nil || fn.Value == nil || fn.ctx == nil || getContext(fn.ctx.ref) == nil {
		return nil, errors.New("v8go: the function's context has been closed")
	}
	var argptr *C.ValuePtr
	if len(args) > 0 {
		var cArgs = make([]C.ValuePtr, len(args))
		for i, arg := range args {
			cArgs[i] = arg.value().ptr
		}
		argptr = (*C.ValuePtr)(unsafe.Pointer(&cArgs[0]))
	}
	rtn := C.FunctionCall(fn.ptr, recv.value().ptr, C.int(len(args)), argptr)
	return valueResult(fn.ctx, rtn)
}

// Brief is what a call's result was, where that is all the caller wants:
// nothing was made for the value itself, so there is nothing to release.
type Brief struct{ note C.ValueNote }

// Boolean is the result when it was a boolean or a 32-bit integer, as
// Value.Boolean reads those, and false for anything else.
func (b Brief) Boolean() bool {
	return b.note.kind&(C.NoteBool|C.NoteInt32) != 0 && b.note.num != 0
}

// Int32 is the result when it was a 32-bit integer or a boolean, else 0.
func (b Brief) Int32() int32 {
	if b.note.kind&(C.NoteBool|C.NoteInt32) == 0 {
		return 0
	}
	return int32(b.note.num)
}

// CallBrief is Call for a result that is a flag, a small number or of no
// interest: the crossing that makes it a handle's owner and the one that
// frees it are spared.
func (fn *Function) CallBrief(recv *Value, args ...*Value) (Brief, error) {
	if fn == nil || fn.Value == nil || fn.ctx == nil || getContext(fn.ctx.ref) == nil {
		return Brief{}, errors.New("v8go: the function's context has been closed")
	}
	var argptr *C.ValuePtr
	if len(args) > 0 {
		cArgs := make([]C.ValuePtr, len(args))
		for i, arg := range args {
			cArgs[i] = arg.ptr
		}
		argptr = &cArgs[0]
	}
	rtn := C.FunctionCallBrief(fn.ptr, recv.ptr, C.int(len(args)), argptr)
	if rtn.error.msg != nil {
		return Brief{}, newJSError(rtn.error)
	}
	return Brief{rtn.note}, nil
}

// CallInCreationContext is Call with the function's own context entered:
// the context V8 reports as entered while it runs -- HTML's entry realm for
// a callback -- is the function's, not that of the context holding the
// handle. A function whose creation context v8go did not make is called
// as Call calls it.
func (fn *Function) CallInCreationContext(recv Valuer, args ...Valuer) (*Value, error) {
	if fn == nil || fn.Value == nil || fn.ctx == nil || getContext(fn.ctx.ref) == nil {
		return nil, errors.New("v8go: the function's context has been closed")
	}
	var argptr *C.ValuePtr
	if len(args) > 0 {
		var cArgs = make([]C.ValuePtr, len(args))
		for i, arg := range args {
			cArgs[i] = arg.value().ptr
		}
		argptr = (*C.ValuePtr)(unsafe.Pointer(&cArgs[0]))
	}
	rtn := C.FunctionCallInCreationContext(fn.ptr, recv.value().ptr, C.int(len(args)), argptr)
	return valueResult(fn.ctx, rtn)
}

// Invoke a constructor function to create an object instance.
func (fn *Function) NewInstance(args ...Valuer) (*Object, error) {
	var argptr *C.ValuePtr
	if len(args) > 0 {
		var cArgs = make([]C.ValuePtr, len(args))
		for i, arg := range args {
			cArgs[i] = arg.value().ptr
		}
		argptr = (*C.ValuePtr)(unsafe.Pointer(&cArgs[0]))
	}
	rtn := C.FunctionNewInstance(fn.ptr, C.int(len(args)), argptr)
	return objectResult(fn.ctx, rtn)
}

// ScriptID is the id of the script fn was compiled from, and 0
// (v8::UnboundScript::kNoScriptId) for a function no script defines: one of
// V8's built-ins, or a function made from a FunctionTemplate. Unlike
// Function.prototype.toString, it tells a built-in from JavaScript compiled
// as an extension, which prints as native code too.
func (fn *Function) ScriptID() int {
	return int(C.FunctionScriptId(fn.ptr))
}

// Return the source map url for a function.
func (fn *Function) SourceMapUrl() *Value {
	ptr := C.FunctionSourceMapUrl(fn.ptr)
	return &Value{ptr: ptr, ctx: fn.ctx}
}
