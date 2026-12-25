package v8go

import (
	"testing"
	"unsafe"
)

// The frame of a call of one argument or none stays in a smaller size class.
func TestAShortCallsFrameIsHalfAnOthers(t *testing.T) {
	short, whole := unsafe.Sizeof(shortCallFrame{}), unsafe.Sizeof(callFrame{})
	t.Log(short, whole)
	if short > 192 || short >= whole {
		t.Errorf("a short call's frame is %d bytes, another's %d", short, whole)
	}
}

// Arguments past what a frame holds, exactly at each frame's room, and none.
func TestCallbackArgumentsOfEveryCount(t *testing.T) {
	iso := NewIsolate()
	defer iso.Dispose()
	global := NewObjectTemplate(iso)
	kept := map[int][]*Value{}
	if err := global.Set("count", NewFunctionTemplate(iso, func(info *FunctionCallbackInfo) *Value {
		kept[len(info.Args())] = info.Args()
		val, _ := NewValue(iso, int32(len(info.Args())))
		return val
	})); err != nil {
		t.Fatal(err)
	}
	ctx := NewContext(iso, global)
	defer ctx.Close()
	for _, call := range []struct {
		script string
		n      int
	}{{"count()", 0}, {"count('a0')", 1}, {"count('a0','a1')", 2}, {"count('a0','a1','a2','a3')", 4}, {"count('a0','a1','a2','a3','a4')", 5}} {
		val, err := ctx.RunScript(call.script, "count.js")
		if err != nil || val.Int32() != int32(call.n) {
			t.Fatalf("%s: %v %v", call.script, val, err)
		}
	}
	for n, args := range kept {
		for i, arg := range args {
			if want := "a" + string(rune('0'+i)); arg.String() != want {
				t.Errorf("argument %d of %d reads %q after the call", i, n, arg.String())
			}
		}
	}
}
