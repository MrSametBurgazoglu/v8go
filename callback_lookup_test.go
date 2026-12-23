package v8go

import (
	"sync/atomic"
	"testing"
)

// A callback reference answers until its template is released, across the
// pages the references are held in, and a page left empty is let go of.
func TestCallbackLookupFollowsRegistration(t *testing.T) {
	iso := NewIsolate()
	defer iso.Dispose()
	const n = 3*cbChunkSize + 7
	refs := make([]int, 0, n)
	hit := 0
	for k := 0; k < n; k++ {
		if k%2 == 0 {
			refs = append(refs, iso.registerCallback(func(*FunctionCallbackInfo) *Value { hit++; return nil }))
		} else {
			refs = append(refs, iso.registerFastCallback(func(*FastCallbackInfo) { hit++ }))
		}
	}
	for k, ref := range refs {
		fn, fast := iso.getCallback(ref), iso.getFastCallback(ref)
		if (k%2 == 0) != (fn != nil) || (k%2 == 1) != (fast != nil) {
			t.Fatalf("ref %d (entry %d): callback %v, fast %v", ref, k, fn != nil, fast != nil)
		}
	}
	if iso.getCallback(refs[n-1]+1) != nil || iso.getFastCallback(refs[n-1]+5000) != nil || iso.getCallback(-3) != nil {
		t.Fatal("a reference never handed out answers")
	}
	// Release a whole page's worth in the middle, and one on either side.
	first := refs[0]
	lo := (first>>cbChunkBits + 1) << cbChunkBits
	for ref := lo - 1; ref <= lo+cbChunkSize; ref++ {
		iso.unregisterCallback(ref)
	}
	for _, ref := range refs {
		gone := ref >= lo-1 && ref <= lo+cbChunkSize
		if got := iso.getCallback(ref) != nil || iso.getFastCallback(ref) != nil; got == gone {
			t.Fatalf("ref %d: answers %v after release %v", ref, got, gone)
		}
	}
	dir := *(*cbDirectory)(atomic.LoadPointer(&iso.cbDir))
	if dir[lo>>cbChunkBits] != nil {
		t.Error("the page every reference left is still held")
	}
	if dir[lo>>cbChunkBits-1] == nil || dir[lo>>cbChunkBits+1] == nil {
		t.Error("a page with references left was let go of")
	}
	// The sequence goes on into pages old and new.
	ref := iso.registerFastCallback(func(*FastCallbackInfo) {})
	if iso.getFastCallback(ref) == nil {
		t.Fatal("a reference registered after a release does not answer")
	}
	iso.unregisterCallback(ref)
	iso.unregisterCallback(ref)
	if iso.getFastCallback(ref) != nil {
		t.Fatal("a released reference answers")
	}
}

// A context's reference answers while it is open and not after, including
// when the lookup has been answered from the recent slots, and a context
// that takes another's slot does not answer for it.
func TestContextLookupEndsAtClose(t *testing.T) {
	iso := NewIsolate()
	defer iso.Dispose()
	a := NewContext(iso)
	if getContext(a.ref) != a || getContext(a.ref) != a {
		t.Fatal("an open context does not answer")
	}
	// As many more as there are slots: one of them lands on a's.
	var more []*Context
	for k := 0; k < ctxRecentSize; k++ {
		c := NewContext(iso)
		more = append(more, c)
		if getContext(c.ref) != c {
			t.Fatalf("context %d does not answer", c.ref)
		}
	}
	if getContext(a.ref) != a {
		t.Fatal("a context whose slot was taken does not answer")
	}
	ref := a.ref
	a.Close()
	if getContext(ref) != nil {
		t.Fatal("a closed context answers")
	}
	for _, c := range more {
		ref := c.ref
		if getContext(ref) != c {
			t.Fatalf("context %d stopped answering", ref)
		}
		c.Close()
		if getContext(ref) != nil {
			t.Fatalf("closed context %d answers", ref)
		}
	}
}
