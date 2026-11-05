package v8go_test

import (
	"testing"

	v8 "github.com/MrSametBurgazoglu/v8go"
)

// import() hands its attributes to the embedder, evaluates the key the
// embedder answers with, and rejects with the error class it names.
func TestDynamicImportResolverSeesAttributes(t *testing.T) {
	iso := v8.NewIsolate()
	defer iso.Dispose()
	ctx := v8.NewContext(iso)
	defer ctx.Close()

	var seen []v8.DynamicImport
	ctx.RegisterModule("data.json#json", `export default {"a": 1};`)
	ctx.RegisterModule("plain.js", `export const x = 42;`)
	ctx.SetDynamicImportResolver(func(req v8.DynamicImport) (string, *v8.DynamicImportFailure) {
		seen = append(seen, req)
		switch {
		case req.Specifier == "data.json" && req.Attributes["type"] == "json":
			return "data.json#json", nil
		case req.Specifier == "data.json":
			return "", &v8.DynamicImportFailure{Kind: v8.DynamicImportTypeError, Message: "not JavaScript"}
		case req.Attributes["type"] == "bogus":
			return "", &v8.DynamicImportFailure{Kind: v8.DynamicImportTypeError, Message: "unknown type"}
		case req.Specifier == "missing.js":
			return "missing.js", nil
		}
		return "", nil
	})

	if _, err := ctx.RunScript(`
		globalThis.out = [];
		const record = (p) => p.then(v => out.push('ok:' + JSON.stringify(v.default ?? v.x)),
		                             e => out.push(e.constructor.name + ':' + e.message));
		record(import('data.json', {with: {type: 'json'}}));
		record(import('data.json'));
		record(import('plain.js'));
		record(import('plain.js', {with: {type: 'bogus'}}));
		record(import('missing.js'));
	`, "main.js"); err != nil {
		t.Fatal(err)
	}
	iso.PerformMicrotaskCheckpoint()
	got, err := ctx.RunScript(`out.join('|')`, "read.js")
	if err != nil {
		t.Fatal(err)
	}
	want := `ok:{"a":1}|TypeError:not JavaScript|ok:42|TypeError:unknown type|` +
		`TypeError:Failed to fetch dynamically imported module: missing.js`
	if got.String() != want {
		t.Errorf("import() results\n got %s\nwant %s", got.String(), want)
	}
	if len(seen) != 5 || seen[0].Attributes["type"] != "json" || seen[0].Referrer != "main.js" ||
		len(seen[1].Attributes) != 0 {
		t.Errorf("resolver saw %+v", seen)
	}
}

// A registry module that does not compile is a module script with a parse
// error: every import() of it rejects with the same SyntaxError object, and
// registering new source under the key retires it.
func TestDynamicImportRethrowsTheSameParseError(t *testing.T) {
	iso := v8.NewIsolate()
	defer iso.Dispose()
	ctx := v8.NewContext(iso)
	defer ctx.Close()

	ctx.RegisterModule("bad.js", `export const = ;`)
	if _, err := ctx.RunScript(`
		globalThis.errors = [];
		const keep = (p) => p.then(() => errors.push('ok'), e => errors.push(e));
		keep(import('bad.js'));
		keep(import('bad.js'));
	`, "main.js"); err != nil {
		t.Fatal(err)
	}
	iso.PerformMicrotaskCheckpoint()
	got, err := ctx.RunScript(`errors.length + ':' + (errors[0] instanceof SyntaxError) + ':' + (errors[0] === errors[1])`, "read.js")
	if err != nil {
		t.Fatal(err)
	}
	if got.String() != "2:true:true" {
		t.Errorf("two imports of a module that does not parse: %s, want 2:true:true", got.String())
	}

	ctx.RegisterModule("bad.js", `export const fixed = 1;`)
	if _, err := ctx.RunScript(`import('bad.js').then(m => globalThis.fixed = m.fixed, e => globalThis.fixed = String(e))`, "again.js"); err != nil {
		t.Fatal(err)
	}
	iso.PerformMicrotaskCheckpoint()
	if fixed, _ := ctx.RunScript(`String(globalThis.fixed)`, "read2.js"); fixed.String() != "1" {
		t.Errorf("re-registered module: %s, want 1", fixed.String())
	}
}

// A module that throws rejects import() and nothing else: its evaluation
// promise is not a second, unhandled rejection.
func TestDynamicImportEvaluationErrorIsHandledOnce(t *testing.T) {
	iso := v8.NewIsolate()
	defer iso.Dispose()
	ctx := v8.NewContext(iso)
	defer ctx.Close()

	unhandled := 0
	iso.SetPromiseRejectHandler(func(msg v8.PromiseRejectMessage) {
		switch msg.Event {
		case v8.PromiseRejectWithNoHandler:
			unhandled++
		case v8.PromiseHandlerAddedAfterReject:
			unhandled--
		}
	})
	ctx.RegisterModule("throws.js", `throw new Error("boom");`)
	if _, err := ctx.RunScript(`import('throws.js').catch(e => globalThis.caught = e.message)`, "main.js"); err != nil {
		t.Fatal(err)
	}
	iso.PerformMicrotaskCheckpoint()
	caught, _ := ctx.RunScript(`String(globalThis.caught)`, "read.js")
	if caught.String() != "boom" || unhandled != 0 {
		t.Errorf("caught %s with %d unhandled rejections, want boom and 0", caught.String(), unhandled)
	}
}

// A resolver may leave an import() pending and settle it from a later task:
// nothing the page queued is held back meanwhile, and the promise settles with
// what it is finally told.
func TestDynamicImportSettlesLater(t *testing.T) {
	iso := v8.NewIsolate()
	defer iso.Dispose()
	ctx := v8.NewContext(iso)
	defer ctx.Close()
	var tickets []int64
	ctx.SetDynamicImportResolver(func(req v8.DynamicImport) (string, *v8.DynamicImportFailure) {
		ticket := int64(len(tickets) + 1)
		tickets = append(tickets, ticket)
		return "", &v8.DynamicImportFailure{Pending: &v8.DynamicImportPending{Ticket: ticket}}
	})
	ctx.RegisterModule("mod", "export const a = 7;")
	if _, err := ctx.RunScript(`
		globalThis.seen = 'pending';
		import('mod').then(m => { seen = 'value ' + m.a; });
		import('other').catch(e => { globalThis.failed = e.name + ' ' + e.message; });
	`, "t.js"); err != nil {
		t.Fatal(err)
	}
	ctx.PerformMicrotaskCheckpoint()
	if got, _ := ctx.RunScript(`seen`, "r.js"); got.String() != "pending" {
		t.Fatalf("settled before it was told: %s", got)
	}
	if len(tickets) != 2 {
		t.Fatalf("tickets %v", tickets)
	}
	ctx.ResumeDynamicImport(tickets[0], "mod", nil)
	ctx.ResumeDynamicImport(tickets[1], "", &v8.DynamicImportFailure{Kind: v8.DynamicImportTypeError, Message: "no"})
	// A second answer to a settled ticket does nothing.
	ctx.ResumeDynamicImport(tickets[1], "mod", nil)
	ctx.PerformMicrotaskCheckpoint()
	if got, _ := ctx.RunScript(`seen`, "r.js"); got.String() != "value 7" {
		t.Errorf("seen = %s", got)
	}
	if got, _ := ctx.RunScript(`failed`, "r.js"); got.String() != "TypeError no" {
		t.Errorf("failed = %s", got)
	}
}
