package v8go_test

import (
	"fmt"
	"strings"
	"testing"

	v8 "github.com/MrSametBurgazoglu/v8go"
)

// A callback's receiver and arguments are borrowed for the call: what the
// callback keeps must be as good after it as any other handle, and what it
// gives up must leave nothing behind.

func callValuesContext(t *testing.T, name string, cb v8.FunctionCallback) (*v8.Isolate, *v8.Context) {
	t.Helper()
	iso := v8.NewIsolate()
	global := v8.NewObjectTemplate(iso)
	if err := global.Set(name, v8.NewFunctionTemplate(iso, cb)); err != nil {
		t.Fatal(err)
	}
	return iso, v8.NewContext(iso, global)
}

func TestArgumentKeptPastTheCall(t *testing.T) {
	var kept []*v8.Value
	var recv *v8.Object
	iso, ctx := callValuesContext(t, "keep", func(info *v8.FunctionCallbackInfo) *v8.Value {
		kept = append(kept, info.Args()...)
		recv = info.This()
		return nil
	})
	defer iso.Dispose()
	defer ctx.Close()
	if _, err := ctx.RunScript(`var o = {n: 7, keep}; o.keep({x: "held"}, "text", 41, true, [1, 2], 2.5); o = null`, "t.js"); err != nil {
		t.Fatal(err)
	}
	iso.LowMemoryNotification()
	iso.LowMemoryNotification()
	if len(kept) != 6 {
		t.Fatalf("kept %d arguments", len(kept))
	}
	obj, err := kept[0].AsObject()
	if err != nil {
		t.Fatal(err)
	}
	if x, _ := obj.Get("x"); x.String() != "held" {
		t.Errorf("object argument reads x = %q", x.String())
	}
	if got := kept[1].String(); got != "text" {
		t.Errorf("string argument = %q", got)
	}
	if kept[2].Int32() != 41 || !kept[3].Boolean() || kept[5].Number() != 2.5 {
		t.Errorf("primitives = %v %v %v", kept[2], kept[3], kept[5])
	}
	if n, _ := recv.Get("n"); n.Int32() != 7 {
		t.Errorf("receiver reads n = %v", n)
	}
	for _, v := range kept {
		v.Release()
	}
	recv.Release()
}

func TestReleaseAfterLeavesNoValues(t *testing.T) {
	iso, ctx := callValuesContext(t, "f", func(info *v8.FunctionCallbackInfo) *v8.Value {
		info.ReleaseAfter()
		if len(info.Args()) > 1 {
			return info.Args()[1]
		}
		return nil
	})
	defer iso.Dispose()
	defer ctx.Close()
	before := ctx.RetainedValueCount()
	v, err := ctx.RunScript(`var last; for (let i = 0; i < 500; i++) last = f({i}, {j: i}, 1, 2, 3, 4, 5, 6); last.j`, "t.js")
	if err != nil {
		t.Fatal(err)
	}
	if v.Int32() != 499 {
		t.Errorf("a returned argument read %v", v)
	}
	v.Release()
	if after := ctx.RetainedValueCount(); after != before {
		t.Errorf("%d values left after the calls", after-before)
	}
}

func TestArgumentReleasedDuringTheCall(t *testing.T) {
	iso, ctx := callValuesContext(t, "f", func(info *v8.FunctionCallbackInfo) *v8.Value {
		info.Args()[0].Release()
		info.This().Release()
		info.ReleaseAfter()
		return nil
	})
	defer iso.Dispose()
	defer ctx.Close()
	before := ctx.RetainedValueCount()
	if _, err := ctx.RunScript(`for (let i = 0; i < 100; i++) f({}, {}); undefined`, "t.js"); err != nil {
		t.Fatal(err)
	}
	if after := ctx.RetainedValueCount(); after > before+1 {
		t.Errorf("%d values left after the calls", after-before)
	}
}

func TestArgumentMadeWeakDuringTheCall(t *testing.T) {
	collected := 0
	iso, ctx := callValuesContext(t, "watch", func(info *v8.FunctionCallbackInfo) *v8.Value {
		v := info.Args()[0]
		v.SetWeakReleasing(func() { collected++ })
		return nil
	})
	defer iso.Dispose()
	defer ctx.Close()
	if _, err := ctx.RunScript(`(function(){ for (let i = 0; i < 20; i++) watch({i}); })(); undefined`, "t.js"); err != nil {
		t.Fatal(err)
	}
	iso.LowMemoryNotification()
	iso.LowMemoryNotification()
	if collected == 0 {
		t.Error("no weak argument was collected")
	}
}

func TestContextClosedByTheCall(t *testing.T) {
	iso := v8.NewIsolate()
	defer iso.Dispose()
	var inner *v8.Context
	global := v8.NewObjectTemplate(iso)
	global.Set("close", v8.NewFunctionTemplate(iso, func(info *v8.FunctionCallbackInfo) *v8.Value {
		if inner != nil {
			inner.Close()
			inner = nil
		}
		info.ReleaseAfter()
		return nil
	}))
	outer := v8.NewContext(iso, global)
	defer outer.Close()
	for i := 0; i < 20; i++ {
		inner = v8.NewContext(iso, global)
		fn, err := inner.RunScript(`(function(){ return close({}, 1, "s") })`, "t.js")
		if err != nil {
			t.Fatal(err)
		}
		if err := outer.Global().Set("g", fn); err != nil {
			t.Fatal(err)
		}
		if _, err := outer.RunScript(`g(); try { g() } catch (e) {} undefined`, "t.js"); err != nil {
			t.Fatal(err)
		}
	}
}

func TestInterceptorAnswersItsArgument(t *testing.T) {
	iso := v8.NewIsolate()
	defer iso.Dispose()
	tmpl := v8.NewObjectTemplate(iso)
	tmpl.SetNamedPropertyHandler(func(info *v8.FunctionCallbackInfo) *v8.Value {
		info.ReleaseAfter()
		return info.Args()[0]
	}, nil, 0)
	ctx := v8.NewContext(iso)
	defer ctx.Close()
	obj, err := tmpl.NewInstance(ctx)
	if err != nil {
		t.Fatal(err)
	}
	ctx.Global().Set("o", obj)
	v, err := ctx.RunScript(`o.alpha + o.beta`, "t.js")
	if err != nil {
		t.Fatal(err)
	}
	if v.String() != "alphabeta" {
		t.Errorf("read %q", v.String())
	}
}

// What is said of an argument must be what V8 answers when asked.
func TestNotesAgreeWithV8(t *testing.T) {
	type facts struct {
		undef, null, nullish, boolean, number, int32, str, fn, obj, truth bool
		i32                                                               int32
		integer                                                           int64
		num                                                               float64
		u32                                                               uint32
	}
	read := func(v *v8.Value) facts {
		return facts{v.IsUndefined(), v.IsNull(), v.IsNullOrUndefined(), v.IsBoolean(), v.IsNumber(),
			v.IsInt32(), v.IsString(), v.IsFunction(), v.IsObject(), v.Boolean(),
			v.Int32(), v.Integer(), v.Number(), v.Uint32()}
	}
	var noted []facts
	iso, ctx := callValuesContext(t, "ask", func(info *v8.FunctionCallbackInfo) *v8.Value {
		noted = append(noted, read(info.Args()[0]))
		info.ReleaseAfter()
		return nil
	})
	defer iso.Dispose()
	defer ctx.Close()
	for _, src := range []string{`undefined`, `null`, `true`, `false`, `0`, `-1`, `2147483647`, `-2147483648`,
		`2147483648`, `1.5`, `1e300`, `-1e300`, `""`, `"12"`, `"x"`, `({})`, `[]`, `(function(){})`, `(class A{})`, `ask`,
		`Symbol.iterator`, `new Proxy(function(){}, {})`, `new Number(3)`, `/x/`} {
		noted = noted[:0]
		if _, err := ctx.RunScript(`var v = `+src+`; try { ask(v) } catch (e) {} undefined`, "t.js"); err != nil {
			t.Fatalf("%s: %v", src, err)
		}
		if strings.HasPrefix(src, "Symbol") {
			continue // its conversions throw; that it got here is the test
		}
		v, err := ctx.RunScript(`v`, "t.js")
		if err != nil {
			t.Fatal(err)
		}
		if len(noted) != 1 || fmt.Sprint(noted[0]) != fmt.Sprint(read(v)) { // NaN is NaN
			t.Errorf("%s: noted %+v, asked %+v", src, noted, read(v))
		}
	}
}

func TestInternalFieldInt(t *testing.T) {
	type answer struct {
		n  int64
		ok bool
	}
	var got []answer
	iso, ctx := callValuesContext(t, "field", func(info *v8.FunctionCallbackInfo) *v8.Value {
		n, ok := info.Args()[0].InternalFieldInt()
		got = append(got, answer{n, ok})
		info.ReleaseAfter()
		return nil
	})
	defer iso.Dispose()
	defer ctx.Close()
	tmpl := v8.NewObjectTemplate(iso)
	tmpl.SetInternalFieldCount(1)
	obj, err := tmpl.NewInstance(ctx)
	if err != nil {
		t.Fatal(err)
	}
	if _, ok := obj.InternalFieldInt(); ok {
		t.Error("an unset field answered")
	}
	for _, n := range []int32{5, -3, 1 << 30, 2147483647} {
		if err := obj.SetInternalField(0, n); err != nil {
			t.Fatal(err)
		}
		if f, ok := obj.InternalFieldInt(); !ok || f != int64(n) {
			t.Errorf("field = %d, %v; set to %d", f, ok, n)
		}
	}
	ctx.Global().Set("o", obj)
	if _, err := ctx.RunScript(`field(o); field({}); field(7); field(undefined); undefined`, "t.js"); err != nil {
		t.Fatal(err)
	}
	want := []answer{{2147483647, true}, {0, false}, {0, false}, {0, false}}
	for i, w := range want {
		if i >= len(got) || got[i] != w {
			t.Fatalf("answers %v, want %v", got, want)
		}
	}
}

func TestStringsOfEveryLength(t *testing.T) {
	iso, ctx := callValuesContext(t, "len", func(info *v8.FunctionCallbackInfo) *v8.Value {
		s, w := info.Args()[0].String(), info.Args()[0].StringWTF8()
		info.ReleaseAfter()
		if s != w {
			t.Errorf("String and StringWTF8 differ at %d bytes", len(s))
		}
		v, _ := v8.NewValue(iso0(info), s)
		return v
	})
	defer iso.Dispose()
	defer ctx.Close()
	v, err := ctx.RunScript(`var bad = 0;
		for (const c of ["a", "\u00e9", "\u20ac", "\ud83d\ude00"])
			for (const n of [0, 1, 2, 60, 119, 120, 121, 1023, 1024, 1025, 5000])
				for (const s of [c.repeat(n), "x" + c.repeat(n)])
					if (len(s) !== s) bad++;
		bad`, "t.js")
	if err != nil {
		t.Fatal(err)
	}
	if v.Int32() != 0 {
		t.Errorf("%d strings came back changed", v.Int32())
	}
}

func iso0(info *v8.FunctionCallbackInfo) *v8.Isolate { return info.Context().Isolate() }

func BenchmarkCallback(b *testing.B) {
	iso := v8.NewIsolate()
	defer iso.Dispose()
	global := v8.NewObjectTemplate(iso)
	global.Set("slow", v8.NewFunctionTemplate(iso, func(info *v8.FunctionCallbackInfo) *v8.Value {
		for _, a := range info.Args() {
			if a.IsNull() || a.IsUndefined() {
				break
			}
		}
		for _, a := range info.Args() {
			a.Release()
		}
		info.This().Release()
		return nil
	}))
	global.Set("fast", v8.NewFastFunctionTemplate(iso, "s", func(info *v8.FastCallbackInfo) {
		info.ReturnInt32(int32(len(info.String(0))))
	}))
	ctx := v8.NewContext(iso, global)
	defer ctx.Close()
	for _, src := range []string{"slow()", "slow(o, 1, 'x')", "fast()", "fast('data-id')"} {
		b.Run(src, func(b *testing.B) {
			fn, err := ctx.RunScript("var o = {}; (function(n){ for (let i = 0; i < n; i++) "+src+" })", "b.js")
			if err != nil {
				b.Fatal(err)
			}
			f, _ := fn.AsFunction()
			n, _ := v8.NewValue(iso, int32(b.N))
			b.ResetTimer()
			f.Call(ctx.Global(), n)
		})
	}
}

func TestCloneFunctionCopiesTheObject(t *testing.T) {
	ctx := v8.NewContext()
	defer ctx.Isolate().Dispose()
	defer ctx.Close()
	clone, err := ctx.CloneFunction()
	if err != nil {
		t.Fatal(err)
	}
	if err := ctx.Global().Set("clone", clone); err != nil {
		t.Fatal(err)
	}
	key := ctx.PrivateSymbol("k")
	if err := ctx.Global().Set("key", key); err != nil {
		t.Fatal(err)
	}
	out, err := ctx.RunScript(`(function () {
		class Base { hello() { return 'hello'; } }
		const made = Object.create(Base.prototype);
		Object.defineProperty(made, 'own', { get() { return this[key]; }, enumerable: true, configurable: false });
		made[key] = 1;
		const copy = clone(made);
		copy[key] = 2;
		return [copy !== made, copy.own, made.own, copy.hello(), Object.keys(copy).join(),
			copy instanceof Base, clone(3) === undefined, clone(new Proxy({}, {})) === undefined].join();
	})()`, "clone.js")
	if err != nil {
		t.Fatal(err)
	}
	if got, want := out.String(), "true,2,1,hello,own,true,true,true"; got != want {
		t.Errorf("got %s, want %s", got, want)
	}
}
