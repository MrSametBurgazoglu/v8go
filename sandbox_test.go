//go:build !v8nosandbox

package v8go_test

import (
	"testing"

	v8 "github.com/MrSametBurgazoglu/v8go"
)

// The archive has the sandbox, it got its whole reservation, and ArrayBuffer
// memory (which must lie inside it) still works through the bounded
// allocator: an ordinary buffer, one past the ceiling as a RangeError.
func TestSandboxIsOnAndHoldsArrayBuffers(t *testing.T) {
	iso := v8.NewIsolate()
	defer iso.Dispose()
	if !v8.SandboxEnabled() {
		t.Fatal("the archive was built without the V8 sandbox")
	}
	if !v8.SandboxSecure() {
		t.Fatal("the V8 sandbox fell back to its insecure configuration")
	}
	ctx := v8.NewContext(iso)
	defer ctx.Close()
	val, err := ctx.RunScript(`const b = new Uint8Array(1<<20); b[5] = 7; b.reduce((a, x) => a + x, 0)`, "ab.js")
	if err != nil || val.Int32() != 7 {
		t.Fatalf("an ArrayBuffer in the sandbox: %v %v", val, err)
	}
	val, err = ctx.RunScript(`try { new ArrayBuffer(2 ** 31); "no" } catch (e) { e.name }`, "big.js")
	if err != nil || val.String() != "RangeError" {
		t.Fatalf("a buffer past the ceiling: %v %v", val, err)
	}
}
