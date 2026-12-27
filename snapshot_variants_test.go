package v8go

import (
	"errors"
	"runtime"
	"strings"
	"testing"
)

// buildVariantSurface is a surface whose shape depends on the variant: the
// greeting is a template VALUE, and "extra" exists in one variant only.
func buildVariantSurface(iso *Isolate, who, greeting string, extra bool) *ObjectTemplate {
	global := NewObjectTemplate(iso)
	_ = global.Set("greeting", greeting)
	_ = global.Set("who", NewFunctionTemplate(iso, func(info *FunctionCallbackInfo) *Value {
		v, _ := NewValue(iso, who)
		return v
	}))
	if extra {
		_ = global.Set("extra", NewFunctionTemplate(iso, func(info *FunctionCallbackInfo) *Value {
			v, _ := NewValue(iso, "extra:"+who)
			return v
		}))
	}
	// A named interceptor whose answer names the realm whose callback ran.
	bag := NewObjectTemplate(iso)
	bag.SetNamedPropertyInterceptor(PropertyInterceptor{
		Getter: func(info *FunctionCallbackInfo) *Value {
			if info.Args()[0].String() != "owner" {
				return nil
			}
			v, _ := NewValue(iso, who)
			return v
		},
		Flags: HandlerOnlyInterceptStrings,
	})
	_ = global.Set("bag", bag)
	callable := NewObjectTemplate(iso)
	callable.SetCallAsFunctionHandler(func(info *FunctionCallbackInfo) *Value {
		v, _ := NewValue(iso, "called:"+who)
		return v
	})
	_ = global.Set("callable", callable)
	return global
}

type variantMark struct{ from, to, first int }

func recordVariants(t *testing.T) ([]byte, *Recording, []variantMark) {
	t.Helper()
	SetSnapshotSiteRoots(buildVariantSurface)
	defer SetSnapshotSiteRoots()
	creator := NewSnapshotCreator()
	iso := creator.Isolate()
	table := NewCallbackTable()
	table.CountCalls(true)
	iso.BeginRecording(table)
	var marks []variantMark
	var ctxs []*Context
	for _, v := range []struct {
		greeting string
		extra    bool
	}{{"hello", false}, {"salut", true}} {
		from, first := iso.RecordingPosition()
		global := buildVariantSurface(iso, "creator", v.greeting, v.extra)
		to, _ := iso.RecordingPosition()
		marks = append(marks, variantMark{from, to, first})
		ctx := NewContext(iso, global)
		if _, err := ctx.RunScript(`globalThis.boot = greeting + '!'; who()`, "boot.js"); err != nil {
			t.Fatal(err)
		}
		ctxs = append(ctxs, ctx)
	}
	rec := iso.EndRecording()
	// The audit: what the construction scripts called, by name.
	var called []string
	for k := range table.Calls() {
		called = append(called, rec.CallbackName(k))
	}
	if len(called) != 2 || called[0] != "who" || called[1] != "who" {
		t.Errorf("calls during the construction: %v, want [who who]", called)
	}
	blob, err := creator.CreateBlobContexts(ctxs, rec)
	if err != nil {
		t.Fatal(err)
	}
	return blob, rec, marks
}

func TestSnapshotVariantsReplayTheirOwnStretch(t *testing.T) {
	blob, rec, marks := recordVariants(t)
	SetSnapshotSiteRoots(buildVariantSurface)
	defer SetSnapshotSiteRoots()
	shared, err := NewStartupBlob(blob)
	if err != nil {
		t.Fatal(err)
	}
	// Two isolates over the one blob.
	for round := 0; round < 2; round++ {
		iso, err := NewIsolateFromStartupBlob(shared, IsolateOptions{MaxOldSpaceBytes: 256 << 20})
		if err != nil {
			t.Fatal(err)
		}
		var ctxs []*Context
		for i, v := range []struct {
			who, greeting string
			extra         bool
		}{{"page", "hello", false}, {"frame", "salut", true}} {
			table := NewCallbackTable()
			m := marks[i]
			if err := iso.BeginReplayFrom(table, rec, m.from, m.to, m.first); err != nil {
				t.Fatal(err)
			}
			buildVariantSurface(iso, v.who, v.greeting, v.extra)
			if err := iso.EndReplay(); err != nil {
				t.Fatalf("replay %s: %v", v.who, err)
			}
			ctx, err := NewContextFromSnapshotAt(iso, i, 0)
			if err != nil {
				t.Fatal(err)
			}
			ctx.SetCallbackTable(table)
			ctxs = append(ctxs, ctx)
		}
		got0, err := ctxs[0].RunScript(`[boot, who(), typeof extra, bag.owner, callable()].join('|')`, "a.js")
		if err != nil {
			t.Fatal(err)
		}
		if want := "hello!|page|undefined|page|called:page"; got0.String() != want {
			t.Errorf("page: %q, want %q", got0.String(), want)
		}
		got1, err := ctxs[1].RunScript(`[boot, who(), extra(), bag.owner, callable()].join('|')`, "b.js")
		if err != nil {
			t.Fatal(err)
		}
		if want := "salut!|frame|extra:frame|frame|called:frame"; got1.String() != want {
			t.Errorf("frame: %q, want %q", got1.String(), want)
		}
		// Reached from the other realm, an interceptor and a callable answer
		// for the realm that made the object, as the realm's own closure
		// would.
		if err := ctxs[0].Global().Set("other", mustGet(t, ctxs[1], "bag")); err != nil {
			t.Fatal(err)
		}
		if err := ctxs[0].Global().Set("otherCall", mustGet(t, ctxs[1], "callable")); err != nil {
			t.Fatal(err)
		}
		ctxs[1].SetSecurityToken(ctxs[0].SecurityToken())
		cross, err := ctxs[0].RunScript(`other.owner + '|' + Function.prototype.call.call(otherCall, other)`, "c.js")
		if err != nil {
			t.Fatal(err)
		}
		if want := "frame|called:frame"; cross.String() != want {
			t.Errorf("cross-realm: %q, want %q", cross.String(), want)
		}
		for _, c := range ctxs {
			c.Close()
		}
		iso.Dispose()
	}
}

func mustGet(t *testing.T, ctx *Context, name string) *Value {
	t.Helper()
	v, err := ctx.Global().Get(name)
	if err != nil {
		t.Fatal(err)
	}
	return v
}

// A replay whose template VALUES differ from the recording's fails, even
// though it makes the same templates and callbacks at the same sites.
func TestSnapshotReplayOfAnotherValueFails(t *testing.T) {
	blob, rec, marks := recordVariants(t)
	SetSnapshotSiteRoots(buildVariantSurface)
	defer SetSnapshotSiteRoots()
	shared, err := NewStartupBlob(blob)
	if err != nil {
		t.Fatal(err)
	}
	iso, err := NewIsolateFromStartupBlob(shared, IsolateOptions{})
	if err != nil {
		t.Fatal(err)
	}
	defer iso.Dispose()
	m := marks[0]
	if err := iso.BeginReplayFrom(NewCallbackTable(), rec, m.from, m.to, m.first); err != nil {
		t.Fatal(err)
	}
	buildVariantSurface(iso, "page", "bonjour", false)
	err = iso.EndReplay()
	if err == nil || !strings.Contains(err.Error(), "bonjour") {
		t.Fatalf("a replay with another value: %v", err)
	}
	// And one that builds the other variant's shape against this stretch.
	if err := iso.BeginReplayFrom(NewCallbackTable(), rec, m.from, m.to, m.first); err != nil {
		t.Fatal(err)
	}
	buildVariantSurface(iso, "page", "hello", true)
	if err := iso.EndReplay(); err == nil {
		t.Fatal("a replay with another shape succeeded")
	}
}

// A change asked of a snapshot's template outside a replay is dropped, and
// counted.
func TestSnapshotTemplateWritesOutsideAReplayAreCounted(t *testing.T) {
	blob, rec, marks := recordVariants(t)
	SetSnapshotSiteRoots(buildVariantSurface)
	defer SetSnapshotSiteRoots()
	shared, _ := NewStartupBlob(blob)
	iso, err := NewIsolateFromStartupBlob(shared, IsolateOptions{})
	if err != nil {
		t.Fatal(err)
	}
	defer iso.Dispose()
	m := marks[0]
	_ = iso.BeginReplayFrom(NewCallbackTable(), rec, m.from, m.to, m.first)
	global := buildVariantSurface(iso, "page", "hello", false)
	if err := iso.EndReplay(); err != nil {
		t.Fatal(err)
	}
	before := ReplayedTemplateWrites()
	_ = global.Set("late", "x")
	if got := ReplayedTemplateWrites() - before; got != 1 {
		t.Errorf("writes counted: %d, want 1", got)
	}
}

// A creator made on one thread and cut on another leaves neither thread
// naming the freed isolate as its current one: isolates used on either
// afterwards enter and exit cleanly (Isolate::Exit crashed, 2026-10-28).
func TestSnapshotCreatorLeavesNoThreadInsideIt(t *testing.T) {
	made := make(chan *SnapshotCreator)
	cut := make(chan struct{})
	use := func() {
		iso := NewIsolate()
		ctx := NewContext(iso)
		if v, err := ctx.RunScript("6 * 7", "x.js"); err != nil || v.Int32() != 42 {
			t.Errorf("an isolate after the creator: %v %v", v, err)
		}
		ctx.Close()
		iso.Dispose()
	}
	go func() {
		runtime.LockOSThread()
		defer runtime.UnlockOSThread()
		c := NewSnapshotCreator()
		ctx := NewContext(c.Isolate())
		_, _ = ctx.RunScript("globalThis.x = 1", "boot.js")
		made <- c
		<-cut
		for i := 0; i < 20; i++ {
			use()
		}
		cut <- struct{}{}
	}()
	c := <-made
	done := make(chan struct{})
	go func() {
		runtime.LockOSThread()
		defer runtime.UnlockOSThread()
		ctxs := contextsOf(c.Isolate())
		if _, err := c.CreateBlob(ctxs[0], c.Isolate().EndRecording()); err != nil {
			t.Error(err)
		}
		for i := 0; i < 20; i++ {
			use()
		}
		close(done)
	}()
	<-done
	cut <- struct{}{}
	<-cut
}

// A guard keeps a table entry from being called, and the call answers
// undefined.
func TestSnapshotTableGuardRefusesACall(t *testing.T) {
	creator := NewSnapshotCreator()
	iso := creator.Isolate()
	table := NewCallbackTable()
	iso.BeginRecording(table)
	global := NewObjectTemplate(iso)
	ran := 0
	_ = global.Set("allowed", NewFunctionTemplate(iso, func(info *FunctionCallbackInfo) *Value {
		ran++
		return nil
	}))
	_ = global.Set("refused", NewFunctionTemplate(iso, func(info *FunctionCallbackInfo) *Value {
		ran += 100
		v, _ := NewValue(iso, "ran")
		return v
	}))
	var asked []string
	table.SetGuard(func(k int) bool {
		name := iso.RecordingCallbackName(k)
		asked = append(asked, name)
		return name == "allowed"
	})
	ctx := NewContext(iso, global)
	v, err := ctx.RunScript(`allowed(); typeof refused()`, "guard.js")
	if err != nil {
		t.Fatal(err)
	}
	if v.String() != "undefined" || ran != 1 {
		t.Errorf("refused() answered %q, callbacks ran %d (want undefined, 1)", v.String(), ran)
	}
	if strings.Join(asked, ",") != "allowed,refused" {
		t.Errorf("the guard was asked about %v", asked)
	}
	rec := iso.EndRecording()
	if _, err := creator.CreateBlob(ctx, rec); err != nil {
		t.Fatal(err)
	}
}

// A freed blob makes no more isolates; one made before the free was disposed
// first, as Free asks.
func TestSnapshotFreedBlobMakesNoIsolate(t *testing.T) {
	blob, _, _ := recordVariants(t)
	shared, err := NewStartupBlob(blob)
	if err != nil {
		t.Fatal(err)
	}
	iso, err := NewIsolateFromStartupBlob(shared, IsolateOptions{})
	if err != nil {
		t.Fatal(err)
	}
	iso.Dispose()
	shared.Free()
	shared.Free()
	if iso, err := NewIsolateFromStartupBlob(shared, IsolateOptions{}); err == nil {
		iso.Dispose()
		t.Fatal("a freed blob made an isolate")
	}
}

// buildPairSurface sets two callbacks, each through one wrapper, which a
// replay can only tell apart by what they wrap.
func buildPairSurface(iso *Isolate, first, second FunctionCallback, named bool) *ObjectTemplate {
	wrap := func(fn FunctionCallback) *FunctionTemplate {
		if named {
			iso.CallbackWraps(fn)
		}
		return NewFunctionTemplate(iso, func(info *FunctionCallbackInfo) *Value { return fn(info) })
	}
	global := NewObjectTemplate(iso)
	_ = global.Set("first", wrap(first))
	_ = global.Set("second", wrap(second))
	return global
}

// The second replay of a stretch in a process is checked the quick way: by
// each callback's code instead of its call stack. It must bind the same
// closures, refuse another function, another value and another shape, and
// after a refusal leave the next attempt to the full check.
func TestSnapshotSecondReplayIsQuickAndStillChecked(t *testing.T) {
	SetSnapshotSiteRoots(buildPairSurface)
	defer SetSnapshotSiteRoots()
	answer := func(s string) FunctionCallback {
		return func(info *FunctionCallbackInfo) *Value {
			v, _ := NewValue(info.Context().Isolate(), s)
			return v
		}
	}
	other := func(info *FunctionCallbackInfo) *Value { return nil }

	creator := NewSnapshotCreator()
	ciso := creator.Isolate()
	ciso.BeginRecording(NewCallbackTable())
	ctx := NewContext(ciso, buildPairSurface(ciso, answer("a"), answer("b"), true))
	rec := ciso.EndRecording()
	blob, err := creator.CreateBlobContexts([]*Context{ctx}, rec)
	if err != nil {
		t.Fatal(err)
	}
	shared, err := NewStartupBlob(blob)
	if err != nil {
		t.Fatal(err)
	}
	iso, err := NewIsolateFromStartupBlob(shared, IsolateOptions{})
	if err != nil {
		t.Fatal(err)
	}
	defer iso.Dispose()
	n := len(rec.events)
	replay := func(build func()) (*CallbackTable, bool, error) {
		table := NewCallbackTable()
		if err := iso.BeginReplayFrom(table, rec, 0, n, 0); err != nil {
			t.Fatal(err)
		}
		quick := iso.log.isQuick
		build()
		return table, quick, iso.EndReplay()
	}
	good := func(a, b string) func() {
		return func() { buildPairSurface(iso, answer(a), answer(b), true) }
	}
	if _, quick, err := replay(good("1", "2")); err != nil || quick {
		t.Fatalf("the first replay: quick %v, %v", quick, err)
	}
	for _, pair := range [][2]string{{"3", "4"}, {"5", "6"}} {
		table, quick, err := replay(good(pair[0], pair[1]))
		if err != nil || !quick {
			t.Fatalf("a later replay: quick %v, %v", quick, err)
		}
		ctx, err := NewContextFromSnapshotAt(iso, 0, 0)
		if err != nil {
			t.Fatal(err)
		}
		ctx.SetCallbackTable(table)
		got, err := ctx.RunScript("first() + second()", "t.js")
		if err != nil || got.String() != pair[0]+pair[1] {
			t.Errorf("the quick replay's closures answered %v (%v), want %s", got, err, pair[0]+pair[1])
		}
		ctx.Close()
	}
	for name, build := range map[string]func(){
		"another function": func() { buildPairSurface(iso, answer("a"), other, true) },
		"another value":    func() { buildPairSurface(iso, answer("a"), answer("b"), true).Set("third", "x") },
		"a short one":      func() { NewObjectTemplate(iso) },
	} {
		if _, quick, err := replay(build); !quick || !errors.Is(err, ErrQuickReplay) {
			t.Errorf("%s: quick %v, %v", name, quick, err)
		}
		if _, quick, err := replay(good("a", "b")); quick || err != nil {
			t.Errorf("after %s, the next replay: quick %v, %v", name, quick, err)
		}
	}
}
