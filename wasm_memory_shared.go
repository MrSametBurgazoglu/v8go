package v8go

// #include <stdlib.h>
// #include "v8go.h"
import "C"

import (
	"errors"
	"unsafe"
)

// IsWasmMemoryObject reports whether this value is a WebAssembly.Memory.
func (v *Value) IsWasmMemoryObject() bool {
	return C.ValueIsWasmMemoryObject(v.ptr) != 0
}

// SharedWasmMemory is a shared WebAssembly.Memory held apart from any
// isolate: its buffer's store and the wire form V8's serializer writes for
// it (maximum, address type). A Memory in another context or isolate is
// built over the same bytes with NewWasmMemoryFromShared. That is how a
// shared Memory is posted to a worker or a frame.
type SharedWasmMemory struct {
	store *BackingStore
	wire  []byte
}

// ShareWasmMemory takes a shared WebAssembly.Memory out of its isolate. A
// Memory whose buffer is not shared cannot be shared and is an error. The
// caller owns the result and must Release it.
func (v *Value) ShareWasmMemory() (*SharedWasmMemory, error) {
	var data *C.char
	var length C.size_t
	store := C.WasmMemorySerialize(v.ptr, &data, &length)
	if store == nil {
		return nil, errors.New("v8go: value is not a shared WebAssembly.Memory")
	}
	wire := C.GoBytes(unsafe.Pointer(data), C.int(length))
	C.free(unsafe.Pointer(data))
	return &SharedWasmMemory{store: &BackingStore{ptr: store}, wire: wire}, nil
}

// ByteLength is the size in bytes of the memory's store.
func (m *SharedWasmMemory) ByteLength() int {
	if m == nil {
		return 0
	}
	return m.store.ByteLength()
}

// Release drops this reference. The memory lives on while any Memory or
// buffer over it does.
func (m *SharedWasmMemory) Release() {
	if m == nil {
		return
	}
	m.store.Release()
}

// NewWasmMemoryFromShared creates a WebAssembly.Memory of ctx's realm over a
// shared memory's bytes: a fresh object whose buffer is a SharedArrayBuffer
// over the same store as the original's.
func NewWasmMemoryFromShared(ctx *Context, m *SharedWasmMemory) (*Value, error) {
	if ctx == nil || m == nil || m.store == nil || m.store.ptr == nil || len(m.wire) == 0 {
		return nil, errors.New("v8go: no shared memory")
	}
	data := C.CBytes(m.wire)
	defer C.free(data)
	ptr := C.WasmMemoryDeserialize(ctx.ptr, (*C.char)(data), C.size_t(len(m.wire)), m.store.ptr)
	if ptr == nil {
		return nil, errors.New("v8go: the memory could not be created")
	}
	return &Value{ptr: ptr, ctx: ctx}, nil
}
