package v8go_test

import (
	"testing"

	v8 "github.com/MrSametBurgazoglu/v8go"
)

// A weak context lives while another context holds one of its objects, and
// is collected -- its token reported -- once nothing does.
func TestContextSetWeakCollectsAnUnreachableContext(t *testing.T) {
	iso := v8.NewIsolate()
	defer iso.Dispose()
	var got []int64
	v8.SetContextCollectedHandler(func(token int64) { got = append(got, token) })
	defer v8.SetContextCollectedHandler(nil)

	holder := v8.NewContext(iso)
	defer holder.Close()
	weak := v8.NewContext(iso)
	obj, err := weak.RunScript(`({answer: 42, f() { return this.answer; }})`, "weak.js")
	if err != nil {
		t.Fatal(err)
	}
	if err := holder.Global().Set("held", obj); err != nil {
		t.Fatal(err)
	}
	obj.Release()
	weak.SetWeak(7)

	iso.LowMemoryNotification()
	if weak.Collected() || len(got) != 0 {
		t.Fatalf("a context another one holds an object of was collected (tokens %v)", got)
	}
	v, err := holder.RunScript(`held.f()`, "use.js")
	if err != nil || v.Integer() != 42 {
		t.Fatalf("the weak context's function answered %v, %v", v, err)
	}
	v.Release()

	if _, err := holder.RunScript(`held = null`, "drop.js"); err != nil {
		t.Fatal(err)
	}
	iso.LowMemoryNotification()
	if !weak.Collected() || len(got) != 1 || got[0] != 7 {
		t.Fatalf("an unreachable weak context was not collected: collected=%v tokens=%v", weak.Collected(), got)
	}
	weak.Close()
}

// ClearWeak keeps the context however unreachable it is.
func TestContextClearWeakKeepsTheContext(t *testing.T) {
	iso := v8.NewIsolate()
	defer iso.Dispose()
	ctx := v8.NewContext(iso)
	ctx.SetWeak(1)
	ctx.ClearWeak()
	iso.LowMemoryNotification()
	if ctx.Collected() {
		t.Fatal("a context made strong again was collected")
	}
	v, err := ctx.RunScript(`1 + 1`, "x.js")
	if err != nil || v.Integer() != 2 {
		t.Fatalf("got %v, %v", v, err)
	}
	ctx.Close()
}

// WeakenValues leaves no tracked handle holding the context: an object only
// the embedder held goes, one script holds stays, and StrengthenValues takes
// back what is still there.
func TestContextWeakenValuesLetsTheContextGo(t *testing.T) {
	iso := v8.NewIsolate()
	defer iso.Dispose()
	var got []int64
	v8.SetContextCollectedHandler(func(token int64) { got = append(got, token) })
	defer v8.SetContextCollectedHandler(nil)

	ctx := v8.NewContext(iso)
	kept, err := ctx.RunScript(`globalThis.kept = {n: 1}; kept`, "kept.js")
	if err != nil {
		t.Fatal(err)
	}
	loose, err := ctx.RunScript(`({n: 2})`, "loose.js")
	if err != nil {
		t.Fatal(err)
	}
	if n := ctx.StrongObjectCount(); n < 2 {
		t.Fatalf("StrongObjectCount = %d with two objects held", n)
	}
	ctx.WeakenValues()
	if n := ctx.StrongObjectCount(); n != 0 {
		t.Fatalf("StrongObjectCount = %d after WeakenValues", n)
	}
	iso.LowMemoryNotification()
	ctx.StrengthenValues()
	if n := ctx.StrongObjectCount(); n != 1 {
		t.Fatalf("StrongObjectCount = %d after StrengthenValues; want the one script kept", n)
	}
	if v, err := kept.Object().Get("n"); err != nil || v.Integer() != 1 {
		t.Fatalf("the kept object reads %v, %v", v, err)
	}
	loose.Release()

	// Weak again, and the context with it: nothing outside reaches it.
	ctx.WeakenValues()
	ctx.SetWeak(9)
	iso.LowMemoryNotification()
	if !ctx.Collected() || len(got) != 1 || got[0] != 9 {
		t.Fatalf("collected=%v tokens=%v", ctx.Collected(), got)
	}
	ctx.Close()
}
