// Copyright 2021 Roger Chapman and the v8go contributors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

package v8go

// #include <stdlib.h>
// #include "v8go.h"
import "C"
import (
	"runtime"
	"fmt"
	"math/big"
	"unsafe"
)

// Object is a JavaScript object (ECMA-262, 4.3.3)
type Object struct {
	*Value
}

func (o *Object) MethodCall(methodName string, args ...Valuer) (*Value, error) {
	ckey := C.CString(methodName)
	defer C.free(unsafe.Pointer(ckey))

	getRtn := C.ObjectGet(o.ptr, ckey)
	prop, err := valueResult(o.ctx, getRtn)
	if err != nil {
		return nil, err
	}
	defer prop.Release()
	fn, err := prop.AsFunction()
	if err != nil {
		return nil, err
	}
	return fn.Call(o, args...)
}

// coerceValue is val as a value. minted says that it was made here, of a Go
// primitive, and is for the caller to release: V8 copies what it is given, and
// nothing else would ever let go of the handle.
func coerceValue(iso *Isolate, val interface{}) (value *Value, minted bool, err error) {
	switch v := val.(type) {
	case string, int32, uint32, int64, uint64, float64, bool, *big.Int:
		// ignoring error as code cannot reach the error state as we are already
		// validating the new value types in this case statement
		value, _ := NewValue(iso, v)
		return value, true, nil
	case Valuer:
		return v.value(), false, nil
	default:
		return nil, false, fmt.Errorf("v8go: unsupported object property type `%T`", v)
	}
}

// Set will set a property on the Object to a given value.
// Supports all value types, eg: Object, Array, Date, Set, Map etc
// If the value passed is a Go supported primitive (string, int32, uint32, int64, uint64, float64, big.Int)
// then a *Value will be created and set as the value property.
func (o *Object) Set(key string, val interface{}) error {
	value, minted, err := coerceValue(o.ctx.iso, val)
	if err != nil {
		return err
	}
	if minted {
		defer value.Release()
	}

	ckey := C.CString(key)
	defer C.free(unsafe.Pointer(ckey))
	C.ObjectSet(o.ptr, ckey, value.ptr)
	return nil
}

// Set will set a given index on the Object to a given value.
// Supports all value types, eg: Object, Array, Date, Set, Map etc
// If the value passed is a Go supported primitive (string, int32, uint32, int64, uint64, float64, big.Int)
// then a *Value will be created and set as the value property.
func (o *Object) SetIdx(idx uint32, val interface{}) error {
	value, minted, err := coerceValue(o.ctx.iso, val)
	if err != nil {
		return err
	}
	if minted {
		defer value.Release()
	}

	C.ObjectSetIdx(o.ptr, C.uint32_t(idx), value.ptr)

	return nil
}

// SetInternalField sets the value of an internal field for an ObjectTemplate instance.
// Panics if the index isn't in the range set by (*ObjectTemplate).SetInternalFieldCount.
func (o *Object) SetInternalField(idx uint32, val interface{}) error {
	value, minted, err := coerceValue(o.ctx.iso, val)

	if err != nil {
		return err
	}
	if minted {
		defer value.Release()
	}

	o.note = C.ValueNote{}
	inserted := C.ObjectSetInternalField(o.ptr, C.int(idx), value.ptr)

	if inserted == 0 {
		panic(fmt.Errorf("index out of range [%v] with length %v", idx, o.InternalFieldCount()))
	}

	return nil
}

// InternalFieldCount returns the number of internal fields this Object has.
func (o *Object) InternalFieldCount() uint32 {
	count := C.ObjectInternalFieldCount(o.ptr)
	return uint32(count)
}

// SetKey sets a property keyed by a Value -- a Symbol -- to a given value,
// with the same coercion as Set. A Symbol.for(...) key is how an embedder
// keeps a slot on an object that getOwnPropertyNames does not list.
func (o *Object) SetKey(key *Value, val interface{}) error {
	value, minted, err := coerceValue(o.ctx.iso, val)
	if err != nil {
		return err
	}
	if minted {
		defer value.Release()
	}
	C.ObjectSetValueKey(o.ptr, key.ptr, value.ptr)
	runtime.KeepAlive(key)
	return nil
}

// GetKey is Get for a property keyed by a Value -- a Symbol.
func (o *Object) GetKey(key *Value) (*Value, error) {
	rtn := C.ObjectGetValueKey(o.ptr, key.ptr)
	runtime.KeepAlive(key)
	return valueResult(o.ctx, rtn)
}

// KeyIsTrue is whether the property GetKey reads is `true`, read without
// making a handle for it.
func (o *Object) KeyIsTrue(key *Value) bool {
	yes := C.ObjectKeyIsTrue(o.ptr, key.ptr) != 0
	runtime.KeepAlive(key)
	return yes
}

// SetPrivate sets a property keyed by a v8::Private named name. Script cannot
// see it at all -- not by any key, not through Reflect.ownKeys or a Proxy --
// which is what an embedder needs for a slot a page must never reach. The
// same name answers the same private throughout the isolate.
func (o *Object) SetPrivate(name string, val interface{}) error {
	value, minted, err := coerceValue(o.ctx.iso, val)
	if err != nil {
		return err
	}
	if minted {
		defer value.Release()
	}
	cname := C.CString(name)
	defer C.free(unsafe.Pointer(cname))
	C.ObjectSetPrivate(o.ptr, cname, value.ptr)
	return nil
}

// GetPrivate reads a property SetPrivate set; undefined when there is none.
func (o *Object) GetPrivate(name string) (*Value, error) {
	cname := C.CString(name)
	defer C.free(unsafe.Pointer(cname))
	rtn := C.ObjectGetPrivate(o.ptr, cname)
	return valueResult(o.ctx, rtn)
}

// DeletePrivate removes a property SetPrivate set.
func (o *Object) DeletePrivate(name string) {
	cname := C.CString(name)
	defer C.free(unsafe.Pointer(cname))
	C.ObjectDeletePrivate(o.ptr, cname)
}

// Get tries to get a Value for a given Object property key.
func (o *Object) Get(key string) (*Value, error) {
	ckey := C.CString(key)
	defer C.free(unsafe.Pointer(ckey))

	rtn := C.ObjectGet(o.ptr, ckey)
	return valueResult(o.ctx, rtn)
}

// GetInternalField gets the Value set by SetInternalField for the given index
// or the JS undefined value if the index hadn't been set.
// Panics if given an out of range index.
func (o *Object) GetInternalField(idx uint32) *Value {
	rtn := C.ObjectGetInternalField(o.ptr, C.int(idx))
	if rtn == nil {
		panic(fmt.Errorf("index out of range [%v] with length %v", idx, o.InternalFieldCount()))
	}
	return &Value{ptr: rtn, ctx: o.ctx}

}

// GetIdx tries to get a Value at a give Object index.
func (o *Object) GetIdx(idx uint32) (*Value, error) {
	rtn := C.ObjectGetIdx(o.ptr, C.uint32_t(idx))
	return valueResult(o.ctx, rtn)
}

// Has calls the abstract operation HasProperty(O, P) described in ECMA-262, 7.3.10.
// Returns true, if the object has the property, either own or on the prototype chain.
func (o *Object) Has(key string) bool {
	ckey := C.CString(key)
	defer C.free(unsafe.Pointer(ckey))
	return C.ObjectHas(o.ptr, ckey) != 0
}

// HasRealNamedProperty reports whether the object has an own property key,
// without consulting its interceptors. An interceptor that has to know
// whether a name is already an own property of its holder — WebIDL's named
// property visibility, an expando that shadows a named property — asks this:
// an ordinary own-property check from inside the interceptor would ask the
// interceptor again.
func (o *Object) HasRealNamedProperty(key string) bool {
	ckey := C.CString(key)
	defer C.free(unsafe.Pointer(ckey))
	return C.ObjectHasRealNamedProperty(o.ptr, ckey) != 0
}

// HasRealIndexedProperty is HasRealNamedProperty for an array index.
func (o *Object) HasRealIndexedProperty(idx uint32) bool {
	return C.ObjectHasRealIndexedProperty(o.ptr, C.uint32_t(idx)) != 0
}

// HasIdx returns true if the object has a value at the given index.
func (o *Object) HasIdx(idx uint32) bool {
	return C.ObjectHasIdx(o.ptr, C.uint32_t(idx)) != 0
}

// Delete returns true if successful in deleting a named property on the object.
func (o *Object) Delete(key string) bool {
	ckey := C.CString(key)
	defer C.free(unsafe.Pointer(ckey))
	return C.ObjectDelete(o.ptr, ckey) != 0
}

// DeleteIdx returns true if successful in deleting a value at a given index of the object.
func (o *Object) DeleteIdx(idx uint32) bool {
	return C.ObjectDeleteIdx(o.ptr, C.uint32_t(idx)) != 0
}
