// Copyright 2026 the v8go contributors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

package v8go

// #include <stdlib.h>
// #include "v8go.h"
import "C"
import (
	"errors"
	"fmt"
	"reflect"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"unsafe"
)

// Startup snapshots.
//
// An embedder that builds a large JavaScript surface into every context —
// thousands of interface objects, a bootstrap script — pays for it on every
// context it makes. V8 can instead serialise a context after it has been
// built and deserialise it for the next one. The heap is the easy half. The
// hard half is the embedder's native callbacks: a context holds functions
// whose FunctionTemplate data names a Go callback, and in v8go that name is a
// number in a per-isolate registry, handed out in whatever order templates
// happened to be made — while an embedder with several contexts on one
// isolate (a page and its frames) has one set of closures per context.
//
// So the templates that go into a snapshot are made under a CallbackTable:
//
//   - Recording (on a SnapshotCreator's isolate), every callback registered
//     goes into the table at the next index, and the data the template
//     carries is that index, negated — a table reference. The templates, and
//     the Go call site that made each template or registered each callback,
//     are logged in order.
//   - Replaying (on an isolate made from the snapshot), the embedder runs the
//     same construction code. Each template it asks for is the snapshot's
//     next one; each callback goes into ITS table at the same index; nothing
//     is mutated, since the snapshot's templates are already built. Every
//     event is checked against the recorded call site, and the first that
//     differs makes the replay fail rather than bind a closure to the wrong
//     function.
//   - A callback with a table reference is looked up in the table of the
//     context it is called in (Context.SetCallbackTable), so one snapshot's
//     templates serve every context on the isolate, each with its own
//     closures. Templates made outside a recording or replay keep isolate
//     references, which are positive, and behave exactly as before.

// noCallback is the callback reference meaning "none" (kNoCallback in
// v8go.cc). Not -1: that is a callback table's first entry.
const noCallback = -1 << 31

// CallbackTable is the set of callbacks a context's snapshot templates call.
type CallbackTable struct {
	mu sync.RWMutex
	// n and room are the entries, a tableEntry for each k-1, read without mu
	// by every call into the table: n is raised once the entry is written,
	// and room is replaced by a larger copy before n passes its size, so a
	// reader that loads n first finds every entry below it.
	n    int32
	room unsafe.Pointer // *[]tableEntry, its length its capacity
	// watched is set while calls are counted or guarded, so that a call that
	// is neither asks for neither.
	watched int32
	// counting is set while calls are counted (CountCalls).
	counting *tableCounts
	// guard, when set, is asked before entry k is called, and a false answer
	// leaves the call unanswered (undefined) instead (SetGuard).
	guard func(k int) bool
	// base is the index of the entry before this table's first: a replay of
	// a stretch of a recording (BeginReplayFrom) fills the table from the
	// index the recording gave that stretch's first callback.
	base int
}

// tableEntry is one callback: fn or fast, never both.
type tableEntry struct {
	fn   FunctionCallback
	fast FastCallback
}

// NewCallbackTable makes an empty table.
func NewCallbackTable() *CallbackTable { return &CallbackTable{} }

func (t *CallbackTable) add(cb interface{}) int {
	t.mu.Lock()
	defer t.mu.Unlock()
	var e tableEntry
	switch cb := cb.(type) {
	case FunctionCallback:
		e.fn = cb
	case FastCallback:
		e.fast = cb
	}
	n := int(t.n)
	var room []tableEntry
	if p := (*[]tableEntry)(t.room); p != nil {
		room = *p
	}
	if n == len(room) {
		grown := make([]tableEntry, 2*n+64)
		copy(grown, room)
		atomic.StorePointer(&t.room, unsafe.Pointer(&grown))
		room = grown
	}
	room[n] = e
	atomic.StoreInt32(&t.n, int32(n+1))
	return n + 1 + t.base
}

// watch keeps watched in step with counting and guard. mu is held.
func (t *CallbackTable) watch() {
	var on int32
	if t.counting != nil || t.guard != nil {
		on = 1
	}
	atomic.StoreInt32(&t.watched, on)
}

// at is entry k, or nil. base is set while the table is empty, before any
// context calls into it.
func (t *CallbackTable) at(k int) *tableEntry {
	i := k - t.base - 1
	if i < 0 || i >= int(atomic.LoadInt32(&t.n)) {
		return nil
	}
	e := &(*(*[]tableEntry)(atomic.LoadPointer(&t.room)))[i]
	if atomic.LoadInt32(&t.watched) != 0 && !t.admit(k) {
		return nil
	}
	return e
}

// admit counts a call to entry k where calls are counted, and asks the guard
// where there is one.
func (t *CallbackTable) admit(k int) bool {
	t.mu.RLock()
	counting := t.counting != nil
	guard := t.guard
	t.mu.RUnlock()
	if counting {
		t.count(k)
	}
	return guard == nil || guard(k)
}

// Len is the number of callbacks in the table.
func (t *CallbackTable) Len() int {
	return int(atomic.LoadInt32(&t.n))
}

// SetCallbackTable names the table this context's snapshot templates call
// into. See CallbackTable.
func (c *Context) SetCallbackTable(t *CallbackTable) { c.callbacks = t }

// lookupCallback resolves a callback reference for a call made in ctx: a
// negative reference is an index into the context's table, a positive one
// the isolate's registry.
func lookupFunctionCallback(ctx *Context, ref int) FunctionCallback {
	if ref < 0 {
		if ctx.callbacks == nil {
			return nil
		}
		if e := ctx.callbacks.at(-ref); e != nil {
			return e.fn
		}
		return nil
	}
	return ctx.iso.getCallback(ref)
}

func lookupFastCallback(ctx *Context, ref int) FastCallback {
	if ref < 0 {
		if ctx.callbacks == nil {
			return nil
		}
		if e := ctx.callbacks.at(-ref); e != nil {
			return e.fast
		}
		return nil
	}
	return ctx.iso.getFastCallback(ref)
}

// templateEvent is one step of a recording: a template made, a callback
// registered, or a template changed, and where in the embedder it happened.
type templateEvent struct {
	site       string
	isTemplate bool
	template   *template // the recorded one; nil for a callback, or on a replay
	// mutation marks a change to a template; detail says which change, to
	// which template, with which value.
	mutation bool
	detail   string
	// key is the event's whole identity — its kind, the stack its site was
	// taken from up to a site root (SetSnapshotSiteRoots) and its detail —
	// as a hash. Zero for an event that came from a list of site strings
	// (BeginReplay), which is compared by its site alone.
	key uint64
}

type templateLog struct {
	table  *CallbackTable
	replay bool
	events []templateEvent
	// templates counts the templates a recording has made, for
	// RecordingPosition and the templates' log ids; first is the snapshot
	// template a replay starts from (BeginReplayFrom).
	templates int
	first     int
	// names is what each table entry was installed as (Recording.CallbackName).
	names map[int]string
	// For a replay: the snapshot's templates in recording order, and where
	// the next event is.
	snapshot []*template
	next     int
	nextTmpl int
	err      error
	// derived is a recording's instance and prototype templates, reached
	// through the ones it made; they hold handles too.
	derived []*template
	// quick is, while replaying a stretch this process has replayed under the
	// full check before, the code of each callback that replay registered;
	// code collects them during a full one. See quickReplay.
	quick   []callbackCode
	code    []callbackCode
	isQuick bool
	nextCB  int
	inner   uintptr
	// rec and from name the stretch a full replay proves (EndReplay).
	rec  *Recording
	from int
}

// A quick replay.
//
// Every frame's runtime replays the construction of its templates, and the
// full check takes the stack of each callback and template: two thirds of a
// replay, for a stretch the same process has already replayed. So a replay
// that passes the full check leaves the code of every callback it registered
// (the function's entry point, and its wrapped function's where the embedder
// names it, CallbackWraps), and later replays of the stretch compare that
// instead of the stack. Changes to templates are checked as fully as ever --
// template, operation, name and value -- which is what ties each callback's
// template to the name it is installed under. A quick replay that differs
// answers ErrQuickReplay and forgets what the full one left, so that the
// embedder's next attempt is a full one.
type callbackCode struct{ outer, inner uintptr }

// ErrQuickReplay is EndReplay's answer (wrapped) when a replay checked the
// quick way differed from the one it was compared with. The replay may be
// tried again: it is then checked in full.
var ErrQuickReplay = errors.New("v8go: the quick replay differed")

// quickReplays counts the replays that passed the quick check.
var quickReplays atomic.Int64

// QuickReplays is how many replays this process has checked the quick way and
// passed. For tests: an embedder whose construction a quick replay never
// passes reads it standing still.
func QuickReplays() int64 { return quickReplays.Load() }

// CallbackWraps says that the next callback registered on this isolate is a
// wrapper around fn, a function: what tells it from the wrapper's other uses
// in a quick replay. Nothing outside a replay.
func (i *Isolate) CallbackWraps(fn interface{}) {
	if l := i.log; l != nil && l.replay {
		l.inner = reflect.ValueOf(fn).Pointer()
	}
}

// callback is the 'C' event of a replay or recording.
func (l *templateLog) callback(cb interface{}) {
	if !l.replay {
		l.event('C', "", nil)
		return
	}
	code := callbackCode{reflect.ValueOf(cb).Pointer(), l.inner}
	l.inner = 0
	if !l.isQuick {
		l.code = append(l.code, code)
		l.event('C', "", nil)
		return
	}
	if !l.quickEvent('C') {
		return
	}
	if l.nextCB >= len(l.quick) || l.quick[l.nextCB] != code {
		l.err = fmt.Errorf("%w: callback %d is another function", ErrQuickReplay, l.nextCB+1)
		return
	}
	l.nextCB++
}

// quickEvent checks that the next recorded event is of kind, and takes it.
func (l *templateLog) quickEvent(kind byte) bool {
	if l.err != nil {
		return false
	}
	if l.next >= len(l.events) {
		l.err = fmt.Errorf("%w: it went past the recording", ErrQuickReplay)
		return false
	}
	want := &l.events[l.next]
	l.next++
	if want.isTemplate != (kind == 'T') || want.mutation {
		l.err = fmt.Errorf("%w: event %d is of another kind", ErrQuickReplay, l.next-1)
		return false
	}
	return true
}

// BeginRecording starts logging this isolate's template construction under
// table. Every template made until EndRecording goes into the snapshot.
func (i *Isolate) BeginRecording(table *CallbackTable) {
	i.log = &templateLog{table: table}
}

// Recording is what a recording logged, in order.
type Recording struct {
	Sites     []string
	events    []templateEvent
	names     map[int]string
	templates []*template
	// kinds[i] says whether templates[i] is a FunctionTemplate.
	kinds   []bool
	derived []*template
	// proven is, by its first event, the callback code of each stretch a
	// full replay passed (callbackCode).
	provenMu sync.Mutex
	proven   map[int][]callbackCode
}

func (r *Recording) provenAt(from int) []callbackCode {
	r.provenMu.Lock()
	defer r.provenMu.Unlock()
	return r.proven[from]
}

// prove files what a full replay from from registered; nil forgets it.
func (r *Recording) prove(from int, code []callbackCode) {
	r.provenMu.Lock()
	defer r.provenMu.Unlock()
	if code == nil {
		delete(r.proven, from)
		return
	}
	if r.proven == nil {
		r.proven = map[int][]callbackCode{}
	}
	r.proven[from] = code
}

// Templates is how many templates the recording made.
func (r *Recording) Templates() int { return len(r.templates) }

// EndRecording stops logging and answers what was logged.
func (i *Isolate) EndRecording() *Recording {
	log := i.log
	i.log = nil
	rec := &Recording{}
	if log == nil {
		return rec
	}
	rec.derived = log.derived
	rec.names = log.names
	for _, e := range log.events {
		kind := "C"
		switch {
		case e.isTemplate:
			kind = "T"
			rec.templates = append(rec.templates, e.template)
			rec.kinds = append(rec.kinds, e.template.function)
		case e.mutation:
			kind = "M"
		}
		site := e.site
		if e.mutation {
			site += " " + e.detail
		}
		rec.Sites = append(rec.Sites, kind+" "+site)
		ev := e
		ev.template = nil
		rec.events = append(rec.events, ev)
	}
	return rec
}

// CallbackName is what table entry k (1-based, as a table reference is k
// negated) was installed as while recording: the property a function
// template was set under, "get x" or "set x" for an accessor's halves,
// "interceptor" or "call" for the handlers. "" when nothing named it.
func (r *Recording) CallbackName(k int) string { return r.names[k] }

// RecordingPosition is how many events and templates the recording in
// progress has logged: a mark to replay a stretch of it from
// (BeginReplayFrom). Zeros when nothing is being recorded.
func (i *Isolate) RecordingPosition() (events, templates int) {
	if l := i.log; l != nil && !l.replay {
		return len(l.events), l.templates
	}
	return 0, 0
}

// BeginReplayFrom is BeginReplay for a stretch of a recording: events
// [from, to) of rec, whose first template is snapshot template first. One
// creator can record several surfaces into one blob, each with its own
// contexts (CreateBlobContexts), and an isolate made from it replays the one
// a context needs. Unlike BeginReplay it checks each event by its whole
// identity — the stack up to a site root, and for a change to a template the
// change itself — so a replay that would build anything the recording did
// not fails.
func (i *Isolate) BeginReplayFrom(table *CallbackTable, rec *Recording, from, to, first int) error {
	if i.snapshotTemplates == nil {
		return errors.New("v8go: this isolate was not made from a snapshot")
	}
	if rec == nil || from < 0 || to > len(rec.events) || from > to || first < 0 || first > len(i.snapshotTemplates) {
		return errors.New("v8go: the replay range is not in the recording")
	}
	if table == nil || table.Len() != 0 {
		return errors.New("v8go: a replay fills an empty table")
	}
	base := 0
	for _, e := range rec.events[:from] {
		if !e.isTemplate && !e.mutation {
			base++
		}
	}
	table.mu.Lock()
	table.base = base
	table.mu.Unlock()
	i.log = &templateLog{table: table, replay: true, snapshot: i.snapshotTemplates,
		events: rec.events[from:to:to], nextTmpl: first, first: first, rec: rec, from: from}
	if code := rec.provenAt(from); code != nil {
		i.log.quick, i.log.isQuick = code, true
	}
	return nil
}

// BeginReplay makes this isolate answer template construction from its
// snapshot, registering callbacks into table. sites is the recording's.
func (i *Isolate) BeginReplay(table *CallbackTable, sites []string) error {
	if i.snapshotTemplates == nil {
		return errors.New("v8go: this isolate was not made from a snapshot")
	}
	i.log = &templateLog{table: table, replay: true, snapshot: i.snapshotTemplates}
	for _, s := range sites {
		kind, site, _ := strings.Cut(s, " ")
		i.log.events = append(i.log.events, templateEvent{site: site, isTemplate: kind == "T", mutation: kind == "M"})
	}
	return nil
}

// EndReplay stops replaying, and reports the first divergence from the
// recording, or a replay that stopped short of it.
func (i *Isolate) EndReplay() error {
	log := i.log
	i.log = nil
	if log == nil {
		return errors.New("v8go: no replay in progress")
	}
	if log.err == nil && log.isQuick && log.next != len(log.events) {
		log.err = fmt.Errorf("%w: it made %d of %d templates and callbacks", ErrQuickReplay, log.next, len(log.events))
	}
	if log.err != nil {
		if log.isQuick {
			log.rec.prove(log.from, nil)
			if !errors.Is(log.err, ErrQuickReplay) {
				log.err = fmt.Errorf("%w: %w", ErrQuickReplay, log.err)
			}
		}
		return log.err
	}
	if log.isQuick {
		quickReplays.Add(1)
	}
	if log.rec != nil && !log.isQuick && log.next == len(log.events) && len(log.code) > 0 {
		log.rec.prove(log.from, log.code)
	}
	if log.next != len(log.events) {
		return fmt.Errorf("v8go: replay made %d of the recording's %d templates and callbacks", log.next, len(log.events))
	}
	return nil
}

// callerSite is the first call site outside this package.
func callerSite() string {
	var pcs [24]uintptr
	n := runtime.Callers(3, pcs[:])
	frames := runtime.CallersFrames(pcs[:n])
	for {
		f, more := frames.Next()
		if !strings.HasPrefix(f.Function, "github.com/MrSametBurgazoglu/v8go.") {
			return fmt.Sprintf("%s:%d", f.File, f.Line)
		}
		if !more {
			return "?"
		}
	}
}

// Site roots. A site that is only its innermost frame cannot tell two
// templates apart that one helper makes for several callers — an embedder
// whose every callback goes through one wrapper records the wrapper's line
// for all of them — and a replay that registered a callback for the wrong
// caller would pass. With a root, a site is every frame from the innermost
// one outside this package out to the root, which both a recording and its
// replay call the construction through.
var siteRoots struct {
	sync.RWMutex
	names map[string]bool
	// gen moves with every SetSnapshotSiteRoots, so a pcFrame's cached
	// answer about the roots is known to be stale.
	gen uint64
}

// SetSnapshotSiteRoots names the functions a recorded site's stack is taken
// out to (see BeginReplayFrom). Without one on the stack, a site is its
// innermost frame, as it always was.
func SetSnapshotSiteRoots(fns ...interface{}) {
	names := map[string]bool{}
	for _, fn := range fns {
		v := reflect.ValueOf(fn)
		if v.Kind() != reflect.Func {
			continue
		}
		if f := runtime.FuncForPC(v.Pointer()); f != nil {
			names[f.Name()] = true
		}
	}
	siteRoots.Lock()
	siteRoots.names = names
	siteRoots.gen++
	siteRoots.Unlock()
}

// pcFrame is what one program counter stands for: its logical frames,
// innermost first (more than one where calls were inlined).
type pcFrame struct {
	frames []runtime.Frame
	// sites is each frame's "file:line", and inV8go whether it is a frame
	// of this package: what siteKey asks of a frame on every event, made
	// once per program counter. A replay checks thousands of events, each
	// a dozen frames deep, and formatting and prefix-testing every frame
	// every time was a quarter of what siteKey cost.
	sites  []string
	inV8go []bool
	// roots is which frames are site roots, for the roots of one
	// generation (siteRoots.gen).
	roots atomic.Value // *pcRoots
}

// pcRoots is a pcFrame's frames checked against one generation of roots.
type pcRoots struct {
	gen  uint64
	is   []bool
	some bool
}

// rootsAt is which of pc's frames are among roots, generation gen: the
// map lookup by function name made once per program counter and generation
// rather than once per frame per event.
func (p *pcFrame) rootsAt(roots map[string]bool, gen uint64) *pcRoots {
	if r, _ := p.roots.Load().(*pcRoots); r != nil && r.gen == gen {
		return r
	}
	r := &pcRoots{gen: gen, is: make([]bool, len(p.frames))}
	for i, f := range p.frames {
		if roots[f.Function] {
			r.is[i], r.some = true, true
		}
	}
	p.roots.Store(r)
	return r
}

var pcFrames sync.Map // uintptr -> *pcFrame

func framesAt(pc uintptr) *pcFrame {
	if v, ok := pcFrames.Load(pc); ok {
		return v.(*pcFrame)
	}
	out := &pcFrame{}
	it := runtime.CallersFrames([]uintptr{pc})
	for {
		f, more := it.Next()
		out.frames = append(out.frames, f)
		out.sites = append(out.sites, f.File+":"+strconv.Itoa(f.Line))
		out.inV8go = append(out.inV8go, strings.HasPrefix(f.Function, "github.com/MrSametBurgazoglu/v8go."))
		if !more {
			break
		}
	}
	v, _ := pcFrames.LoadOrStore(pc, out)
	return v.(*pcFrame)
}

const fnvOffset, fnvPrime = 14695981039346656037, 1099511628211

func fnvString(h uint64, s string) uint64 {
	for i := 0; i < len(s); i++ {
		h ^= uint64(s[i])
		h *= fnvPrime
	}
	return h
}

func fnvInt(h uint64, n int) uint64 {
	for i := 0; i < 8; i++ {
		h ^= uint64(byte(n >> (8 * i)))
		h *= fnvPrime
	}
	return h
}

// siteKey is the event's identity hash, and its site as a string when
// wantSite (a recording keeps it; a replay formats it only to report a
// divergence).
func siteKey(kind byte, detail string, wantSite bool) (uint64, string) {
	siteRoots.RLock()
	roots, gen := siteRoots.names, siteRoots.gen
	siteRoots.RUnlock()
	// A root is a few frames out, and the stack below it -- the event
	// dispatch and cgo frames that started the replay -- can be dozens deep:
	// unwinding all of it for every template was most of a frame's replay.
	// The short unwind answers whenever it holds a root, and the walk below
	// stops there; without one the whole stack is taken, as always.
	var pcs [32]uintptr
	n := runtime.Callers(3, pcs[:shortUnwind])
	if n == shortUnwind && len(roots) > 0 && !rootReached(pcs[:n], roots, gen) {
		n = runtime.Callers(3, pcs[:])
	}
	h := uint64(fnvOffset)
	h ^= uint64(kind)
	h *= fnvPrime
	site := ""
	var deep strings.Builder
	frames := 0
walk:
	for _, pc := range pcs[:n] {
		at := framesAt(pc)
		var isRoot []bool
		if len(roots) > 0 {
			isRoot = at.rootsAt(roots, gen).is
		}
		for i, f := range at.frames {
			if frames == 0 && at.inV8go[i] {
				continue
			}
			frames++
			h = fnvString(h, f.File)
			h = fnvInt(h, f.Line)
			if frames == 1 {
				site = at.sites[i]
			} else if wantSite {
				deep.WriteString(" < ")
				deep.WriteString(at.sites[i])
			}
			if len(roots) == 0 || isRoot[i] {
				break walk
			}
			if frames == 32 {
				break walk
			}
		}
	}
	if frames > 1 && !rootReached(pcs[:n], roots, gen) {
		// No root on the stack: the innermost frame alone, as without roots.
		h = uint64(fnvOffset)
		h ^= uint64(kind)
		h *= fnvPrime
		h = fnvString(h, site)
		deep.Reset()
	}
	h = fnvString(h, detail)
	if wantSite && deep.Len() > 0 {
		site += deep.String()
	}
	if site == "" {
		site = "?"
	}
	return h, site
}

// shortUnwind is how many frames siteKey unwinds before it looks for a root.
const shortUnwind = 12

func rootReached(pcs []uintptr, roots map[string]bool, gen uint64) bool {
	if len(roots) == 0 {
		return false
	}
	for _, pc := range pcs {
		if framesAt(pc).rootsAt(roots, gen).some {
			return true
		}
	}
	return false
}

// event logs one event while recording, or checks it while replaying.
func (l *templateLog) event(kind byte, detail string, tmpl *template) {
	if kind == 'M' {
		l.mutationEvent(detail)
		return
	}
	if !l.replay {
		key, site := siteKey(kind, detail, true)
		l.events = append(l.events, templateEvent{site: site, isTemplate: kind == 'T', mutation: kind == 'M',
			detail: detail, key: key, template: tmpl})
		return
	}
	if l.err != nil {
		return
	}
	if l.next >= len(l.events) {
		_, site := siteKey(kind, detail, true)
		l.err = fmt.Errorf("v8go: replay went past the recording at %s", site)
		return
	}
	want := l.events[l.next]
	l.next++
	if want.key != 0 {
		if key, _ := siteKey(kind, detail, false); key == want.key {
			return
		}
		_, site := siteKey(kind, detail, true)
		l.err = fmt.Errorf("v8go: replay event %d at %s (%c %s), recorded at %s (%s)",
			l.next-1, site, kind, detail, want.site, want.kindString()+" "+want.detail)
		return
	}
	// A recording given as site strings (BeginReplay): its innermost frame.
	site := callerSiteAt(4)
	if kind == 'M' {
		site += " " + detail
	}
	if want.site != site || want.isTemplate != (kind == 'T') || want.mutation != (kind == 'M') {
		l.err = fmt.Errorf("v8go: replay event %d at %s (template %v), recorded at %s (template %v)",
			l.next-1, site, kind == 'T', want.site, want.isTemplate)
	}
}

// mutationEvent is event for a change to a template, which is named by what
// it changes -- the template, by its place in the log, the operation, the
// name and the value -- rather than by where it was asked for: the change
// is the same whichever line made it, and this is the commonest event by far.
func (l *templateLog) mutationEvent(detail string) {
	key := fnvString(fnvString(uint64(fnvOffset), "M"), detail)
	if !l.replay {
		l.events = append(l.events, templateEvent{site: callerSiteAt(4), mutation: true, detail: detail, key: key})
		return
	}
	if l.err != nil {
		return
	}
	if l.next >= len(l.events) {
		l.err = fmt.Errorf("v8go: replay went past the recording at %s (%s)", callerSiteAt(4), detail)
		return
	}
	want := l.events[l.next]
	l.next++
	if want.key != 0 {
		if key != want.key {
			l.err = fmt.Errorf("v8go: replay event %d at %s (M %s), recorded at %s (%s)",
				l.next-1, callerSiteAt(4), detail, want.site, want.kindString()+" "+want.detail)
		}
		return
	}
	site := callerSiteAt(4) + " " + detail
	if want.site != site || !want.mutation {
		l.err = fmt.Errorf("v8go: replay event %d at %s, recorded at %s", l.next-1, site, want.site)
	}
}

func (e templateEvent) kindString() string {
	switch {
	case e.isTemplate:
		return "T"
	case e.mutation:
		return "M"
	}
	return "C"
}

// callerSiteAt is callerSite from skip frames up.
func callerSiteAt(skip int) string {
	var pcs [24]uintptr
	n := runtime.Callers(skip, pcs[:])
	frames := runtime.CallersFrames(pcs[:n])
	for {
		f, more := frames.Next()
		if !strings.HasPrefix(f.Function, "github.com/MrSametBurgazoglu/v8go.") {
			return fmt.Sprintf("%s:%d", f.File, f.Line)
		}
		if !more {
			return "?"
		}
	}
}

// registerFunction registers a FunctionCallback: into the log's table while
// recording or replaying, into the isolate otherwise.
func (i *Isolate) registerFunction(cb FunctionCallback) int {
	if l := i.log; l != nil {
		l.callback(cb)
		return -l.table.add(cb)
	}
	return i.registerCallback(cb)
}

func (i *Isolate) registerFast(cb FastCallback) int {
	if l := i.log; l != nil {
		l.callback(cb)
		return -l.table.add(cb)
	}
	return i.registerFastCallback(cb)
}

// replayedWrites counts changes asked of a snapshot's template outside a
// replay, which nothing applies: the template is shared and already built.
var replayedWrites atomic.Int64

// ReplayedTemplateWrites is how many changes were asked of a snapshot's
// templates outside a replay and dropped. An embedder that changes a
// template after building it — lazily, per document — reads a nonzero
// count here as a template its contexts from the snapshot do not have.
func ReplayedTemplateWrites() int64 { return replayedWrites.Load() }

// mutate logs or checks a change to t while a recording or replay is in
// progress, and says whether the change is to be applied: not to a
// snapshot's template, which is already built and shared.
func (t *template) mutate(op string, parts func() []string) bool {
	if t == nil || t.iso == nil {
		return t != nil && !t.replayed
	}
	l := t.iso.log
	if l == nil {
		if t.replayed {
			replayedWrites.Add(1)
			return false
		}
		return true
	}
	if l.replay && l.err == nil && l.next < len(l.events) && l.events[l.next].key != 0 {
		// The detail's hash without the detail: it is wanted as text only to
		// report a divergence, which the slow way below then does.
		h := fnvString(fnvString(fnvString(uint64(fnvOffset), "M"), op), "(")
		h = fnvString(h, t.logID)
		var ps []string
		if parts != nil {
			ps = parts()
			for _, p := range ps {
				h = fnvString(fnvString(h, "|"), p)
			}
		}
		if fnvString(h, ")") == l.events[l.next].key {
			l.next++
			return !t.replayed
		}
	}
	detail := op + "(" + t.logID
	if parts != nil {
		for _, p := range parts() {
			detail += "|" + p
		}
	}
	detail += ")"
	l.event('M', detail, nil)
	return !t.replayed
}

// nameCallback records what table entry ref was installed as.
func (t *template) nameCallback(ref int, name string) {
	if t == nil || t.iso == nil || ref >= 0 || ref == noCallback {
		return
	}
	l := t.iso.log
	if l == nil || l.replay {
		return
	}
	if l.names == nil {
		l.names = map[int]string{}
	}
	if _, ok := l.names[-ref]; !ok {
		l.names[-ref] = name
	}
}

// valueDetail is how a template change names the value it sets.
func valueDetail(v interface{}) string {
	switch x := v.(type) {
	case nil:
		return "nil"
	case *ObjectTemplate:
		if x == nil || x.template == nil {
			return "nil"
		}
		return x.logID
	case *FunctionTemplate:
		if x == nil || x.template == nil {
			return "nil"
		}
		return x.logID
	case *Value:
		if x == nil || x.ptr == nil {
			return "nil"
		}
		kind := "v"
		if x.IsString() {
			kind = "s"
		}
		return kind + ":" + x.String()
	default:
		return fmt.Sprintf("%T:%v", v, v)
	}
}

// newTemplate makes a template, or while replaying hands out the snapshot's
// next one. create is not called on a replay.
func (i *Isolate) newTemplate(create func() C.TemplatePtr, cbref int, function bool) *template {
	l := i.log
	if l == nil {
		t := &template{ptr: create(), iso: i, cbref: cbref, function: function}
		runtime.SetFinalizer(t, (*template).finalizer)
		return t
	}
	if !l.replay {
		t := &template{ptr: create(), iso: i, cbref: cbref, function: function, logID: "T" + strconv.Itoa(l.templates)}
		l.templates++
		// Kept by the log, not finalised: a recording's templates must all
		// be released before the blob is cut (CreateBlob).
		l.event('T', "", t)
		return t
	}
	if l.isQuick {
		l.quickEvent('T')
	} else {
		l.event('T', "", nil)
	}
	if l.err != nil || l.nextTmpl >= len(l.snapshot) {
		if l.err == nil {
			l.err = fmt.Errorf("v8go: replay asked for template %d of %d at %s", l.nextTmpl+1, len(l.snapshot), callerSite())
		}
		// The replay is already failed; answer a real template so the
		// caller's construction does not crash on its way to finding out.
		t := &template{ptr: create(), iso: i, cbref: cbref, function: function}
		runtime.SetFinalizer(t, (*template).finalizer)
		return t
	}
	shared := l.snapshot[l.nextTmpl]
	id := "T" + strconv.Itoa(l.nextTmpl)
	l.nextTmpl++
	return &template{ptr: shared.ptr, iso: i, cbref: cbref, function: function, replayed: true, logID: id}
}

// SnapshotCreator builds a startup snapshot from a context made on its
// isolate.
type SnapshotCreator struct {
	iso *Isolate
}

// NewSnapshotCreator makes an isolate to build a snapshot on.
func NewSnapshotCreator() *SnapshotCreator {
	initializeIfNecessary()
	iso := &Isolate{
		ptr:     C.NewSnapshotCreatorIsolate(),
		cbs:     make(map[int]FunctionCallback),
		creator: true,
	}
	iso.null = newValueNull(iso)
	iso.undefined = newValueUndefined(iso)
	return &SnapshotCreator{iso: iso}
}

// IsSnapshotCreator says the isolate is a SnapshotCreator's: one that keeps
// no code cache (V8 cuts none on it) and must release every handle before
// its blob is cut.
func (i *Isolate) IsSnapshotCreator() bool { return i != nil && i.creator }

// Isolate is the creator's isolate.
func (s *SnapshotCreator) Isolate() *Isolate { return s.iso }

// CreateBlob serialises ctx, which becomes context 0 of the snapshot, and
// the recording's templates, which an isolate made from the blob answers a
// replay with. Every other handle on the isolate is released first — V8
// refuses to serialise with any alive — so the isolate, the context and
// every value made on it are unusable afterwards; the creator is spent.
func (s *SnapshotCreator) CreateBlob(ctx *Context, rec *Recording) ([]byte, error) {
	iso := s.iso
	if ctx == nil || ctx.iso != iso {
		return nil, errors.New("v8go: the snapshot context must be on the creator's isolate")
	}
	for _, t := range rec.templates {
		if C.SnapshotCreatorAddTemplate(iso.ptr, t.ptr) < 0 {
			return nil, errors.New("v8go: a recorded template could not be added")
		}
	}
	if C.SnapshotCreatorAddContext(iso.ptr, ctx.ptr) < 0 {
		return nil, errors.New("v8go: the context could not be added")
	}
	// Release everything that holds a handle: every context on the isolate
	// with the values tracked against it, and every recorded template.
	for _, c := range contextsOf(iso) {
		c.Close()
	}
	for _, t := range append(append([]*template(nil), rec.templates...), rec.derived...) {
		if t.ptr != nil {
			C.TemplateRelease(t.ptr)
			t.ptr = nil
		}
	}
	var size C.int
	data := C.SnapshotCreatorCreateBlob(iso.ptr, &size)
	iso.ptr = nil
	if data == nil {
		return nil, errors.New("v8go: V8 could not create the blob")
	}
	defer C.free(unsafe.Pointer(data))
	blob := C.GoBytes(unsafe.Pointer(data), size)
	// The template kinds ride in front of the blob: a four-byte count, then
	// one byte each.
	n := len(rec.kinds)
	header := []byte{byte(n), byte(n >> 8), byte(n >> 16), byte(n >> 24)}
	for _, fn := range rec.kinds {
		if fn {
			header = append(header, 1)
		} else {
			header = append(header, 0)
		}
	}
	return append(header, blob...), nil
}

// NewIsolateFromSnapshot makes an isolate whose contexts can be deserialised
// from blob (NewContextFromSnapshot) and whose template construction can be
// replayed from it (BeginReplay).
func NewIsolateFromSnapshot(blob []byte) (*Isolate, error) {
	initializeIfNecessary()
	if len(blob) < 4 {
		return nil, errors.New("v8go: not a snapshot")
	}
	n := int(blob[0]) | int(blob[1])<<8 | int(blob[2])<<16 | int(blob[3])<<24
	if n < 0 || 4+n > len(blob) {
		return nil, errors.New("v8go: snapshot header is truncated")
	}
	kinds := blob[4 : 4+n]
	v8blob := blob[4+n:]
	cblob := C.CBytes(v8blob)
	iso := &Isolate{
		ptr: C.NewIsolateFromSnapshot((*C.char)(cblob), C.int(len(v8blob))),
		cbs: make(map[int]FunctionCallback),
	}
	iso.null = newValueNull(iso)
	iso.undefined = newValueUndefined(iso)
	iso.snapshotTemplates = make([]*template, 0, len(kinds))
	for k := range kinds {
		ptr := C.IsolateSnapshotTemplate(iso.ptr, C.int(k), C.int(kinds[k]))
		if ptr == nil {
			iso.Dispose()
			return nil, fmt.Errorf("v8go: snapshot template %d is missing", k)
		}
		iso.snapshotTemplates = append(iso.snapshotTemplates,
			&template{ptr: ptr, iso: iso, function: kinds[k] == 1, replayed: true})
	}
	return iso, nil
}

// NewContextFromSnapshot deserialises the snapshot's context 0, around the
// global proxy KeepGlobal parked under adoptFrom when there is one.
func NewContextFromSnapshot(iso *Isolate, adoptFrom int) (*Context, error) {
	if iso == nil || iso.snapshotTemplates == nil {
		return nil, errors.New("v8go: this isolate was not made from a snapshot")
	}
	ctxMutex.Lock()
	ctxSeq++
	ref := ctxSeq
	ctxMutex.Unlock()
	ptr := C.NewContextFromSnapshot(iso.ptr, 0, C.int(ref), C.int(adoptFrom))
	if ptr == nil {
		return nil, errors.New("v8go: the snapshot's context could not be deserialised")
	}
	ctx := &Context{ref: ref, ptr: ptr, iso: iso}
	ctx.register()
	return ctx, nil
}

// contextsOf is every open context on iso.
func contextsOf(iso *Isolate) []*Context {
	ctxMutex.RLock()
	defer ctxMutex.RUnlock()
	var out []*Context
	for _, r := range ctxRegistry {
		if r.ctx != nil && r.ctx.iso == iso && r.ctx.ptr != nil {
			out = append(out, r.ctx)
		}
	}
	return out
}

// adoptLogTable gives a context made while its isolate records or replays
// the log's callback table: the construction being logged is the context's
// own, and its natives are called before the embedder could set one.
func (c *Context) adoptLogTable() {
	if c.iso != nil && c.iso.log != nil {
		c.callbacks = c.iso.log.table
	}
}
