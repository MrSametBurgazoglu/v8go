package v8go_test

import (
	"strings"
	"testing"

	v8 "github.com/MrSametBurgazoglu/v8go"
)

// builtinRegistrySource files a few kinds of function on globalThis.__builtins.
const builtinRegistrySource = `(function () {
	const registry = {};
	registry.plain = function plain(a, b) { return a + b; };
	registry.getter = Object.getOwnPropertyDescriptor({ get value() { return 1; } }, 'value').get;
	registry.arrow = () => 1;
	registry.method = ({ m() { return 2; } }).m;
	registry.make = function () { return function inner() { return 3; }; };
	registry.Klass = class Klass { constructor() { this.k = 1; } };
	registry.throwThrough = function throwThrough(cb) { return cb(); };
	registry.lazyNeverRun = function lazyNeverRun(x) { return x * 2; };
	globalThis.__builtins = registry;
})();`

// builtinProbes are what a page asks of the functions, and what a built-in
// answers.
var builtinProbes = map[string]string{
	`Function.prototype.toString.call(__builtins.plain)`:  "function plain() { [native code] }",
	`Function.prototype.toString.call(__builtins.getter)`: "function get value() { [native code] }",
	`Function.prototype.toString.call(__builtins.arrow)`:  "function () { [native code] }",
	`Function.prototype.toString.call(__builtins.method)`: "function m() { [native code] }",
	`Function.prototype.toString.call(__builtins.make())`: "function inner() { [native code] }",
	`Function.prototype.toString.call(__builtins.Klass)`:  "function Klass() { [native code] }",
	`String(__builtins.lazyNeverRun)`:                     "function lazyNeverRun() { [native code] }",
	`__builtins.plain(2, 3) + __builtins.lazyNeverRun(4)`: "13",
	`new __builtins.Klass().k`:                            "1",
	`String(function userFn() { return 1; })`:             "function userFn() { return 1; }",
	// A frame of the built-in code does not show in a page's stack.
	`(function pageFn() { try { __builtins.throwThrough(function cb() { throw new Error('x'); }); } catch (e) { return /throwThrough/.test(e.stack) + ':' + /cb/.test(e.stack) + ':' + /pageFn/.test(e.stack); } })()`:                                                                                                                               "false:true:true",
	`(function () { let frames; const o = Error.prepareStackTrace; Error.prepareStackTrace = (e, s) => s; try { __builtins.throwThrough(function cb() { frames = new Error().stack.map(f => String(f.getFunctionName())); }); } finally { Error.prepareStackTrace = o; } return frames.includes('throwThrough') + ':' + frames.includes('cb'); })()`: "false:true",
	`(function () { const o = {}; __builtins.throwThrough(function cb() { Error.captureStackTrace(o); }); return /throwThrough/.test(o.stack); })()`:                                                                                                                                                                                                 "false",
}

func checkBuiltinProbes(t *testing.T, who string, ctx *v8.Context) {
	t.Helper()
	for expr, want := range builtinProbes {
		got, err := ctx.RunScript(expr, "probe.js")
		if err != nil {
			t.Errorf("%s: %s: %v", who, expr, err)
			continue
		}
		if got.String() != want {
			t.Errorf("%s: %s = %q, want %q", who, expr, got.String(), want)
		}
	}
}

// A built-in script's functions answer as built-ins, in every context it
// runs in.
func TestBuiltinScriptFunctionsAreNative(t *testing.T) {
	iso := v8.NewIsolate()
	defer iso.Dispose()
	script, err := iso.CompileBuiltinScript(builtinRegistrySource)
	if err != nil {
		t.Fatal(err)
	}
	for _, who := range []string{"first", "second"} {
		ctx := v8.NewContext(iso)
		if _, err := script.Run(ctx); err != nil {
			t.Fatal(err)
		}
		checkBuiltinProbes(t, who, ctx)
		// It is a script, with an id, as realm release needs.
		v, _ := ctx.RunScript(`__builtins.plain`, "id.js")
		fn, _ := v.AsFunction()
		if fn.ScriptID() == 0 {
			t.Errorf("%s: a built-in script's function has no script id", who)
		}
		ctx.Close()
	}
	// A syntax error is an error, not a crash.
	if _, err := iso.CompileBuiltinScript(`(function ( {`); err == nil || !strings.Contains(err.Error(), "SyntaxError") {
		t.Errorf("a script that does not parse compiled: %v", err)
	}
}

// A startup snapshot keeps a built-in script as a built-in: a context
// restored from the blob answers the probes as the creator's did, without
// compiling anything.
func TestBuiltinScriptSurvivesTheSnapshot(t *testing.T) {
	creator := v8.NewSnapshotCreator()
	iso := creator.Isolate()
	table := v8.NewCallbackTable()
	iso.BeginRecording(table)
	global := builtinGlobal(iso)
	rec := iso.EndRecording()
	ctx := v8.NewContext(iso, global)
	ctx.SetCallbackTable(table)
	script, err := iso.CompileBuiltinScript(builtinRegistrySource)
	if err != nil {
		t.Fatal(err)
	}
	if out, err := script.Run(ctx); err != nil {
		t.Fatal(err)
	} else {
		out.Release()
	}
	blob, err := creator.CreateBlob(ctx, rec)
	if err != nil {
		t.Fatal(err)
	}
	iso2, err := v8.NewIsolateFromSnapshot(blob)
	if err != nil {
		t.Fatal(err)
	}
	defer iso2.Dispose()
	for _, who := range []string{"page", "frame"} {
		table := v8.NewCallbackTable()
		if err := iso2.BeginReplay(table, rec.Sites); err != nil {
			t.Fatal(err)
		}
		builtinGlobal(iso2)
		if err := iso2.EndReplay(); err != nil {
			t.Fatal(err)
		}
		c, err := v8.NewContextFromSnapshot(iso2, 0)
		if err != nil {
			t.Fatal(err)
		}
		c.SetCallbackTable(table)
		checkBuiltinProbes(t, who, c)
		c.Close()
	}
}

// builtinGlobal is the recorded construction and its replay: one call site.
func builtinGlobal(iso *v8.Isolate) *v8.ObjectTemplate { return v8.NewObjectTemplate(iso) }

// A code cache cut from a built-in script carries the script's kind: a
// consumer compiling with it gets built-ins too.
func TestBuiltinScriptCodeCache(t *testing.T) {
	iso := v8.NewIsolate()
	script, err := iso.CompileBuiltinScript(builtinRegistrySource)
	if err != nil {
		t.Fatal(err)
	}
	cache := script.CreateCodeCache()
	iso.Dispose()
	if cache == nil || len(cache.Bytes) == 0 {
		t.Fatal("no code cache")
	}
	iso2 := v8.NewIsolate()
	defer iso2.Dispose()
	opts := v8.CompileOptions{CachedData: &v8.CompilerCachedData{Bytes: cache.Bytes}}
	consumed, err := iso2.CompileUnboundScript(builtinRegistrySource, "gezgin-builtin", opts)
	if err != nil {
		t.Fatal(err)
	}
	t.Logf("rejected: %v", opts.CachedData.Rejected)
	ctx := v8.NewContext(iso2)
	defer ctx.Close()
	if _, err := consumed.Run(ctx); err != nil {
		t.Fatal(err)
	}
	checkBuiltinProbes(t, "consumed", ctx)
}

// RunBuiltinScript runs a text as built-in code, in the context given.
func TestRunBuiltinScript(t *testing.T) {
	ctx := v8.NewContext()
	defer ctx.Close()
	v, err := ctx.RunBuiltinScript(builtinRegistrySource + "\n__builtins.plain(1, 1)")
	if err != nil || v.String() != "2" {
		t.Fatalf("RunBuiltinScript = %v, %v", v, err)
	}
	checkBuiltinProbes(t, "run", ctx)
	if _, err := ctx.RunBuiltinScript("throw new TypeError('no')"); err == nil || !strings.Contains(err.Error(), "TypeError: no") {
		t.Errorf("a throw: %v", err)
	}
}
