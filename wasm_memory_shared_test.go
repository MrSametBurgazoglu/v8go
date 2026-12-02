package v8go_test

import (
	"testing"

	v8 "github.com/MrSametBurgazoglu/v8go"
)

// A shared WebAssembly.Memory taken out of one isolate is rebuilt in another
// over the same bytes: a Memory of the second realm whose buffer is a
// SharedArrayBuffer, with the maximum kept, and writes on either side seen
// on the other. A Memory that is not shared cannot be taken.
func TestSharedWasmMemoryCrossesIsolates(t *testing.T) {
	isoA := v8.NewIsolate()
	defer isoA.Dispose()
	a := v8.NewContext(isoA)
	defer a.Close()
	isoB := v8.NewIsolate()
	defer isoB.Dispose()
	b := v8.NewContext(isoB)
	defer b.Close()

	mem, err := a.RunScript(`const m = new WebAssembly.Memory({shared: true, initial: 1, maximum: 2});
		new Int32Array(m.buffer)[0] = 100; m`, "a.js")
	if err != nil {
		t.Fatal(err)
	}
	if !mem.IsWasmMemoryObject() {
		t.Fatal("IsWasmMemoryObject false for a Memory")
	}
	shared, err := mem.ShareWasmMemory()
	if err != nil {
		t.Fatal(err)
	}
	if shared.ByteLength() != 65536 {
		t.Errorf("byte length %d, want 65536", shared.ByteLength())
	}
	moved, err := v8.NewWasmMemoryFromShared(b, shared)
	shared.Release()
	if err != nil {
		t.Fatal(err)
	}
	if err := b.Global().Set("moved", moved); err != nil {
		t.Fatal(err)
	}
	got, err := b.RunScript(`[moved instanceof WebAssembly.Memory, moved.buffer instanceof SharedArrayBuffer,
		moved.buffer.byteLength, new Int32Array(moved.buffer)[0],
		(new Int32Array(moved.buffer)[1] = 200)].join()`, "b.js")
	if err != nil {
		t.Fatal(err)
	}
	if got.String() != "true,true,65536,100,200" {
		t.Errorf("moved memory = %q", got.String())
	}
	back, err := a.RunScript(`new Int32Array(m.buffer)[1]`, "a2.js")
	if err != nil || back.Int32() != 200 {
		t.Errorf("the original did not see the write: %v %v", back, err)
	}
	grown, err := b.RunScript(`moved.grow(1); moved.buffer.byteLength`, "b2.js")
	if err != nil || grown.Int32() != 131072 {
		t.Errorf("grow to the kept maximum: %v %v", grown, err)
	}

	plain, _ := a.RunScript(`new WebAssembly.Memory({initial: 1})`, "plain.js")
	if _, err := plain.ShareWasmMemory(); err == nil {
		t.Error("a Memory that is not shared was shared")
	}
	object, _ := a.RunScript(`({})`, "obj.js")
	if _, err := object.ShareWasmMemory(); err == nil {
		t.Error("a plain object was shared as a Memory")
	}
}
