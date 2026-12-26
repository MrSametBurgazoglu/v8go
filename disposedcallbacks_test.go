package v8go

import (
	"runtime"
	"sync/atomic"
	"testing"
	"time"
)

// An isolate whose callbacks refer to templates of its own is collected once it
// is disposed of. The template's finalizer sat on a cycle through the isolate's
// list of callbacks, and a finalizer on a cycle never runs.
func TestADisposedIsolateIsCollected(t *testing.T) {
	const made = 20
	var gone int32
	for n := 0; n < made; n++ {
		func() {
			iso := NewIsolate()
			var global *ObjectTemplate
			data := new([1 << 16]byte)
			runtime.SetFinalizer(data, func(interface{}) { atomic.AddInt32(&gone, 1) })
			fn := NewFunctionTemplate(iso, func(info *FunctionCallbackInfo) *Value {
				_, _ = global, data
				return nil
			})
			global = NewObjectTemplate(iso)
			_ = global.Set("f", fn)
			ctx := NewContext(iso, global)
			if _, err := ctx.RunScript("f()", ""); err != nil {
				t.Fatal(err)
			}
			ctx.Close()
			iso.Dispose()
			fn.Release() // after the isolate, which must do nothing
		}()
	}
	for n := 0; n < 50; n++ {
		runtime.GC()
		if atomic.LoadInt32(&gone) >= made-1 {
			return
		}
		time.Sleep(10 * time.Millisecond)
	}
	t.Errorf("the callbacks of %d of %d disposed isolates are gone", atomic.LoadInt32(&gone), made)
}

// A Go string or number given to an object or a template is made into a handle,
// which goes once V8 has copied it.
func TestPrimitivesSetFromGoLeaveNoHandles(t *testing.T) {
	iso := NewIsolate()
	defer iso.Dispose()
	ctx := NewContext(iso)
	defer ctx.Close()
	global := ctx.Global()
	defer global.Release()
	set := func() {
		tmpl := NewObjectTemplate(iso)
		defer tmpl.Release()
		if err := tmpl.Set("a", "text"); err != nil {
			t.Fatal(err)
		}
		if err := tmpl.SetPrivate("p", true); err != nil {
			t.Fatal(err)
		}
		if err := global.Set("a", int32(7)); err != nil {
			t.Fatal(err)
		}
		if err := global.SetIdx(3, "text"); err != nil {
			t.Fatal(err)
		}
		if err := global.SetPrivate("p", 1.5); err != nil {
			t.Fatal(err)
		}
	}
	count := func() int { return ctx.RetainedValueCount() + iso.InternalContextValueCount() }
	set()
	before := count()
	for n := 0; n < 100; n++ {
		set()
	}
	if grown := count() - before; grown > 0 {
		t.Errorf("%d handles are left of 500 values", grown)
	}
	if got, err := ctx.RunScript("a + globalThis[3]", ""); err != nil || got.String() != "7text" {
		t.Errorf("the window reads %v, %v, want 7text", got, err)
	}
}
