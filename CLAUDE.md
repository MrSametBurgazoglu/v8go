# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this is

`v8go` is a CGo binding that lets Go programs execute JavaScript via the V8 engine. The Go module path is `github.com/MrSametBurgazoglu/v8go`. The V8 static library is not in git: each `deps/{os}_{arch}/` holds only `vendor.go` until the archive is fetched or built (see "V8 dependency & upgrades").

Windows consumers must build with clang (`CC=clang.exe CXX=clang++.exe`) because V8's Windows binary is MSVC-ABI (clang-cl). MinGW-GCC is not supported.

## Build, test, format

- `go test ./...` — run the full test suite. Set `CGO_CXXFLAGS="-Werror"` when touching C/C++.
- `go test -run TestName` — run a single test. Note that because cgo compiles `v8go.cc` first, each `go test` invocation takes ~30s of C++ compilation even for one test.
- `go generate` — runs `clang-format -i -style=Chromium v8go.h v8go.cc`. Any changes to the C/C++ sources MUST be formatted with the "Chromium" style (`brew install clang-format` or distro equivalent).
- `go test -c --tags leakcheck && ./v8go.test` — leak-check tests locally via LLVM's LeakSanitizer. Use clang (`CC=clang-12 CXX=clang++-12 …`) for usable backtraces. See `leakcheck.go` and README "Local leak checking" for the macOS variant.
- `deps/build.py --debug` — rebuild V8 locally with debug info + DCHECKs enabled. Only needed when diagnosing a V8/v8go crash.
- `deps/rebuild-libv8.sh` — rebuild the release `libv8.a` from source, out of tree, under a memory cap, and install it. Temporal is on by default. About 40 minutes on 3 jobs. See `deps/BUILDING-LIBV8.md`.

Minimum Go version: 1.17 (required for SharedArrayBuffer support).

### Windows toolchain

- **Building V8**: `deps/build.py` selects V8's clang-cl path automatically on Windows (`is_clang=true`, `target_os="win"`). It defaults `DEPOT_TOOLS_WIN_TOOLCHAIN` to `0` so depot_tools uses the local VS Build Tools rather than the Google-internal toolchain. Produces `deps/windows_{x86_64,arm64}/libv8.lib`.
- **Building v8go (cgo)**: Windows consumers must set `CC=clang.exe CXX=clang++.exe` (LLVM installation) so the cgo-compiled objects match V8's MSVC ABI. MinGW-GCC will not link against V8's `libv8.lib`.

## Architecture

The binding is a **three-layer sandwich**:

1. **Go API** (`*.go`, excluding `v8go.cc/h`) — the idiomatic surface: `Isolate`, `Context`, `Value`, `Object`, `Function`, `FunctionTemplate`, `ObjectTemplate`, `Promise`, `CPUProfiler`, `UnboundScript`. Errors surface as `*JSError` (see `errors.go`).
2. **C ABI shim** (`v8go.h`) — a flat `extern "C"` interface. `RtnValue`/`RtnError`/`RtnString` structs carry both a value and a possible exception across the boundary, since CGo can't see C++ exceptions. Opaque `m_ctx`/`m_value`/`m_template`/`m_unboundScript` structs are typedef'd to pointers for both the C-side (forward decls) and C++-side (real types) — see the `__cplusplus` branches.
3. **C++ bridge** (`v8go.cc`) — the only file that includes V8 headers. Translates between the C ABI and the V8 C++ API, owns HandleScopes, converts V8 exceptions into `RtnError`, and dispatches callbacks back into Go via the exported functions below.

### Go ↔ V8 callback dispatch

CGo can't pass Go function pointers to C. Callbacks are registered by integer ref and looked up on dispatch:

- `context.go` maintains `ctxRegistry` (ref int → `*Context`), exports `goContext(ref)`. Each `Context` gets a monotonically increasing `ref` passed to `NewContext` on the C side.
- `isolate.go` registers `FunctionCallback`s per isolate (`iso.registerCallback` → cbref int). `function_template.go` exports `goFunctionCallback(ctxref, cbref, thisAndArgs, argsCount, thisField0)`, which re-hydrates `Context`, `*Object` (receiver), and `[]*Value` args from the pointer array. The `thisAndArgs` combined pointer is a workaround for a Windows `ERROR_COMMITMENT_LIMIT`. Don't split it until the split form has been re-tested on Windows.
- Similarly, `promise.go` has promise-then/catch callback refs; `context_test.go` has more examples of callback usage.

### Memory & lifetime model

Important — getting this wrong causes use-after-free or leaks:

- `Isolate.Dispose()` frees the V8 isolate; any `Value` or `Context` from it becomes invalid.
- `Context.Close()` deregisters from `ctxRegistry` and frees the V8 context.
- `Value.Release()` is **manual** (added in v0.8.0). Release is required in long-running contexts to prevent accumulating persistent handles; short-lived scripts can rely on isolate disposal. `FunctionCallbackInfo.Release()` releases all arg values and `this`.
- `runtime.SetFinalizer` is used on `*template` (see `childTemplate` in `function_template.go`, and `template.go`) so V8 template data is released if the user doesn't. `runtime.KeepAlive` is sprinkled liberally to hold Go objects alive across CGo calls — preserve these when refactoring.
- `CompilerCachedData` is a serializable code cache produced via `UnboundScript.CreateCodeCache()`; feeding it back into `CompileUnboundScript` via `CompileOptions{CachedData: …}` skips recompilation. `Rejected` is set on the `CachedData` if V8 refused it.

### CGo build configuration (`cgo.go`)

`cgo.go` and `cgo_sandbox.go` are the source of truth for build flags: `-std=c++20 -DV8_COMPRESS_POINTERS -DV8_31BIT_SMIS_ON_64BIT_ARCH`, plus per-platform link flags from `deps/{os}_{arch}/`. V8's sandbox is on: `cgo_sandbox.go` adds `-DV8_ENABLE_SANDBOX -DV8_COMPRESS_POINTERS_IN_SHARED_CAGE`, and the `v8nosandbox` tag drops them for an archive built with `--no-sandbox`. Archive and bindings must match, or `V8::Initialize` stops the process. On Linux, additional CXXFLAGS route through libc++: `-stdlib=libc++ -I${SRCDIR}/deps/include_libcxx -I${SRCDIR}/deps/include_libcxxabi` plus `-D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE` to match V8's internal build. On Linux/macOS it links `libv8.a` (`-lv8 -pthread`); on Windows it links `libv8.lib` plus the static MSVC runtime libraries, `dbghelp`, `winmm`, `shlwapi`, `advapi32`. The `_ "github.com/MrSametBurgazoglu/v8go/deps/..."` blank imports exist **only** to force `go mod vendor` to include those directories — don't remove them.

### V8 build trade-offs

The build.py GN arg choices balance V8's defaults against the ABI reality of the cgo embedder:

- `use_custom_libcxx=true` (`false` on macOS, which uses the system libc++): V8 14.x source (e.g. `src/bigint/bigint.h`) depends on transitive `<memory>` includes that libstdc++ doesn't provide. Using V8's bundled libc++ is necessary. libc++ is statically merged into `libv8.a` via `ar -M` after the monolith is produced, so consumers don't need a system libc++ install at link time.
- `v8_enable_sandbox=true` (`--no-sandbox` turns it off): on, as in Chromium. It needs pointer compression, and the archive gets `-v8go-sbx` in V8's version string so that snapshots and code caches written without the sandbox are never read with it.
- `v8_enable_temporal_support=true` (since 2026-10-06; `--no-temporal` turns it off): V8's `Temporal` is Rust (`temporal_rs` and the ICU4X crates), emitted as `.rlib`s that Chromium links at the final link. `build.py`'s `rust_rlibs()` merges those rlibs and the Rust std the build compiled into `libv8.a`, which doubles it to about 280 MB. The upstream release archive is built without Temporal, so `scripts/fetch-libv8.go` silently removes it. See `deps/BUILDING-LIBV8.md`, and rebuild with `deps/rebuild-libv8.sh`.
- `use_sysroot=false`: Chromium's `debian_bullseye_amd64-sysroot` ships a libstdc++ too old for C++20 `std::bit_cast`, which V8 14.x's `base/macros.h` uses. Host headers work everywhere we build.
- CREL relocations stripped via `apply_local_patches()` in `deps/build.py`: V8 14.x with `use_lld=true` (required for the Rust-host build) emits `-Wa,--crel,--allow-experimental-crel`. Binutils GNU `ld` (which cgo's g++/clang++ drivers delegate to by default) can't read CREL yet. The patch removes that one cflag line from V8's `build/config/compiler/BUILD.gn` during build and reverts before the next `gclient sync` so the tree stays clean.

## V8 dependency & upgrades

Current V8: see `deps/v8_version`. V8 mandates C++20 and builds with clang on every platform — on Windows that means clang-cl driven by `is_clang=true, target_os="win"` in `deps/build.py`. Submodules `deps/v8` and `deps/depot_tools` are only needed when rebuilding V8 (`git submodule update --init --recursive`).

**At every V8 upgrade, check `CodeWaiting` (`v8go.cc`) by hand.** It relies on V8's internal `StackGuard`, whose flag numbers are copied into `v8go.cc`; renumbered flags still build. README "What to check by hand: `CodeWaiting`" has the steps.

This repository has no CI workflows. V8 builds are done locally: see `deps/BUILDING-LIBV8.md`.

## Conventions specific to this project

- C/C++ files use **Chromium** style via `clang-format`, invoked through `go generate`. Go uses standard `go fmt`.
- Error-returning functions in v8go surface JS errors as `*JSError` (with `Message`, `Location`, `StackTrace`). `%+v` formatting on a `JSError` prints the full stack trace — this is the documented API, preserve it.
- `NewValue(iso, v)` accepts a fixed set of Go primitive types (string, int32/uint32, int64/uint64, bool, float64, `*big.Int`). Other types must go through templates or JSON.
- `Context.Global()` returns the **global proxy**, not the global object itself — V8 security model requires this. Don't change its prototype.
- When adding a new V8 type check (e.g. `Value.IsX()`), the pattern is: declare `ValueIsX` in `v8go.h`, implement in `v8go.cc` as a one-liner calling `Is...()`, add a Go wrapper in `value.go`. See existing `IsSharedArrayBuffer` / `IsProxy` etc. for reference.
