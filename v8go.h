// Copyright 2019 Roger Chapman and the v8go contributors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8GO_H
#define V8GO_H
#ifdef __cplusplus

#include "libplatform/libplatform.h"
#include "v8-profiler.h"
#include "v8.h"

typedef v8::Isolate* IsolatePtr;
typedef v8::CpuProfiler* CpuProfilerPtr;
typedef v8::CpuProfile* CpuProfilePtr;
typedef const v8::CpuProfileNode* CpuProfileNodePtr;
typedef v8::ScriptCompiler::CachedData* ScriptCompilerCachedDataPtr;

extern "C" {
#else
// Opaque to cgo, but useful to treat it as a pointer to a distinct type
typedef struct v8Isolate v8Isolate;
typedef v8Isolate* IsolatePtr;

typedef struct v8CpuProfiler v8CpuProfiler;
typedef v8CpuProfiler* CpuProfilerPtr;

typedef struct v8CpuProfile v8CpuProfile;
typedef v8CpuProfile* CpuProfilePtr;

typedef struct v8CpuProfileNode v8CpuProfileNode;
typedef const v8CpuProfileNode* CpuProfileNodePtr;

typedef struct v8ScriptCompilerCachedData v8ScriptCompilerCachedData;
typedef const v8ScriptCompilerCachedData* ScriptCompilerCachedDataPtr;
#endif

// Opaque to both C and C++
typedef struct v8BackingStore v8BackingStore;
typedef v8BackingStore* BackingStorePtr;
typedef struct v8CompiledWasmModule v8CompiledWasmModule;
typedef v8CompiledWasmModule* CompiledWasmModulePtr;

#include <stddef.h>
#include <stdint.h>

// ScriptCompiler::CompileOptions values
extern const int ScriptCompilerNoCompileOptions;
extern const int ScriptCompilerConsumeCodeCache;
extern const int ScriptCompilerEagerCompile;

typedef struct m_ctx m_ctx;
typedef struct m_value m_value;
typedef struct m_template m_template;
typedef struct m_unboundScript m_unboundScript;
typedef struct m_inspector m_inspector;
typedef struct m_inspectorSession m_inspectorSession;

typedef m_ctx* ContextPtr;
typedef m_value* ValuePtr;
typedef m_template* TemplatePtr;
typedef m_unboundScript* UnboundScriptPtr;
typedef struct m_scriptStream m_scriptStream;
typedef m_scriptStream* ScriptStreamPtr;
typedef m_inspector* InspectorPtr;
typedef m_inspectorSession* InspectorSessionPtr;

typedef struct {
  const char* msg;
  const char* location;
  const char* stack;
  // opaque is the thrower's ScriptOrigin is_opaque bit (v8::Message::IsOpaque):
  // the exception came from a script compiled with CompileOptions.opaque.
  int opaque;
} RtnError;

typedef struct {
  UnboundScriptPtr ptr;
  int cachedDataRejected;
  RtnError error;
} RtnUnboundScript;

typedef struct {
  ScriptCompilerCachedDataPtr ptr;
  const uint8_t* data;
  int length;
  int rejected;
} ScriptCompilerCachedData;

typedef struct {
  ScriptCompilerCachedData cachedData;
  int compileOption;
  // opaque compiles the script with ScriptOrigin is_opaque=true (and
  // is_shared_cross_origin=false): a script whose errors the embedder mutes.
  int opaque;
  // lineOffset and columnOffset place the script in its resource
  // (ScriptOrigin's resource_line_offset and resource_column_offset): an
  // inline script's first line is the document's line it starts on.
  int lineOffset;
  int columnOffset;
} CompileOptions;

typedef struct {
  CpuProfilerPtr ptr;
  IsolatePtr iso;
} CPUProfiler;

typedef struct CPUProfileNode {
  CpuProfileNodePtr ptr;
  unsigned nodeId;
  int scriptId;
  const char* scriptResourceName;
  const char* functionName;
  int lineNumber;
  int columnNumber;
  unsigned hitCount;
  const char* bailoutReason;
  int childrenCount;
  struct CPUProfileNode** children;
} CPUProfileNode;

typedef struct {
  CpuProfilePtr ptr;
  const char* title;
  CPUProfileNode* root;
  int64_t startTime;
  int64_t endTime;
} CPUProfile;

// ValueNote is what a value is, told along with its handle: NoteKnown when
// it was looked at, the kind bits below, and num -- a boolean's 0 or 1, an
// int32's value, an object's internal field 0 where that holds an int32
// (NoteField). A value of none of the kinds (a symbol, a BigInt) is NoteKnown
// alone.
enum {
  NoteKnown = 1,
  NoteUndefined = 2,
  NoteNull = 4,
  NoteBool = 8,
  NoteNumber = 16,
  NoteInt32 = 32,
  NoteString = 64,
  NoteObject = 128,
  NoteFunction = 256,
  NoteField = 512,
};
typedef struct {
  uint32_t kind;
  int32_t num;
} ValueNote;

typedef struct {
  ValuePtr value;
  // note describes value; its kind is 0 where the function that made it does
  // not say.
  ValueNote note;
  RtnError error;
} RtnValue;

typedef struct {
  const char* data;
  int length;
  RtnError error;
} RtnString;

typedef struct {
  size_t total_heap_size;
  size_t total_heap_size_executable;
  size_t total_physical_size;
  size_t total_available_size;
  size_t used_heap_size;
  size_t heap_size_limit;
  size_t malloced_memory;
  size_t external_memory;
  size_t peak_malloced_memory;
  size_t number_of_native_contexts;
  size_t number_of_detached_contexts;
} IsolateHStatistics;

// IsolateOptions surfaces v8::Isolate::CreateParams::constraints to Go.
// Zero in any field means "use V8 default".
//
// initial_old_space_bytes does NOT cause V8 to eagerly commit pages — it
// is purely a "don't trigger GC until the heap reaches this size" hint
// (see V8 14.x Heap::ConfigureHeap). To force eager commit so that the
// OS hands out pages while system memory is still plentiful, use
// IsolateWarmupOldGenerationHeap below.
//
// max_old_space_bytes / max_young_space_bytes do work as you'd expect —
// they bound the heap. See docs/v8-windows-oom.md for the analysis.
typedef struct {
  size_t initial_old_space_bytes;
  size_t max_old_space_bytes;
  size_t max_young_space_bytes;
} IsolateOptions;

typedef struct {
  const uint64_t* word_array;
  int word_count;
  int sign_bit;
} ValueBigInt;

extern void Init();
extern IsolatePtr NewIsolate();
extern IsolatePtr NewIsolateWithOptions(IsolateOptions opts);
extern void IsolatePerformMicrotaskCheckpoint(IsolatePtr ptr);
extern void IsolateSetMicrotasksPolicy(IsolatePtr ptr, int policy);
extern void IsolateDispose(IsolatePtr ptr);
extern void IsolateTerminateExecution(IsolatePtr ptr);
extern int IsolateIsExecutionTerminating(IsolatePtr ptr);
extern int IsolateInternalContextValueCount(IsolatePtr ptr);
extern IsolateHStatistics IsolationGetHeapStatistics(IsolatePtr ptr);
extern void IsolateAddNearHeapLimitCallback(IsolatePtr ptr);
extern void IsolateRemoveNearHeapLimitCallback(IsolatePtr ptr,
                                               size_t heap_limit);
extern void IsolateAutomaticallyRestoreInitialHeapLimit(IsolatePtr ptr,
                                                         double threshold);

// IsolateSetPromiseRejectCallback registers V8's promise-reject hook on
// the isolate. The C-side trampoline (v8go.cc) calls the Go entry point
// goPromiseRejectCallback, which dispatches per-isolate via a Go-side
// registry. The rejection value handed to Go is only valid for the
// callback's synchronous duration — callers must not retain the ValuePtr.
extern void IsolateSetPromiseRejectCallback(IsolatePtr iso);
// IsolateSetCodeGenerationRefusedCallback makes V8 tell Go (goCodeGenerationRefused)
// each time a context that refuses string compilation refuses one.
extern void IsolateSetCodeGenerationRefusedCallback(IsolatePtr iso);
// IsolateSetCodeGenerationCheckCallback makes V8 ask Go
// (goCodeGenerationCheck) about every string compilation in a context that
// does not allow them outright, and about eval of a code-like object.
extern void IsolateSetCodeGenerationCheckCallback(IsolatePtr iso);
// IsolateSetWasmCodeGenerationCheckCallback makes V8 ask Go
// (goWasmCodeGenerationCheck) before compiling any WebAssembly module.
extern void IsolateSetWasmCodeGenerationCheckCallback(IsolatePtr iso);
// IsolateWarmupOldGenerationHeap forces V8 to commit at least target_bytes
// of old-generation pages by allocating a non-deduplicated retained buffer
// inside an internal context, then collecting it. With --no-memory-reducer
// the committed pages are retained for reuse by subsequent allocations.
//
// Cost: target_bytes peak working set during the call; subsequent V8
// allocations up to ~80% of target_bytes do not need to ask the OS for
// new pages. Returns 0 on success or non-zero on failure (out of memory
// or script error). See WarmupOldGenerationHeap on the Go side.
extern int IsolateWarmupOldGenerationHeap(IsolatePtr ptr,
                                           size_t target_bytes);

extern ValuePtr IsolateThrowException(IsolatePtr iso, ValuePtr value);

extern RtnError IsolateCheckModuleSyntax(IsolatePtr iso_ptr,
                                         const char* s,
                                         int s_len,
                                         const char* o);
// Script streaming: a classic script parsed and compiled off the isolate's
// thread. Start on the isolate's thread, Run on any other, Compile back on
// the isolate's thread with the same source, then Free.
extern ScriptStreamPtr IsolateStartScriptStream(IsolatePtr iso_ptr,
                                                const char* s,
                                                int s_len);
extern void ScriptStreamRun(ScriptStreamPtr stream);
// An incremental stream: its source is pushed in chunks, from any thread,
// while Run parses on its own; Finish says no more is coming.
extern ScriptStreamPtr IsolateStartIncrementalScriptStream(IsolatePtr iso_ptr);
extern void ScriptStreamPush(ScriptStreamPtr stream, const char* s, int s_len);
extern void ScriptStreamFinish(ScriptStreamPtr stream);
extern RtnUnboundScript ScriptStreamCompile(IsolatePtr iso_ptr,
                                            ScriptStreamPtr stream,
                                            const char* s,
                                            int s_len,
                                            const char* o,
                                            int opaque,
                                            int line_offset,
                                            int column_offset);
extern void ScriptStreamFree(ScriptStreamPtr stream);
extern RtnUnboundScript IsolateCompileUnboundScript(IsolatePtr iso_ptr,
                                                    const char* source,
                                                    int source_len,
                                                    const char* origin,
                                                    CompileOptions options);
// IsolateCompileBuiltinScript compiles source as the embedder's own code: a
// script V8 does not count as user JavaScript (v8::debug::CompileInspectorScript).
extern RtnUnboundScript IsolateCompileBuiltinScript(IsolatePtr iso_ptr,
                                                    const char* source,
                                                    int source_len);
extern ScriptCompilerCachedData* UnboundScriptCreateCodeCache(
    IsolatePtr iso_ptr,
    UnboundScriptPtr us_ptr);
extern void ScriptCompilerCachedDataDelete(
    ScriptCompilerCachedData* cached_data);
extern RtnValue UnboundScriptRun(ContextPtr ctx_ptr, UnboundScriptPtr us_ptr);

extern CPUProfiler* NewCPUProfiler(IsolatePtr iso_ptr);
extern void CPUProfilerDispose(CPUProfiler* ptr);
extern void CPUProfilerStartProfiling(CPUProfiler* ptr, const char* title);
extern CPUProfile* CPUProfilerStopProfiling(CPUProfiler* ptr,
                                            const char* title);
extern void CPUProfileDelete(CPUProfile* ptr);

extern ContextPtr NewContext(IsolatePtr iso_ptr,
                             TemplatePtr global_template_ptr,
                             int ref);

// RegisterExtensionSource registers a V8 extension: a script V8 compiles as
// EMBEDDER code and runs while building every context configured to install
// it (IsolateSetContextExtensions). Functions an extension's source defines
// are not user JavaScript to V8 -- Function.prototype.toString answers
// "function f() { [native code] }" for them, as for any built-in -- which is
// what makes it the embedder's way to implement built-ins in JavaScript.
//
// |source| must be one-byte (Latin-1) text, |source_len| bytes; |deps| names
// extensions this one needs installed first. The name, source and deps are
// copied and kept for the life of the process, which is how long V8 keeps
// the extension.
extern void RegisterExtensionSource(const char* name,
                                    const char* source,
                                    int source_len,
                                    const char** deps,
                                    int dep_count);

// IsolateSetContextExtensions names the extensions every context created in
// |iso_ptr| from now on installs, in addition to V8's auto-enabled ones. An
// empty list restores the default. An extension that fails while a context
// is built makes that context's creation fail in V8; register only sources
// that cannot throw at their top level.
extern void IsolateSetContextExtensions(IsolatePtr iso_ptr,
                                        const char** names,
                                        int count);
extern int ContextRetainedValueCount(ContextPtr ctx);
extern int ContextInUse(ContextPtr ctx);
extern void ContextFree(ContextPtr ptr);
extern RtnValue RunScript(ContextPtr ctx_ptr,
                          const char* source,
                          int source_len,
                          const char* origin);
// RunBuiltinScript is RunScript for a script compiled as the embedder's own
// code (IsolateCompileBuiltinScript).
extern RtnValue RunBuiltinScript(ContextPtr ctx_ptr,
                                 const char* source,
                                 int source_len);
// RunScriptAt is RunScript with the script's line and column offsets in its
// resource (ScriptOrigin's resource_line_offset/resource_column_offset).
extern RtnValue RunScriptAt(ContextPtr ctx_ptr,
                            const char* source,
                            int source_len,
                            const char* origin,
                            int line_offset,
                            int column_offset);
extern RtnValue JSONParse(ContextPtr ctx_ptr, const char* str);
const char* JSONStringify(ContextPtr ctx_ptr, ValuePtr val_ptr);
extern ValuePtr ContextGlobal(ContextPtr ctx_ptr);
extern ValuePtr ContextTakeException(ContextPtr ctx_ptr);
extern void ContextResumeDynamicImport(ContextPtr ctx, long long ticket,
                                       const char* key, int err_kind,
                                       const char* err_msg);

// ContextKeepGlobal detaches |ctx|'s global proxy and parks it under |ref| —
// the context's own reference number — for a later NewContextAdoptingGlobal
// naming that same ref. The context stays valid and is freed by its owner as
// usual. Reports whether a proxy was parked.
//
// Keyed by ref and not by isolate: a tab and every frame in it share one
// isolate, so an isolate-wide slot lets one browsing context adopt another's
// window.
//
// Detaching is what V8 requires before a global proxy may belong to another
// context; a detached context is on its way out and must not run script again.
extern int ContextKeepGlobal(ContextPtr ctx_ptr, int ref);

// NewContextAdoptingGlobal is NewContext, built around the proxy that
// ContextKeepGlobal parked under |adopt_from| (and clearing that slot). With
// nothing parked, or adopt_from 0, it is exactly NewContext.
//
// V8 reuses the proxy only when the new global template is COMPATIBLE with the
// one the proxy was made for; when it is not, V8 silently mints a fresh proxy.
// A caller that depends on identity must assert it rather than assume it.
extern ContextPtr NewContextAdoptingGlobal(IsolatePtr iso_ptr,
                                           TemplatePtr global_template_ptr,
                                           int ref,
                                           int adopt_from);
extern void ContextSetSecurityToken(ContextPtr ctx_ptr, ValuePtr token_ptr);
// ContextSetImportMetaInitializer installs |fn_ptr| (a function, or null to
// remove it) to be called as fn(import.meta, url) the first time each module
// compiled in the context touches import.meta, after `url` is set.
extern void ContextSetImportMetaInitializer(ContextPtr ctx_ptr,
                                            ValuePtr fn_ptr);
extern void ContextAllowCodeGeneration(ContextPtr ctx_ptr,
                                       int allow,
                                       const char* message);
extern ValuePtr ContextSecurityToken(ContextPtr ctx_ptr);

// ContextRegisterModule registers ES module |source| under |specifier| on the
// context's in-memory registry, making it resolvable by `await import(spec)`
// from JS run via the same context. specifier must match the exact string JS
// passes to import(); source must be a valid ES module body (export/import).
extern void ContextRegisterModule(ContextPtr ctx_ptr,
                                 const char* specifier,
                                 const char* source,
                                 int source_len);

extern void TemplateFreeWrapper(TemplatePtr ptr);
// TemplateRelease resets the Persistent behind the template and frees the
// wrapper. Unlike TemplateFreeWrapper it needs the isolate alive and the
// caller to be a thread that may enter it.
extern void TemplateRelease(TemplatePtr ptr);
extern void TemplateSetValue(TemplatePtr ptr,
                             const char* name,
                             ValuePtr val_ptr,
                             int attributes);
extern void TemplateSetPrivate(TemplatePtr ptr,
                               const char* name,
                               ValuePtr val_ptr,
                               int attributes);
extern void TemplateSetTemplate(TemplatePtr ptr,
                                const char* name,
                                TemplatePtr obj_ptr,
                                int attributes);

extern TemplatePtr NewObjectTemplate(IsolatePtr iso_ptr);
extern RtnValue ObjectTemplateNewInstance(TemplatePtr ptr, ContextPtr ctx_ptr);
extern void ObjectTemplateSetInternalFieldCount(TemplatePtr ptr,
                                                int field_count);
extern int ObjectTemplateInternalFieldCount(TemplatePtr ptr);
extern void ObjectTemplateMarkAsUndetectable(TemplatePtr ptr);
extern void ObjectTemplateSetCodeLike(TemplatePtr ptr);
extern void ObjectTemplateSetCallAsFunctionHandler(TemplatePtr ptr,
                                                   int callback_ref);

extern TemplatePtr NewFunctionTemplate(IsolatePtr iso_ptr, int callback_ref);

// The lean callback ABI.
//
// A classic callback (NewFunctionTemplate) mints a tracked m_value -- a
// Global<Value> and a context map entry -- for the receiver and for every
// argument, and the embedder pays a cgo crossing to read each one and another
// to release it. A fast callback crosses once: the receiver arrives as its
// internal field 0, each argument decoded here into a FastArg according to the
// template's spec, and the result goes back through a FastRet the Go side
// fills without a handle of its own.
//
// Spec letters, one per leading argument (at most kFastMaxArgs): 'v' decodes
// a primitive as itself, a string as UTF-8 and an object as its internal
// field 0 when it carries an int32 one; 's' is WebIDL DOMString -- 'v', then
// any non-string converted with ToString, whose exception propagates.
enum {
  kFastMaxArgs = 4,
};
enum FastKind {
  FastAbsent = 0,
  FastUndefined = 1,
  FastNull = 2,
  FastBool = 3,
  FastInt32 = 4,
  FastNumber = 5,
  FastString = 6,
  FastObject = 7,
  FastWrapper = 8,
  FastOther = 9,
};
typedef struct {
  int kind;
  int32_t i32;
  double f64;
  const char* str;
  int len;
} FastArg;

// FastRet kinds. FastRetValue sets a handle the Go side keeps (a cached
// wrapper); FastRetOwnedValue sets one the call minted and frees it after.
// FastRetString copies len bytes from buf, which is C memory the Go side
// wrote into; a string longer than cap comes back as FastRetOwnedValue.
enum FastRetKind {
  FastRetUndefined = 0,
  FastRetNull = 1,
  FastRetBool = 2,
  FastRetInt32 = 3,
  FastRetNumber = 4,
  FastRetString = 5,
  FastRetValue = 6,
  FastRetOwnedValue = 7,
};
typedef struct {
  int kind;
  int32_t i32;
  double f64;
  ValuePtr value;
  char* buf;
  int cap;
  int len;
} FastRet;

extern TemplatePtr NewFastFunctionTemplate(IsolatePtr iso_ptr,
                                           int callback_ref,
                                           const char* spec);
// FastRetBuffersLive is how many threads hold a fast callback's result
// buffer. Test instrumentation.
extern int FastRetBuffersLive();

// ObjectTemplateNewWrapper is NewInstance, SetInternalField(0, field),
// SetPrototype(proto) and n own properties keyed by the given handles, in one
// crossing: what a DOM wrapper costs to make. proto and the keys and values
// are borrowed. A nonzero weak_token makes the handle born token-weak (see
// ValueSetWeakToken).
extern RtnValue ObjectTemplateNewWrapper(TemplatePtr ptr,
                                         ContextPtr ctx_ptr,
                                         int32_t field,
                                         ValuePtr proto,
                                         int n,
                                         ValuePtr* keys,
                                         ValuePtr* vals,
                                         int64_t weak_token);

// ObjectCloneWrapper makes a wrapper as a shallow copy of stamp, an object
// ObjectTemplateNewWrapper made in ctx: the copy has the stamp's hidden
// class, and so its template, its prototype and its interceptors, without
// instantiating the template or setting a prototype again. Internal field 0
// becomes field. stamp is borrowed. A nonzero weak_token makes the handle
// born token-weak.
extern RtnValue ObjectCloneWrapper(ValuePtr stamp,
                                   ContextPtr ctx_ptr,
                                   int32_t field,
                                   int64_t weak_token);

// WrapperItem is one element of NewArrayOfWrappers: the borrowed handle in
// value; or with a stamp, a copy of it made as ObjectCloneWrapper makes one,
// whose handle is put in value; or neither, for the same object as element
// same.
typedef struct {
  ValuePtr value;
  ValuePtr stamp;
  int64_t weak_token;
  int32_t field;
  int32_t same;
} WrapperItem;

// NewArrayOfWrappers builds a JS array of wrappers, those made for it and
// those there already, in one crossing.
extern RtnValue NewArrayOfWrappers(ContextPtr ctx_ptr,
                                   int n,
                                   WrapperItem* items);

// NewArrayOfValues builds a JS array of the given borrowed handles, holes for
// the null ones, in one crossing.
extern RtnValue NewArrayOfValues(ContextPtr ctx_ptr, int n, ValuePtr* vals);

// ValuesSetWeak is ValueSetWeak for n handles in one crossing. With
// releasing, each handle is freed after its collection is reported, and the
// Go side must not release it.
extern void ValuesSetWeak(int n, ValuePtr* ptrs, int releasing);
extern void ValueSetWeakReleasing(ValuePtr ptr);
// ValueSetWeakToken makes a handle weak with no Go-side callback of its own:
// when V8 collects the value the handle is freed and token goes to the
// process's weak token handler (goWeakTokensCallback).
extern void ValueSetWeakToken(ValuePtr ptr, int64_t token);
extern void ValuesSetWeakToken(int n, ValuePtr* ptrs, int64_t* tokens);
// ValueDescribe is what ptr is (ValueNote).
extern ValueNote ValueDescribe(ValuePtr ptr);
// ContextSetWeak makes the context's own handle on its V8 context weak: once
// nothing else reaches the context, V8 collects it, and token goes to the
// process's context handler (goContextCollectedToken). ContextClearWeak makes
// it strong again; ContextCollected reports the collection.
extern void ContextSetWeak(ContextPtr ctx, int64_t token);
extern void ContextClearWeak(ContextPtr ctx);
extern int ContextCollected(ContextPtr ctx);
extern int ContextStrongObjectCount(ContextPtr ctx);
extern void ContextWeakenValues(ContextPtr ctx);
extern void ContextStrengthenValues(ContextPtr ctx);
extern RtnValue FunctionTemplateGetFunction(TemplatePtr ptr,
                                            ContextPtr ctx_ptr);
// Like TemplateSetValue, but targets the FunctionTemplate's prototype so
// every instance inherits the property.
extern void FunctionTemplatePrototypeSetValue(TemplatePtr ptr,
                                              const char* name,
                                              ValuePtr val,
                                              int attributes);
// FunctionTemplatePrototypeSetMethod attaches a child FunctionTemplate (wired
// to the Go goFunctionCallback dispatch via |callback_ref|) to the prototype of
// |ptr|. JS `instance.method()` fires the Go callback with the instance as
// `this`. Returns the child template for further configuration.
extern TemplatePtr FunctionTemplatePrototypeSetMethod(TemplatePtr ptr,
                                                      const char* name,
                                                      int callback_ref);

// The pieces a WebIDL binding needs and v8go did not expose.
//
// A generated interface is a FunctionTemplate whose prototype carries accessor
// pairs and methods, whose instances carry an internal field, and which
// inherits from its parent interface's template. Building that with
// PrototypeSetValue alone means data properties where the specification says
// accessor, and no inheritance at all — both observable from a page.

// FunctionTemplateInherit makes |ptr|'s instances inherit from |parent|'s, so
// the prototype chain matches the interface hierarchy.
extern void FunctionTemplateInherit(TemplatePtr ptr, TemplatePtr parent);

// FunctionTemplateInstanceTemplate and FunctionTemplatePrototypeTemplate
// return the two ObjectTemplates of a FunctionTemplate. The first shapes each
// instance (internal fields, unforgeable own properties); the second is what
// every instance inherits.
extern TemplatePtr FunctionTemplateInstanceTemplate(TemplatePtr ptr);
extern TemplatePtr FunctionTemplatePrototypeTemplate(TemplatePtr ptr);

// FunctionTemplateSetClassName sets the name instances report through
// constructor.name and in a stack trace.
extern void FunctionTemplateSetClassName(TemplatePtr ptr, const char* name);

// FunctionTemplateSetLength sets the constructor's `length`, which WebIDL
// derives from the required argument count.
extern void FunctionTemplateSetLength(TemplatePtr ptr, int length);

// FunctionTemplateReadOnlyPrototype makes the instance prototype
// non-writable, as an interface object's is.
extern void FunctionTemplateReadOnlyPrototype(TemplatePtr ptr);

// TemplateSetAccessorProperty installs a real accessor pair on a template.
// Either callback ref may be -1 for absent. This is the shape a WebIDL
// attribute has: `Object.getOwnPropertyDescriptor(proto, name).get` is a
// function, and a page that reads it, patches it, or subclasses can tell it
// from a data property.
extern void TemplateSetAccessorProperty(TemplatePtr ptr,
                                        const char* name,
                                        int getter_ref,
                                        int setter_ref,
                                        int attributes);

// TemplateSetSymbolValue sets a well-known-symbol-keyed property.
// |symbol| names which: "toStringTag", "iterator", "asyncIterator",
// "hasInstance", "toPrimitive", "unscopables".
extern void TemplateSetSymbolValue(TemplatePtr ptr,
                                   const char* symbol,
                                   ValuePtr val,
                                   int attributes);

// TemplateSetSymbolMethod is TemplateSetSymbolValue for a method, wiring a
// child FunctionTemplate the way FunctionTemplatePrototypeSetMethod does.
extern TemplatePtr TemplateSetSymbolMethod(TemplatePtr ptr,
                                           const char* symbol,
                                           int callback_ref);

// Named and indexed property interceptors.
//
// The DOM is full of objects whose properties are not known in advance:
// document.forms.myForm, collection[3], localStorage.token, el.dataset.userId,
// window.someIframeName. An embedder without interceptors has to define each
// name eagerly and redefine them whenever the tree changes, which is both
// slower and observably wrong — a name that appears after the object was built
// is simply absent.
//
// Each ref is a Go callback ref, or -1 for absent. The getter and query
// callbacks answer undefined to mean "not mine, keep looking"; the enumerator
// answers an array of names.
//
// |flags| carries v8::PropertyHandlerFlags: 1 = kNonMasking (consult the
// interceptor ONLY for names that do not already exist — the default masks,
// consulting the interceptor first, which is what [LegacyOverrideBuiltIns]
// describes), 2 = kOnlyInterceptStrings, 4 = kHasNoSideEffect.
extern void ObjectTemplateSetNamedPropertyHandler(TemplatePtr ptr,
                                                  int getter_ref,
                                                  int setter_ref,
                                                  int query_ref,
                                                  int deleter_ref,
                                                  int enumerator_ref,
                                                  int flags);

extern void ObjectTemplateSetIndexedPropertyHandler(TemplatePtr ptr,
                                                    int getter_ref,
                                                    int setter_ref,
                                                    int query_ref,
                                                    int deleter_ref,
                                                    int enumerator_ref,
                                                    int flags);

// ObjectTemplateSetPropertyInterceptor installs a named (|indexed| == 0) or
// indexed interceptor with any subset of V8's seven operations; each ref is a
// Go callback ref, or -1 for an operation left to V8. The getter, query and
// descriptor answer undefined to mean "not mine"; the setter, deleter and
// definer answer a boolean (false: the operation failed) or undefined; the
// enumerator answers an array. See ObjectTemplate.SetPropertyInterceptor.
extern void ObjectTemplateSetPropertyInterceptor(TemplatePtr ptr,
                                                 int indexed,
                                                 int getter_ref,
                                                 int setter_ref,
                                                 int query_ref,
                                                 int deleter_ref,
                                                 int enumerator_ref,
                                                 int definer_ref,
                                                 int descriptor_ref,
                                                 int flags);

// ObjectTemplateSetImmutableProto makes instances immutable prototype exotic
// objects: [[SetPrototypeOf]] to anything but the current prototype fails.
extern void ObjectTemplateSetImmutableProto(TemplatePtr ptr);

// ObjectTemplateSetCrossOriginHandler makes a global template's proxy answer
// a cross-origin access through the accessing context's cross-origin hook
// (ContextSetCrossOriginHook) instead of refusing it. See
// ObjectTemplate.SetCrossOriginHandler.
extern void ObjectTemplateSetCrossOriginHandler(TemplatePtr ptr);
// ObjectTemplateSetCrossOriginHandlerByToken is the same handler with V8's
// global-proxy access rule for an ordinary object: a context sharing the
// security token of the instance's creation context is let through. See
// ObjectTemplate.SetCrossOriginHandlerByToken.
extern void ObjectTemplateSetCrossOriginHandlerByToken(TemplatePtr ptr);
extern void ContextSetCrossOriginHook(ContextPtr ctx_ptr, ValuePtr fn_ptr);

extern ValuePtr NewValueNull(IsolatePtr iso_ptr);
extern ValuePtr NewValueUndefined(IsolatePtr iso_ptr);
extern ValuePtr NewValueInteger(IsolatePtr iso_ptr, int32_t v);
extern ValuePtr NewValueIntegerFromUnsigned(IsolatePtr iso_ptr, uint32_t v);
extern RtnValue NewValueString(IsolatePtr iso_ptr, const char* v, int v_length);
// NewExternalOneByteString creates a V8 String that points directly at
// caller-owned memory (no copy). pin_id is opaque to v8go; it is passed
// verbatim to goReleaseExternalString when V8 collects the wrapper.
// Caller MUST keep the byte range alive until the release callback fires.
// Data must be ASCII / Latin-1 (one byte per code point).
extern RtnValue NewExternalOneByteString(IsolatePtr iso_ptr,
                                          const char* v,
                                          int v_length,
                                          uint64_t pin_id);
extern ValuePtr NewValueBoolean(IsolatePtr iso_ptr, int v);
extern ValuePtr NewValueNumber(IsolatePtr iso_ptr, double v);
extern ValuePtr NewValueBigInt(IsolatePtr iso_ptr, int64_t v);
extern ValuePtr NewValueBigIntFromUnsigned(IsolatePtr iso_ptr, uint64_t v);
extern RtnValue NewValueBigIntFromWords(IsolatePtr iso_ptr,
                                        int sign_bit,
                                        int word_count,
                                        const uint64_t* words);
void ValueRelease(ValuePtr ptr);
// The string is written to buf when it fits in cap bytes (data is then buf),
// and to malloc'd memory the caller frees otherwise.
extern RtnString ValueToString(ValuePtr ptr, char* buf, int cap);
extern RtnString ValueToWTF8String(ValuePtr ptr, char* buf, int cap);
extern RtnValue NewValueStringUTF16(IsolatePtr iso_ptr,
                                    const uint16_t* v,
                                    int v_length);
const uint32_t* ValueToArrayIndex(ValuePtr ptr);
int ValueToBoolean(ValuePtr ptr);
int32_t ValueToInt32(ValuePtr ptr);
int64_t ValueToInteger(ValuePtr ptr);
double ValueToNumber(ValuePtr ptr);
RtnString ValueToDetailString(ValuePtr ptr);
uint32_t ValueToUint32(ValuePtr ptr);
extern ValueBigInt ValueToBigInt(ValuePtr ptr);
extern RtnValue ValueToObject(ValuePtr ptr);
int ValueSameValue(ValuePtr ptr, ValuePtr otherPtr);
int ValueIdentityHash(ValuePtr ptr);
int ValueIsUndefined(ValuePtr ptr);
int ValueIsNull(ValuePtr ptr);
int ValueIsNullOrUndefined(ValuePtr ptr);
int ValueIsTrue(ValuePtr ptr);
int ValueIsFalse(ValuePtr ptr);
int ValueIsName(ValuePtr ptr);
int ValueIsString(ValuePtr ptr);
int ValueIsSymbol(ValuePtr ptr);
int ValueIsFunction(ValuePtr ptr);
int ValueCreationContextRef(ValuePtr ptr);
int ValueIsObject(ValuePtr ptr);
int ValueIsBigInt(ValuePtr ptr);
int ValueIsBoolean(ValuePtr ptr);
int ValueIsNumber(ValuePtr ptr);
int ValueIsExternal(ValuePtr ptr);
int ValueIsInt32(ValuePtr ptr);
int ValueIsUint32(ValuePtr ptr);
int ValueIsDate(ValuePtr ptr);
int ValueIsArgumentsObject(ValuePtr ptr);
int ValueIsBigIntObject(ValuePtr ptr);
int ValueIsNumberObject(ValuePtr ptr);
int ValueIsStringObject(ValuePtr ptr);
int ValueIsSymbolObject(ValuePtr ptr);
int ValueIsNativeError(ValuePtr ptr);
int ValueIsRegExp(ValuePtr ptr);
int ValueIsAsyncFunction(ValuePtr ptr);
int ValueIsGeneratorFunction(ValuePtr ptr);
int ValueIsGeneratorObject(ValuePtr ptr);
int ValueIsPromise(ValuePtr ptr);
int ValueIsMap(ValuePtr ptr);
int ValueIsSet(ValuePtr ptr);
int ValueIsMapIterator(ValuePtr ptr);
int ValueIsSetIterator(ValuePtr ptr);
int ValueIsWeakMap(ValuePtr ptr);
int ValueIsWeakSet(ValuePtr ptr);
int ValueIsArray(ValuePtr ptr);
int ValueIsArrayBuffer(ValuePtr ptr);
int ValueIsArrayBufferView(ValuePtr ptr);
int ValueIsTypedArray(ValuePtr ptr);
int ValueIsUint8Array(ValuePtr ptr);
int ValueIsUint8ClampedArray(ValuePtr ptr);
int ValueIsInt8Array(ValuePtr ptr);
int ValueIsUint16Array(ValuePtr ptr);
int ValueIsInt16Array(ValuePtr ptr);
int ValueIsUint32Array(ValuePtr ptr);
int ValueIsInt32Array(ValuePtr ptr);
int ValueIsFloat32Array(ValuePtr ptr);
int ValueIsFloat64Array(ValuePtr ptr);
int ValueIsBigInt64Array(ValuePtr ptr);
int ValueIsBigUint64Array(ValuePtr ptr);
int ValueIsDataView(ValuePtr ptr);
int ValueIsSharedArrayBuffer(ValuePtr ptr);
int ValueIsProxy(ValuePtr ptr);
int ValueIsCodeLike(ValuePtr ptr);
int ValueIsWasmModuleObject(ValuePtr ptr);
int ValueIsModuleNamespaceObject(ValuePtr ptr);

extern void ObjectSet(ValuePtr ptr, const char* key, ValuePtr val_ptr);
extern void ObjectSetIdx(ValuePtr ptr, uint32_t idx, ValuePtr val_ptr);
extern int ObjectSetInternalField(ValuePtr ptr, int idx, ValuePtr val_ptr);
extern int ObjectInternalFieldCount(ValuePtr ptr);
extern RtnValue ObjectGet(ValuePtr ptr, const char* key);
extern void ObjectSetValueKey(ValuePtr ptr, ValuePtr key_ptr, ValuePtr val_ptr);
extern RtnValue ObjectGetValueKey(ValuePtr ptr, ValuePtr key_ptr);
extern void ObjectSetPrivate(ValuePtr ptr, const char* name, ValuePtr val_ptr);
extern RtnValue ObjectGetPrivate(ValuePtr ptr, const char* name);
extern void ObjectDeletePrivate(ValuePtr ptr, const char* name);
extern ValuePtr ContextPrivateSymbol(ContextPtr ctx, const char* name);
extern RtnValue ContextPrivateSymbolFunction(ContextPtr ctx);
extern RtnValue ContextCloneFunction(ContextPtr ctx);
extern RtnValue ObjectGetIdx(ValuePtr ptr, uint32_t idx);
extern ValuePtr ObjectGetInternalField(ValuePtr ptr, int idx);
int ObjectHas(ValuePtr ptr, const char* key);
// ObjectHasRealNamedProperty and ObjectHasRealIndexedProperty ask for an own
// property without consulting the object's interceptors.
int ObjectHasRealNamedProperty(ValuePtr ptr, const char* key);
int ObjectHasRealIndexedProperty(ValuePtr ptr, uint32_t idx);
int ObjectHasIdx(ValuePtr ptr, uint32_t idx);
int ObjectDelete(ValuePtr ptr, const char* key);
int ObjectDeleteIdx(ValuePtr ptr, uint32_t idx);

extern RtnValue NewPromiseResolver(ContextPtr ctx_ptr);
extern ValuePtr PromiseResolverGetPromise(ValuePtr ptr);
int PromiseResolverResolve(ValuePtr ptr, ValuePtr val_ptr);
int PromiseResolverReject(ValuePtr ptr, ValuePtr val_ptr);
int PromiseState(ValuePtr ptr);
RtnValue PromiseThen(ValuePtr ptr, int callback_ref);
RtnValue PromiseThen2(ValuePtr ptr, int on_fulfilled_ref, int on_rejected_ref);
RtnValue PromiseCatch(ValuePtr ptr, int callback_ref);
extern ValuePtr PromiseResult(ValuePtr ptr);

extern RtnValue FunctionCall(ValuePtr ptr,
                             ValuePtr recv,
                             int argc,
                             ValuePtr argv[]);
extern RtnValue FunctionCallBrief(ValuePtr ptr,
                                  ValuePtr recv,
                                  int argc,
                                  ValuePtr argv[]);
extern int ObjectKeyIsTrue(ValuePtr ptr, ValuePtr key);
extern RtnValue FunctionCallInCreationContext(ValuePtr ptr,
                                              ValuePtr recv,
                                              int argc,
                                              ValuePtr argv[]);
RtnValue FunctionNewInstance(ValuePtr ptr, int argc, ValuePtr args[]);
ValuePtr FunctionSourceMapUrl(ValuePtr ptr);
int FunctionScriptId(ValuePtr ptr);
extern void FunctionSetName(ValuePtr ptr, const char* name, int len);

const char* Version();
// SandboxState is -1 for an archive built without the V8 sandbox, 1 for a
// sandbox V8 reserved in full, 0 for the insecure fallback it takes when the
// reservation fails.
int SandboxState();
// SandboxEnabled is 1 for an archive built with the sandbox; it needs no
// initialized V8, which SandboxState does.
int SandboxEnabled();
extern void SetFlags(const char* flags);
extern int IsolatePumpMessageLoop(IsolatePtr iso);
extern int IsolateEnteredOrMicrotaskContextRef(IsolatePtr iso);
extern int IsolateIncumbentContextRef(IsolatePtr iso);
extern void IsolateLowMemoryNotification(IsolatePtr iso);
// The process allocator's free memory, back to the system. 1 when the linked
// V8 archive replaces malloc with PartitionAlloc and the reclaim ran, 0 when
// there is nothing to call.
extern int ReclaimMallocMemory(int aggressive);
extern void IsolateClearKeptObjects(IsolatePtr iso);
extern void ValueSetWeak(ValuePtr ptr);
extern void ValueClearWeak(ValuePtr ptr);

extern BackingStorePtr SharedArrayBufferGetBackingStore(ValuePtr ptr);
extern BackingStorePtr ArrayBufferGetBackingStore(ValuePtr ptr);
extern BackingStorePtr TypedArrayGetBuffer(ValuePtr ptr);
extern ValuePtr NewSharedArrayBufferFromBackingStore(ContextPtr ctx, BackingStorePtr store);
extern CompiledWasmModulePtr WasmModuleObjectGetCompiledModule(ValuePtr ptr);
extern ValuePtr NewWasmModuleObjectFromCompiled(ContextPtr ctx,
                                                CompiledWasmModulePtr mod);
extern void CompiledWasmModuleRelease(CompiledWasmModulePtr mod);
extern int ValueIsWasmMemoryObject(ValuePtr ptr);
extern BackingStorePtr WasmMemorySerialize(ValuePtr ptr, char** data, size_t* length);
extern ValuePtr WasmMemoryDeserialize(ContextPtr ctx, const char* data, size_t length,
                                      BackingStorePtr store);
extern size_t TypedArrayByteOffset(ValuePtr ptr);
extern size_t TypedArrayByteLength(ValuePtr ptr);
extern void BackingStoreRelease(BackingStorePtr ptr);
extern void* BackingStoreData(BackingStorePtr ptr);
extern size_t BackingStoreByteLength(BackingStorePtr ptr);

// NewArrayBuffer creates a new ArrayBuffer whose contents are copied into
// V8-owned storage from |data| (|length| bytes). The caller's buffer may be
// freed immediately after the call returns.
extern ValuePtr NewArrayBuffer(IsolatePtr iso_ptr, void* data, int length);

// v8-inspector: one inspector per isolate, sessions per protocol connection.
// ref is a Go handle the callbacks (goInspectorMessage, goInspectorPauseTick)
// identify themselves with. Messages are UTF-8 in both directions.
extern InspectorPtr NewInspector(IsolatePtr iso, uintptr_t ref);
extern void InspectorContextCreated(InspectorPtr insp, ContextPtr ctx);
extern void InspectorContextDestroyed(InspectorPtr insp, ContextPtr ctx);
extern void InspectorDispose(InspectorPtr insp);
extern InspectorSessionPtr InspectorConnect(InspectorPtr insp, uintptr_t ref);
extern void InspectorSessionDispatch(InspectorSessionPtr session,
                                     const char* message, int length);
extern void InspectorSessionDispose(InspectorSessionPtr session);
// PumpPlatformTasks drains the platform foreground task queue for iso.
extern void PumpPlatformTasks(IsolatePtr iso);


extern IsolatePtr NewSnapshotCreatorIsolate();
extern int SnapshotCreatorAddTemplate(IsolatePtr iso, TemplatePtr tmpl);
extern int SnapshotCreatorAddContext(IsolatePtr iso, ContextPtr ctx);
extern char* SnapshotCreatorCreateBlob(IsolatePtr iso, int* size);
extern IsolatePtr NewIsolateFromSnapshot(const char* data, int size);
extern IsolatePtr NewIsolateFromSnapshotWithOptions(const char* data,
                                                    int size,
                                                    IsolateOptions opts);
extern TemplatePtr IsolateSnapshotTemplate(IsolatePtr iso, int index, int function);
extern ContextPtr NewContextFromSnapshot(IsolatePtr iso,
                                         int index,
                                         int ref,
                                         int adopt_from);

#ifdef __cplusplus
}  // extern "C"
#endif
#endif  // V8GO_H
