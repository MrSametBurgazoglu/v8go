package v8go

import (
	"runtime"
	"testing"
	"time"
	"weak"
)

// An isolate whose callbacks refer to templates of its own is collected once it
// is disposed of. The template's finalizer sat on a cycle through the isolate's
// list of callbacks, and a finalizer on a cycle never runs.
func TestADisposedIsolateIsCollected(t *testing.T) {
	var held [20]weak.Pointer[[1 << 16]byte]
	for n := range held {
		func() {
			iso := NewIsolate()
			var made *ObjectTemplate
			data := new([1 << 16]byte)
			held[n] = weak.Make(data)
			fn := NewFunctionTemplate(iso, func(info *FunctionCallbackInfo) *Value {
				_, _ = made, data
				return nil
			})
			made = NewObjectTemplate(iso)
			_ = made.Set("f", fn)
			ctx := NewContext(iso, made)
			if _, err := ctx.RunScript("f()", ""); err != nil {
				t.Fatal(err)
			}
			ctx.Close()
			iso.Dispose()
			fn.Release() // after the isolate, which must do nothing
		}()
	}
	alive := 0
	for n := 0; n < 50; n++ {
		runtime.GC()
		alive = 0
		for _, data := range held {
			if data.Value() != nil {
				alive++
			}
		}
		if alive <= 1 {
			return
		}
		time.Sleep(10 * time.Millisecond)
	}
	t.Errorf("%d of %d disposed isolates' callbacks are alive", alive, len(held))
}
