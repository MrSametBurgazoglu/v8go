package v8go_test

import (
	"testing"
	"time"

	v8 "github.com/MrSametBurgazoglu/v8go"
)

// A function V8 finishes compiling while no call is inside the isolate is put
// to use by the next script: the Locker of that script's call used to clear
// V8's own note that it was ready.
func TestCodeFinishedBetweenCallsIsTaken(t *testing.T) {
	v8.SetFlags("--allow-natives-syntax")
	defer v8.SetFlags("--no-allow-natives-syntax")
	ctx := v8.NewContext()
	defer ctx.Isolate().Dispose()
	defer ctx.Close()
	run := func(source string) *v8.Value {
		t.Helper()
		value, err := ctx.RunScript(source, "code.js")
		if err != nil {
			t.Fatal(err)
		}
		return value
	}
	run(`function hot(a) { let s = 0; for (let i = 0; i < a.length; i++) s += a[i] * 2; return s; }
%PrepareFunctionForOptimization(hot);
hot([1, 2, 3]); hot([1, 2, 3]);
%OptimizeMaglevOnNextCall(hot, "concurrent");
hot([1, 2, 3]);`)
	// The compile ends out here, on a thread of V8's.
	time.Sleep(300 * time.Millisecond)
	run(`hot([1, 2, 3])`)
	if !run(`hot([1, 2, 3]); %ActiveTierIsMaglev(hot)`).Boolean() {
		t.Error("the compiled code is still waiting: V8's note that it was ready was lost")
	}
}

func BenchmarkEnterIsolate(b *testing.B) {
	ctx := v8.NewContext()
	defer ctx.Isolate().Dispose()
	defer ctx.Close()
	value, err := ctx.RunScript("({a: 1})", "o.js")
	if err != nil {
		b.Fatal(err)
	}
	object, _ := value.AsObject()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		_ = object.Has("a")
	}
}
