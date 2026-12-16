//go:build !v8nosandbox

package v8go

// The archive is built with the V8 sandbox (deps/build.py), and V8's headers
// lay out handles and internal fields by V8_ENABLE_SANDBOX: the bindings must
// be compiled with the same setting, or V8::Initialize stops the process with
// "Embedder-vs-V8 build configuration mismatch". Build with the v8nosandbox
// tag against an archive made with build.py --no-sandbox.

// #cgo CXXFLAGS: -DV8_ENABLE_SANDBOX -DV8_COMPRESS_POINTERS_IN_SHARED_CAGE
import "C"
