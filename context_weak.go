package v8go

// #include "v8go.h"
import "C"

import "sync/atomic"

// A weak context.
//
// A Context holds its V8 context strongly until Close, so a realm the embedder
// no longer wants but script may still reach -- a navigated-away document's,
// whose objects another realm holds -- either stays for the life of the
// process or is closed under the script that holds it. SetWeak hands the
// decision to V8: the context lives as long as anything reaches it, and the
// process's context handler hears the token once V8 has collected it.
//
// Only the context's own handle goes weak. Every value this Context still
// tracks strongly is a reference too, and one that belongs to the context
// keeps it alive: release them, or make them weak, first. Once collected, the
// context may be passed to Close and nothing else.

// contextCollectedHandler holds a contextCollectedFn.
var contextCollectedHandler atomic.Value

type contextCollectedFn func(int64)

// SetContextCollectedHandler registers the process's handler for collected
// weak contexts. It runs on the isolate's thread, inside the collection, and
// must not call into V8.
func SetContextCollectedHandler(fn func(token int64)) {
	contextCollectedHandler.Store(contextCollectedFn(fn))
}

// SetWeak makes the context weak; token is what its collection reports. Its
// module map goes with it: the modules it holds would keep it.
func (c *Context) SetWeak(token int64) {
	if c == nil || c.ptr == nil {
		return
	}
	C.ContextSetWeak(c.ptr, C.int64_t(token))
}

// ClearWeak makes a weak context strong again, unless it is already collected.
func (c *Context) ClearWeak() {
	if c == nil || c.ptr == nil {
		return
	}
	C.ContextClearWeak(c.ptr)
}

// Collected reports whether V8 has collected this weak context.
func (c *Context) Collected() bool {
	if c == nil || c.ptr == nil {
		return false
	}
	return C.ContextCollected(c.ptr) != 0
}

//export goContextCollectedToken
func goContextCollectedToken(token C.int64_t) {
	if fn, _ := contextCollectedHandler.Load().(contextCollectedFn); fn != nil {
		fn(int64(token))
	}
}

// WeakenValues makes every value this Context tracks that holds an object
// strongly weak, so that none of the embedder's handles keeps the realm
// alive. A handle whose object V8 then collects becomes empty -- using it is
// an error, releasing it is not -- and StrengthenValues makes the others
// strong again.
func (c *Context) WeakenValues() {
	if c == nil || c.ptr == nil {
		return
	}
	C.ContextWeakenValues(c.ptr)
}

// StrengthenValues undoes WeakenValues for the handles whose objects are
// still alive.
func (c *Context) StrengthenValues() {
	if c == nil || c.ptr == nil {
		return
	}
	C.ContextStrengthenValues(c.ptr)
}

// StrongObjectCount is how many of the values this Context tracks hold an
// object strongly. A weak context whose count is not zero is kept by its own
// handles when the objects are its own. For tests and diagnostics.
func (c *Context) StrongObjectCount() int {
	if c == nil || c.ptr == nil {
		return 0
	}
	return int(C.ContextStrongObjectCount(c.ptr))
}

